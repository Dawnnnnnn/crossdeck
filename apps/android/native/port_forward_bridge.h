/*
 * Copyright (c) 2026 by CrossDeck contributors, All Rights Reserved.
 */

#ifndef _ANDROID_PORT_FORWARD_BRIDGE_H_
#define _ANDROID_PORT_FORWARD_BRIDGE_H_

#include <port_forward_engine.h>
#include <port_forward_protocol.h>
#include <remote_action.h>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace crossdesk::android_controller {

namespace detail {

inline bool ContainsCaseInsensitive(std::string_view haystack,
                                    std::string_view needle) {
  if (needle.empty() || haystack.size() < needle.size()) return false;
  return std::search(
             haystack.begin(), haystack.end(), needle.begin(), needle.end(),
             [](unsigned char a, unsigned char b) {
               return std::tolower(a) == std::tolower(b);
             }) != haystack.end();
}

inline std::string TrimAscii(std::string_view input) {
  std::size_t begin = 0;
  while (begin < input.size() &&
         std::isspace(static_cast<unsigned char>(input[begin]))) {
    ++begin;
  }
  std::size_t end = input.size();
  while (end > begin &&
         std::isspace(static_cast<unsigned char>(input[end - 1]))) {
    --end;
  }
  return std::string(input.substr(begin, end - begin));
}

inline bool HasControlChars(std::string_view text) {
  for (unsigned char ch : text) {
    if (ch < 0x20 || ch == 0x7F) return true;
  }
  return false;
}

inline bool IsValidRuleId(std::string_view id) {
  if (id.empty() || id.size() > 64) return false;
  for (unsigned char ch : id) {
    const bool ok = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                    (ch >= '0' && ch <= '9') || ch == '.' || ch == '_' ||
                    ch == '-';
    if (!ok) return false;
  }
  return true;
}

inline bool IsValidRuleLabel(std::string_view label) {
  return label.size() <= 64 && !HasControlChars(label);
}

}  // namespace detail

inline std::string MapPortForwardErrorCode(port_forward::ErrorCode err,
                                           std::string_view raw_message,
                                           bool bind_error = false) {
  if (err == port_forward::ErrorCode::PolicyDenied) return "policy_denied";
  if (err == port_forward::ErrorCode::TargetForbidden ||
      raw_message == "non_loopback_bind_forbidden" ||
      raw_message == "invalid_remote_target" ||
      raw_message == "invalid_rule_parameters") {
    return "target_forbidden";
  }
  if (err == port_forward::ErrorCode::LimitExceeded) return "limit_exceeded";
  if (bind_error ||
      detail::ContainsCaseInsensitive(raw_message, "in use") ||
      detail::ContainsCaseInsensitive(raw_message, "already") ||
      detail::ContainsCaseInsensitive(raw_message, "usage") ||
      detail::ContainsCaseInsensitive(raw_message, "addrinuse")) {
    return "port_in_use";
  }
  if (err == port_forward::ErrorCode::ConnectTimeout) return "connect_timeout";
  if (err == port_forward::ErrorCode::ConnectRefused) return "connect_refused";
  if (err == port_forward::ErrorCode::ProtocolError) return "protocol_error";
  return raw_message.empty() ? std::string{} : std::string(raw_message);
}

inline nlohmann::json RuleStatusToJson(const port_forward::RuleStatus& status) {
  const bool has_error =
      status.state == port_forward::RuleState::Error ||
      status.last_error != port_forward::ErrorCode::Ok;
  const std::string normalized_error =
      has_error
          ? MapPortForwardErrorCode(
                status.last_error, status.error_message,
                status.state == port_forward::RuleState::Error)
          : std::string{};
  return nlohmann::json{
      {"id", status.id},
      {"label", status.label},
      {"bind_host", status.bind_host},
      {"requested_local_port", status.requested_local_port},
      {"bound_local_port", status.bound_local_port},
      {"remote_host", status.remote_host},
      {"remote_port", status.remote_port},
      {"state", static_cast<int>(status.state)},
      {"active_connections", status.active_connections},
      {"total_connections", status.total_connections},
      {"bytes_sent", status.bytes_sent},
      {"bytes_received", status.bytes_received},
      {"error_code", static_cast<uint32_t>(status.last_error)},
      {"error", normalized_error},
      {"error_message", status.error_message},
  };
}

// Builds the initial controller host_infomation payload sent from nReady.
// When tunnel_only or file_transfer_only is true, desktop hosts suspend
// capture/audio and skip privacy/disconnect-lock paths. Setting tunnel_only
// also advertises file_transfer_only=true for backwards compatibility with
// hosts that only inspect file_transfer_only, while pure file_transfer_only
// keeps tunnel_only=false.
inline std::string BuildReadyHostInfoMessage(
    const std::string& app_version,
    std::string_view preferred_display_resolutions_json, bool tunnel_only,
    bool file_transfer_only = false) {
  auto action = MakeHostInformation("CrossDesk Android", {}, true, app_version,
                                    HostPlatform::Android);
  action.i.supports_video_codec_status = true;
  action.i.supports_cursor_image = true;
  const bool no_screen_only = tunnel_only || file_transfer_only;
  if (no_screen_only) {
    action.i.file_transfer_only = true;
    action.i.tunnel_only = tunnel_only;
  } else if (!preferred_display_resolutions_json.empty()) {
    ParseDisplayResolutionPreferences(
        std::string(preferred_display_resolutions_json),
        action.preferred_display_resolutions);
  }
  const std::string encoded = action.to_json();
  FreeRemoteAction(action);
  return encoded;
}

// Builds the hot-upgrade host_infomation payload for promoting a tunnel-only
// session to full desktop streaming without tearing down active TCP tunnels.
// Explicitly serializes file_transfer_only=false and tunnel_only=false to match
// desktop PromoteSessionToDesktop.
inline std::string BuildPromoteToDesktopMessage(
    const std::string& app_version,
    std::string_view preferred_display_resolutions_json) {
  auto action = MakeHostInformation("CrossDesk Android", {}, true, app_version,
                                    HostPlatform::Android);
  action.i.supports_video_codec_status = true;
  action.i.supports_cursor_image = true;
  action.i.file_transfer_only = false;
  action.i.tunnel_only = false;
  if (!preferred_display_resolutions_json.empty()) {
    ParseDisplayResolutionPreferences(
        std::string(preferred_display_resolutions_json),
        action.preferred_display_resolutions);
  }
  auto parsed = nlohmann::json::parse(action.to_json(), nullptr, false);
  FreeRemoteAction(action);
  if (!parsed.is_object() || !parsed.contains("host_info") ||
      !parsed["host_info"].is_object()) {
    return {};
  }
  parsed["host_info"]["file_transfer_only"] = false;
  parsed["host_info"]["tunnel_only"] = false;
  return parsed.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
}

// JNI-free controller-side TCP port-forwarding bridge for Android.
// Always locks host_mode = Disabled and bind_host = "127.0.0.1".
class PortForwardBridge {
 public:
  using StatusCallback = std::function<void(const std::string&)>;

  explicit PortForwardBridge(port_forward::SendFrameFn send_frame,
                             StatusCallback on_status_json = nullptr,
                             port_forward::EngineConfig config = {})
      : on_status_json_(std::move(on_status_json)) {
    config.host_mode = port_forward::PortForwardMode::Disabled;
    engine_ = std::make_shared<port_forward::PortForwardEngine>(
        std::move(send_frame), std::move(config));
    engine_->SetStatusCallback([this]() { NotifyStatus(); });
  }

  ~PortForwardBridge() { Stop(); }

  PortForwardBridge(const PortForwardBridge&) = delete;
  PortForwardBridge& operator=(const PortForwardBridge&) = delete;

  bool Start() {
    if (stopped_.load(std::memory_order_acquire)) return false;
    return engine_->Start();
  }

  // Stops the status callback and synchronously joins the engine I/O thread.
  // Safe to invoke multiple times and must be called before destroying the
  // underlying RTC peer so the I/O thread can never call send_frame on a freed
  // peer.
  void Stop() {
    if (stopped_.exchange(true, std::memory_order_acq_rel)) return;
    engine_->SetStatusCallback(nullptr);
    {
      std::lock_guard<std::mutex> lock(callback_mutex_);
      on_status_json_ = nullptr;
    }
    engine_->Stop();
  }

  bool Running() const {
    return !stopped_.load(std::memory_order_acquire) && engine_->Running();
  }

  void OnReceiveFrame(const char* data, std::size_t size) {
    if (stopped_.load(std::memory_order_acquire) || !data ||
        size < port_forward::kFrameHeaderSize) {
      return;
    }
    engine_->OnReceiveFrame(data, size);
  }

  void SetRemotePolicy(bool supported, bool allowed, bool lan_allowed) {
    if (stopped_.load(std::memory_order_acquire)) return;
    remote_supported_.store(supported, std::memory_order_release);
    remote_allowed_.store(supported && allowed, std::memory_order_release);
    remote_lan_allowed_.store(supported && allowed && lan_allowed,
                              std::memory_order_release);

    if (!supported || !allowed) {
      StopAllRulesInternal(false);
    } else if (!lan_allowed && engine_->Running()) {
      const auto statuses = engine_->GetRuleStatuses();
      for (const auto& status : statuses) {
        if (status.state != port_forward::RuleState::Listening) continue;
        const auto check = port_forward::ValidateTargetRequest(
            port_forward::PortForwardMode::LoopbackOnly, status.remote_host,
            status.remote_port);
        if (check.error != port_forward::ErrorCode::Ok) {
          engine_->StopRule(status.id, /*close_active_streams=*/true);
        }
      }
    }
    NotifyStatus();
  }

  bool RemoteSupported() const {
    return remote_supported_.load(std::memory_order_acquire);
  }
  bool RemoteAllowed() const {
    return remote_allowed_.load(std::memory_order_acquire);
  }
  bool RemoteLanAllowed() const {
    return remote_lan_allowed_.load(std::memory_order_acquire);
  }

  std::string AddAndStartRule(const std::string& id, const std::string& label,
                              int local_port, const std::string& remote_host,
                              int remote_port, bool allow_lan_targets) {
    if (stopped_.load(std::memory_order_acquire)) {
      return ActionResultJson(false, "engine_unavailable");
    }
    if (!remote_supported_.load(std::memory_order_acquire)) {
      return ActionResultJson(false, "unsupported");
    }
    if (!remote_allowed_.load(std::memory_order_acquire)) {
      return ActionResultJson(false, "policy_denied");
    }
    const std::string trimmed_id = detail::TrimAscii(id);
    const std::string trimmed_label = detail::TrimAscii(label);
    if (!detail::IsValidRuleId(trimmed_id) ||
        !detail::IsValidRuleLabel(trimmed_label) ||
        local_port < 0 || local_port > 65535 ||
        remote_port < 1 || remote_port > 65535) {
      return ActionResultJson(false, "invalid_rule");
    }

    std::string target_host = detail::TrimAscii(remote_host);
    if (target_host.empty()) target_host = "127.0.0.1";
    if (!port_forward::IsValidTargetHostSyntax(target_host)) {
      return ActionResultJson(false, "invalid_rule");
    }

    const bool effective_lan =
        allow_lan_targets &&
        remote_lan_allowed_.load(std::memory_order_acquire);
    const auto mode = effective_lan
                          ? port_forward::PortForwardMode::Lan
                          : port_forward::PortForwardMode::LoopbackOnly;
    const auto validation = port_forward::ValidateTargetRequest(
        mode, target_host, static_cast<uint16_t>(remote_port));
    if (validation.error != port_forward::ErrorCode::Ok) {
      return ActionResultJson(false, "target_forbidden");
    }

    if (!engine_->Running() && !engine_->Start()) {
      return ActionResultJson(false, "engine_unavailable");
    }

    port_forward::ForwardRule rule{};
    rule.id = trimmed_id;
    rule.label = trimmed_label;
    rule.bind_host = "127.0.0.1";
    rule.local_port = static_cast<uint16_t>(local_port);
    rule.remote_host = target_host;
    rule.remote_port = static_cast<uint16_t>(remote_port);

    bool existed = false;
    {
      std::lock_guard<std::mutex> lock(rules_mutex_);
      existed = registered_rules_.find(rule.id) != registered_rules_.end();
      if (!existed && registered_rules_.size() >= kMaxRulesPerSession) {
        return ActionResultJson(false, "limit_exceeded");
      }
    }

    port_forward::RuleStatus status{};
    if (!engine_->AddAndStartRule(rule, &status)) {
      if (!existed) {
        engine_->RemoveRule(rule.id);
      }
      const std::string err = MapPortForwardErrorCode(
          status.last_error, status.error_message, /*bind_error=*/true);
      return ActionResultJson(false, err.empty() ? "port_in_use" : err,
                              &status);
    }

    {
      std::lock_guard<std::mutex> lock(rules_mutex_);
      registered_rules_[rule.id] = rule;
    }
    return ActionResultJson(true, "", &status);
  }

  std::string StartRule(const std::string& rule_id, bool allow_lan_targets) {
    if (stopped_.load(std::memory_order_acquire)) {
      return ActionResultJson(false, "engine_unavailable");
    }
    if (!remote_supported_.load(std::memory_order_acquire)) {
      return ActionResultJson(false, "unsupported");
    }
    if (!remote_allowed_.load(std::memory_order_acquire)) {
      return ActionResultJson(false, "policy_denied");
    }

    port_forward::ForwardRule rule{};
    {
      std::lock_guard<std::mutex> lock(rules_mutex_);
      const auto it = registered_rules_.find(rule_id);
      if (it == registered_rules_.end()) {
        return ActionResultJson(false, "not_found");
      }
      rule = it->second;
    }

    const bool effective_lan =
        allow_lan_targets &&
        remote_lan_allowed_.load(std::memory_order_acquire);
    const auto mode = effective_lan
                          ? port_forward::PortForwardMode::Lan
                          : port_forward::PortForwardMode::LoopbackOnly;
    const auto validation = port_forward::ValidateTargetRequest(
        mode, rule.remote_host, rule.remote_port);
    if (validation.error != port_forward::ErrorCode::Ok) {
      return ActionResultJson(false, "target_forbidden");
    }

    if (!engine_->Running() && !engine_->Start()) {
      return ActionResultJson(false, "engine_unavailable");
    }

    port_forward::RuleStatus status{};
    bool ok = engine_->StartRule(rule.id, &status);
    if (!ok && !engine_->GetRuleStatus(rule.id).has_value()) {
      ok = engine_->AddAndStartRule(rule, &status);
    }
    if (!ok) {
      const std::string err = MapPortForwardErrorCode(
          status.last_error, status.error_message, /*bind_error=*/true);
      return ActionResultJson(false, err.empty() ? "port_in_use" : err,
                              &status);
    }
    return ActionResultJson(true, "", &status);
  }

  bool StopRule(const std::string& rule_id) {
    if (stopped_.load(std::memory_order_acquire) || !engine_->Running()) {
      return false;
    }
    return engine_->StopRule(rule_id, /*close_active_streams=*/true);
  }

  bool RemoveRule(const std::string& rule_id) {
    if (stopped_.load(std::memory_order_acquire)) return false;
    bool removed_meta = false;
    {
      std::lock_guard<std::mutex> lock(rules_mutex_);
      removed_meta = registered_rules_.erase(rule_id) > 0;
    }
    const bool removed_engine =
        engine_->Running() ? engine_->RemoveRule(rule_id) : false;
    return removed_meta || removed_engine;
  }

  void StopAllRules() { StopAllRulesInternal(true); }

  std::string StatusesJson() const {
    nlohmann::json rules = nlohmann::json::array();
    if (engine_) {
      for (const auto& status : engine_->GetRuleStatuses()) {
        rules.push_back(RuleStatusToJson(status));
      }
    }
    nlohmann::json snapshot{
        {"supported", remote_supported_.load(std::memory_order_acquire)},
        {"allowed", remote_allowed_.load(std::memory_order_acquire)},
        {"lan_allowed", remote_lan_allowed_.load(std::memory_order_acquire)},
        {"rules", std::move(rules)},
    };
    return snapshot.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
  }

 private:
  static constexpr std::size_t kMaxRulesPerSession = 32;

  static std::string ActionResultJson(
      bool ok, const std::string& error,
      const port_forward::RuleStatus* status = nullptr) {
    nlohmann::json out{
        {"ok", ok},
        {"error", error},
    };
    if (status) {
      out["status"] = RuleStatusToJson(*status);
    }
    return out.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
  }

  void StopAllRulesInternal(bool notify) {
    if (!engine_->Running()) return;
    const auto statuses = engine_->GetRuleStatuses();
    for (const auto& status : statuses) {
      if (status.state == port_forward::RuleState::Listening) {
        engine_->StopRule(status.id, /*close_active_streams=*/true);
      }
    }
    engine_->CloseAllStreams(port_forward::ErrorCode::Ok);
    if (notify) NotifyStatus();
  }

  void NotifyStatus() {
    if (stopped_.load(std::memory_order_acquire)) return;
    StatusCallback cb;
    {
      std::lock_guard<std::mutex> lock(callback_mutex_);
      cb = on_status_json_;
    }
    if (!cb || stopped_.load(std::memory_order_acquire)) return;
    cb(StatusesJson());
  }

  std::shared_ptr<port_forward::PortForwardEngine> engine_;
  mutable std::mutex callback_mutex_;
  StatusCallback on_status_json_;
  mutable std::mutex rules_mutex_;
  std::map<std::string, port_forward::ForwardRule> registered_rules_;
  std::atomic<bool> stopped_{false};
  std::atomic<bool> remote_supported_{false};
  std::atomic<bool> remote_allowed_{false};
  std::atomic<bool> remote_lan_allowed_{false};
};

}  // namespace crossdesk::android_controller

#endif  // _ANDROID_PORT_FORWARD_BRIDGE_H_
