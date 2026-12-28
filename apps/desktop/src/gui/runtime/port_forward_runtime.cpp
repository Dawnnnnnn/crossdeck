/*
 * Copyright (c) 2026 CrossDeck Contributors, All Rights Reserved.
 */

// Include port_forward_engine.h (and standalone Asio) before any header that
// may transitively pull in Windows.h / winsock.h.
#include <port_forward_engine.h>

#include "runtime/port_forward_runtime.h"

#include <stream_names.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <exception>
#include <shared_mutex>
#include <unordered_map>
#include <utility>

#include "rd_log.h"
#include "runtime/gui_runtime.h"

namespace crossdesk {

namespace {

bool ContainsCaseInsensitive(std::string_view haystack,
                             std::string_view needle) {
  if (needle.empty() || haystack.size() < needle.size()) return false;
  return std::search(
             haystack.begin(), haystack.end(), needle.begin(), needle.end(),
             [](unsigned char a, unsigned char b) {
               return std::tolower(a) == std::tolower(b);
             }) != haystack.end();
}

std::string GenerateRuleId() {
  static std::atomic<uint64_t> sequence{1};
  const auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                          std::chrono::steady_clock::now().time_since_epoch())
                          .count();
  return "pf-" + std::to_string(now_ms) + "-" +
         std::to_string(sequence.fetch_add(1, std::memory_order_relaxed));
}

bool TargetAllowedByRemotePolicy(const PortForwardSavedRule& rule,
                                 bool allow_lan_targets) {
  const auto mode = allow_lan_targets
                        ? port_forward::PortForwardMode::Lan
                        : port_forward::PortForwardMode::LoopbackOnly;
  const auto check = port_forward::ValidateTargetRequest(
      mode, rule.remote_host, rule.remote_port);
  return check.error == port_forward::ErrorCode::Ok;
}

}  // namespace

struct PortForwardRuntime::ClientSession {
  std::string remote_id;
  std::string device_key;
  std::shared_ptr<std::atomic<bool>> closed =
      std::make_shared<std::atomic<bool>>(false);
  std::shared_ptr<port_forward::PortForwardEngine> engine;
};

struct PortForwardRuntime::HostSession {
  std::string remote_id;
  std::shared_ptr<std::atomic<bool>> closed =
      std::make_shared<std::atomic<bool>>(false);
  std::shared_ptr<port_forward::PortForwardEngine> engine;
};

PortForwardRuntime::PortForwardRuntime(GuiRuntime& owner) : owner_(owner) {}

PortForwardRuntime::~PortForwardRuntime() { Shutdown(); }

bool PortForwardRuntime::LoadStore(const std::filesystem::path& path) {
  return store_.Load(path);
}

void PortForwardRuntime::Shutdown() {
  std::vector<std::shared_ptr<ClientSession>> clients;
  std::vector<std::shared_ptr<HostSession>> hosts;
  std::vector<std::future<void>> pending_stops;
  {
    std::lock_guard lock(mutex_);
    shutting_down_ = true;
    clients.reserve(client_sessions_.size());
    for (auto& [_, session] : client_sessions_) {
      if (session) {
        session->closed->store(true, std::memory_order_release);
        clients.push_back(std::move(session));
      }
    }
    client_sessions_.clear();
    hosts.reserve(host_sessions_.size());
    for (auto& [_, session] : host_sessions_) {
      if (session) {
        session->closed->store(true, std::memory_order_release);
        hosts.push_back(std::move(session));
      }
    }
    host_sessions_.clear();
    pending_stops.swap(pending_stops_);
  }
  for (auto& session : clients) {
    if (session && session->engine) session->engine->Stop();
  }
  for (auto& session : hosts) {
    if (session && session->engine) session->engine->Stop();
  }
  for (auto& stop : pending_stops) {
    if (stop.valid()) stop.wait();
  }
  BumpRevision();
}

void PortForwardRuntime::ReapPendingStopsLocked() {
  pending_stops_.erase(
      std::remove_if(pending_stops_.begin(), pending_stops_.end(),
                     [](std::future<void>& stop) {
                       return !stop.valid() ||
                              stop.wait_for(std::chrono::seconds(0)) ==
                                  std::future_status::ready;
                     }),
      pending_stops_.end());
}

bool PortForwardRuntime::EnqueueAsyncStopLocked(
    std::shared_ptr<void> engine_holder) {
  auto engine =
      std::static_pointer_cast<port_forward::PortForwardEngine>(engine_holder);
  if (!engine) return true;
  ReapPendingStopsLocked();
  if (shutting_down_) return false;
  try {
    auto completion = owner_.session_cleanup_queue_.PostTask(
        [engine = std::move(engine)] { engine->Stop(); });
    pending_stops_.push_back(std::move(completion));
    return true;
  } catch (const std::exception& error) {
    LOG_WARN("PortForward: async stop enqueue failed ({}); stopping synchronously",
             error.what());
    return false;
  }
}

std::shared_ptr<PortForwardRuntime::ClientSession>
PortForwardRuntime::FindClientSession(const std::string& remote_id) const {
  std::lock_guard lock(mutex_);
  const auto it = client_sessions_.find(remote_id);
  return it == client_sessions_.end() ? nullptr : it->second;
}

bool PortForwardRuntime::EnsureClientSession(const std::string& remote_id,
                                             const std::string& device_key) {
  if (remote_id.empty()) return false;
  std::lock_guard lock(mutex_);
  if (shutting_down_) return false;
  if (auto it = client_sessions_.find(remote_id);
      it != client_sessions_.end() && it->second &&
      !it->second->closed->load(std::memory_order_acquire)) {
    if (!device_key.empty()) it->second->device_key = device_key;
    return true;
  }

  auto session = std::make_shared<ClientSession>();
  session->remote_id = remote_id;
  session->device_key = device_key;

  port_forward::EngineConfig cfg{};
  // Client-side engines never accept host-side OPEN requests from remote peers.
  cfg.host_mode = port_forward::PortForwardMode::Disabled;

  auto closed = session->closed;
  auto send_fn = [&owner = owner_, remote_id, closed](
                     const char* data, std::size_t size) -> int {
    if (closed->load(std::memory_order_acquire)) return -1;
    std::shared_lock sessions_lock(owner.remote_sessions_mutex_);
    const auto it = owner.remote_sessions_.find(remote_id);
    if (it == owner.remote_sessions_.end() || !it->second) return -1;
    const auto props = it->second;
    if (props->closing_.load() || props->view_only_.load() ||
        !props->connection_established_.load(std::memory_order_acquire) ||
        !props->peer_ ||
        !props->peer_events_ || !props->port_forward_supported_.load()) {
      return -1;
    }
    auto lease = props->peer_events_->EnterCallback();
    if (!lease) return -1;
    MiniRtcPeerPtr* peer = props->peer_events_->BoundPeer(props->peer_);
    if (!peer) return -1;
    sessions_lock.unlock();
    return MiniRtcSendReliableDataFrame(peer, data, size, kTunnelStream);
  };

  session->engine = std::make_shared<port_forward::PortForwardEngine>(
      std::move(send_fn), std::move(cfg));
  auto rev = status_revision_;
  session->engine->SetStatusCallback([closed, rev] {
    if (!closed->load(std::memory_order_acquire)) {
      rev->fetch_add(1, std::memory_order_release);
    }
  });
  if (!session->engine->Start()) {
    return false;
  }
  client_sessions_[remote_id] = std::move(session);
  BumpRevision();
  return true;
}

void PortForwardRuntime::DetachClientSession(const std::string& remote_id,
                                             bool async_stop) {
  std::shared_ptr<port_forward::PortForwardEngine> sync_stop_engine;
  {
    std::lock_guard lock(mutex_);
    const auto it = client_sessions_.find(remote_id);
    if (it == client_sessions_.end()) return;
    auto removed = std::move(it->second);
    client_sessions_.erase(it);
    if (removed) {
      removed->closed->store(true, std::memory_order_release);
      if (removed->engine) {
        if (!async_stop || !EnqueueAsyncStopLocked(removed->engine)) {
          sync_stop_engine = std::move(removed->engine);
        }
      }
    }
  }
  if (sync_stop_engine) {
    sync_stop_engine->Stop();
  }
  BumpRevision();
  if (!async_stop) {
    RefreshHostReservedPorts();
  }
}

void PortForwardRuntime::OnClientFrame(const std::string& remote_id,
                                       const char* data, std::size_t size) {
  if (!data || size < port_forward::kFrameHeaderSize) return;
  const auto session = FindClientSession(remote_id);
  if (!session || session->closed->load(std::memory_order_acquire) ||
      !session->engine) {
    return;
  }
  session->engine->OnReceiveFrame(data, size);
}

void PortForwardRuntime::AutoStartSavedRules(const std::string& remote_id,
                                             const std::string& device_key,
                                             bool allow_lan_targets) {
  if (remote_id.empty() || device_key.empty()) return;
  const auto saved_rules = store_.GetRules(device_key);
  bool any_auto = false;
  for (const auto& rule : saved_rules) {
    if (rule.auto_start) {
      any_auto = true;
      break;
    }
  }
  if (!any_auto) return;
  if (!EnsureClientSession(remote_id, device_key)) return;
  const auto session = FindClientSession(remote_id);
  if (!session || !session->engine) return;

  bool started_any = false;
  for (const auto& rule : saved_rules) {
    if (!rule.auto_start) continue;
    if (!TargetAllowedByRemotePolicy(rule, allow_lan_targets)) {
      LOG_WARN("PortForward: skipped auto-start rule '{}' disallowed by remote host policy",
               SanitizeLogField(rule.id));
      continue;
    }
    port_forward::ForwardRule fwd{};
    fwd.id = rule.id;
    fwd.label = rule.label;
    fwd.bind_host = "127.0.0.1";
    fwd.local_port = rule.local_port;
    fwd.remote_host = rule.remote_host;
    fwd.remote_port = rule.remote_port;
    port_forward::RuleStatus status{};
    if (session->engine->AddAndStartRule(fwd, &status)) {
      started_any = true;
    } else {
      LOG_WARN("PortForward: auto-start rule '{}' failed: {}",
               SanitizeLogField(rule.id), SanitizeLogField(status.error_message));
    }
  }
  BumpRevision();
  if (started_any) {
    RefreshHostReservedPorts();
  }
}

bool PortForwardRuntime::AddAndStartRule(const std::string& remote_id,
                                         const std::string& device_key,
                                         PortForwardSavedRule rule,
                                         bool allow_lan_targets,
                                         std::string* error_code) {
  const auto fail = [&](std::string code) {
    if (error_code) *error_code = std::move(code);
    return false;
  };
  if (remote_id.empty() || !IsValidPortForwardDeviceKey(device_key)) {
    return fail("invalid_device");
  }
  if (rule.id.empty()) {
    rule.id = GenerateRuleId();
  }
  if (!IsValidPortForwardSavedRule(rule)) {
    return fail("invalid_rule");
  }
  if (!TargetAllowedByRemotePolicy(rule, allow_lan_targets)) {
    return fail("target_forbidden");
  }

  const auto existing = store_.GetRules(device_key);
  const bool already_exists = std::any_of(
      existing.begin(), existing.end(),
      [&](const PortForwardSavedRule& item) { return item.id == rule.id; });
  if (!already_exists && existing.size() >= kMaxPortForwardRulesPerDevice) {
    return fail("limit_exceeded");
  }

  if (!EnsureClientSession(remote_id, device_key)) {
    return fail("engine_unavailable");
  }
  const auto session = FindClientSession(remote_id);
  if (!session || !session->engine) {
    return fail("engine_unavailable");
  }

  port_forward::ForwardRule fwd{};
  fwd.id = rule.id;
  fwd.label = rule.label;
  fwd.bind_host = "127.0.0.1";
  fwd.local_port = rule.local_port;
  fwd.remote_host = rule.remote_host;
  fwd.remote_port = rule.remote_port;

  port_forward::RuleStatus status{};
  if (!session->engine->AddAndStartRule(fwd, &status)) {
    session->engine->RemoveRule(rule.id);
    BumpRevision();
    return fail(MapEngineErrorCode(status.last_error, status.error_message,
                                   /*bind_error=*/true));
  }

  if (!store_.UpsertRule(device_key, rule)) {
    session->engine->RemoveRule(rule.id);
    BumpRevision();
    return fail("save_failed");
  }

  BumpRevision();
  RefreshHostReservedPorts();
  return true;
}

bool PortForwardRuntime::StartRule(const std::string& remote_id,
                                   const std::string& device_key,
                                   const std::string& rule_id,
                                   bool allow_lan_targets,
                                   std::string* error_code) {
  const auto fail = [&](std::string code) {
    if (error_code) *error_code = std::move(code);
    return false;
  };
  const auto saved = store_.GetRules(device_key);
  const auto it = std::find_if(
      saved.begin(), saved.end(),
      [&](const PortForwardSavedRule& item) { return item.id == rule_id; });
  if (it == saved.end()) return fail("not_found");
  if (!TargetAllowedByRemotePolicy(*it, allow_lan_targets)) {
    return fail("target_forbidden");
  }
  if (!EnsureClientSession(remote_id, device_key)) {
    return fail("engine_unavailable");
  }
  const auto session = FindClientSession(remote_id);
  if (!session || !session->engine) return fail("engine_unavailable");

  port_forward::ForwardRule fwd{};
  fwd.id = it->id;
  fwd.label = it->label;
  fwd.bind_host = "127.0.0.1";
  fwd.local_port = it->local_port;
  fwd.remote_host = it->remote_host;
  fwd.remote_port = it->remote_port;

  port_forward::RuleStatus status{};
  const bool ok = session->engine->AddAndStartRule(fwd, &status);
  BumpRevision();
  if (!ok) {
    return fail(MapEngineErrorCode(status.last_error, status.error_message,
                                   /*bind_error=*/true));
  }
  RefreshHostReservedPorts();
  return true;
}

bool PortForwardRuntime::StopRule(const std::string& remote_id,
                                  const std::string& rule_id) {
  const auto session = FindClientSession(remote_id);
  if (!session || !session->engine) return false;
  const bool ok = session->engine->StopRule(rule_id, /*close_active_streams=*/true);
  BumpRevision();
  if (ok) {
    RefreshHostReservedPorts();
  }
  return ok;
}

void PortForwardRuntime::StopAllClientRules(const std::string& remote_id) {
  const auto session = FindClientSession(remote_id);
  if (!session || !session->engine) return;
  const auto statuses = session->engine->GetRuleStatuses();
  for (const auto& status : statuses) {
    if (status.state == port_forward::RuleState::Listening) {
      session->engine->StopRule(status.id, /*close_active_streams=*/true);
    }
  }
  BumpRevision();
  RefreshHostReservedPorts();
}

bool PortForwardRuntime::RemoveRule(const std::string& remote_id,
                                    const std::string& device_key,
                                    const std::string& rule_id) {
  if (const auto session = FindClientSession(remote_id);
      session && session->engine) {
    session->engine->RemoveRule(rule_id);
  }
  const bool removed = store_.RemoveRule(device_key, rule_id);
  BumpRevision();
  RefreshHostReservedPorts();
  return removed;
}

std::vector<PortForwardRuleView> PortForwardRuntime::GetClientRules(
    const std::string& remote_id, const std::string& device_key) const {
  const auto saved = store_.GetRules(device_key);
  std::unordered_map<std::string, port_forward::RuleStatus> live_map;
  if (const auto session = FindClientSession(remote_id);
      session && session->engine) {
    for (auto& status : session->engine->GetRuleStatuses()) {
      live_map.emplace(status.id, std::move(status));
    }
  }

  std::vector<PortForwardRuleView> result;
  result.reserve(saved.size());
  for (const auto& rule : saved) {
    PortForwardRuleView view{};
    view.saved = rule;
    if (const auto it = live_map.find(rule.id); it != live_map.end()) {
      const auto& status = it->second;
      view.bound_local_port = status.bound_local_port;
      view.state = static_cast<uint8_t>(status.state);
      view.enabled = status.state == port_forward::RuleState::Listening;
      view.active_connections = status.active_connections;
      view.total_connections = status.total_connections;
      view.bytes_sent = status.bytes_sent;
      view.bytes_received = status.bytes_received;
      view.last_error = status.last_error;
      view.error_message = status.error_message;
    }
    result.push_back(std::move(view));
  }
  return result;
}

bool PortForwardRuntime::HasActiveClientRules(
    const std::string& remote_id) const {
  const auto session = FindClientSession(remote_id);
  if (!session || !session->engine) return false;
  for (const auto& status : session->engine->GetRuleStatuses()) {
    if (status.state == port_forward::RuleState::Listening ||
        status.active_connections > 0) {
      return true;
    }
  }
  return false;
}

bool PortForwardRuntime::HasSavedAutoStartRules(
    const std::string& device_key) const {
  if (device_key.empty()) return false;
  for (const auto& rule : store_.GetRules(device_key)) {
    if (rule.auto_start) return true;
  }
  return false;
}

std::vector<uint16_t> PortForwardRuntime::ActiveClientBoundPorts() const {
  std::vector<std::shared_ptr<ClientSession>> sessions;
  {
    std::lock_guard lock(mutex_);
    sessions.reserve(client_sessions_.size());
    for (const auto& [_, session] : client_sessions_) {
      if (session && !session->closed->load(std::memory_order_acquire)) {
        sessions.push_back(session);
      }
    }
  }
  std::vector<uint16_t> ports;
  for (const auto& session : sessions) {
    if (!session->engine) continue;
    for (const auto& status : session->engine->GetRuleStatuses()) {
      if (status.state == port_forward::RuleState::Listening &&
          status.bound_local_port > 0) {
        ports.push_back(status.bound_local_port);
      }
    }
  }
  std::sort(ports.begin(), ports.end());
  ports.erase(std::unique(ports.begin(), ports.end()), ports.end());
  return ports;
}

void PortForwardRuntime::SetHostPolicy(
    port_forward::PortForwardMode mode,
    std::vector<uint16_t> reserved_loopback_ports,
    bool close_incompatible_streams) {
  std::sort(reserved_loopback_ports.begin(), reserved_loopback_ports.end());
  reserved_loopback_ports.erase(
      std::unique(reserved_loopback_ports.begin(),
                  reserved_loopback_ports.end()),
      reserved_loopback_ports.end());

  std::vector<std::shared_ptr<HostSession>> hosts;
  {
    std::lock_guard lock(mutex_);
    if (host_mode_ == mode &&
        reserved_loopback_ports_ == reserved_loopback_ports) {
      return;
    }
    host_mode_ = mode;
    reserved_loopback_ports_ = reserved_loopback_ports;
    hosts.reserve(host_sessions_.size());
    for (const auto& [_, session] : host_sessions_) {
      if (session && !session->closed->load(std::memory_order_acquire)) {
        hosts.push_back(session);
      }
    }
  }

  for (const auto& session : hosts) {
    if (session && session->engine) {
      session->engine->SetHostPolicy(mode, reserved_loopback_ports,
                                     close_incompatible_streams);
    }
  }
}

void PortForwardRuntime::OnHostFrame(const std::string& remote_id,
                                     const char* data, std::size_t size) {
  if (remote_id.empty() || !data || size < port_forward::kFrameHeaderSize) {
    return;
  }
  std::shared_ptr<HostSession> session;
  {
    std::lock_guard lock(mutex_);
    if (shutting_down_) return;
    if (const auto it = host_sessions_.find(remote_id);
        it != host_sessions_.end() && it->second &&
        !it->second->closed->load(std::memory_order_acquire)) {
      session = it->second;
    } else {
      auto created = std::make_shared<HostSession>();
      created->remote_id = remote_id;

      port_forward::EngineConfig cfg{};
      cfg.host_mode = host_mode_;
      cfg.reserved_loopback_ports = reserved_loopback_ports_;

      auto closed = created->closed;
      auto send_fn = [&owner = owner_, remote_id, closed](
                         const char* payload, std::size_t len) -> int {
        if (closed->load(std::memory_order_acquire)) return -1;
        return owner.SendControllerData(remote_id, payload, len, kTunnelStream);
      };

      created->engine = std::make_shared<port_forward::PortForwardEngine>(
          std::move(send_fn), std::move(cfg));

      const std::string sanitized_remote = SanitizeLogField(remote_id);
      created->engine->SetAuditCallback(
          [sanitized_remote](const port_forward::AuditEvent& ev) {
            const char* kind = "unknown";
            switch (ev.kind) {
              case port_forward::AuditEvent::Kind::StreamOpened:
                kind = "opened";
                break;
              case port_forward::AuditEvent::Kind::StreamRejected:
                kind = "rejected";
                break;
              case port_forward::AuditEvent::Kind::StreamClosed:
                kind = "closed";
                break;
              case port_forward::AuditEvent::Kind::StreamReset:
                kind = "reset";
                break;
            }
            const std::string target_host = SanitizeLogField(ev.target_host);
            const std::string resolved_ip = SanitizeLogField(ev.resolved_ip);
            if (ev.kind == port_forward::AuditEvent::Kind::StreamRejected) {
              LOG_WARN(
                  "PortForward audit: event={} remote={} stream={} target={}:{} "
                  "resolved={} result={} bytes_in={} bytes_out={}",
                  kind, sanitized_remote, ev.stream_id, target_host,
                  ev.target_port, resolved_ip,
                  port_forward::ErrorCodeName(ev.error), ev.bytes_in,
                  ev.bytes_out);
            } else {
              LOG_INFO(
                  "PortForward audit: event={} remote={} stream={} target={}:{} "
                  "resolved={} result={} bytes_in={} bytes_out={}",
                  kind, sanitized_remote, ev.stream_id, target_host,
                  ev.target_port, resolved_ip,
                  port_forward::ErrorCodeName(ev.error), ev.bytes_in,
                  ev.bytes_out);
            }
          });

      if (!created->engine->Start()) {
        LOG_WARN("PortForward: failed to start host engine for remote={}",
                 sanitized_remote);
        return;
      }
      host_sessions_[remote_id] = created;
      session = std::move(created);
    }
  }

  if (session && !session->closed->load(std::memory_order_acquire) &&
      session->engine) {
    session->engine->OnReceiveFrame(data, size);
  }
}

void PortForwardRuntime::RemoveHostSession(const std::string& remote_id,
                                           bool async_stop) {
  std::shared_ptr<port_forward::PortForwardEngine> sync_stop_engine;
  {
    std::lock_guard lock(mutex_);
    const auto it = host_sessions_.find(remote_id);
    if (it == host_sessions_.end()) return;
    auto removed = std::move(it->second);
    host_sessions_.erase(it);
    if (removed) {
      removed->closed->store(true, std::memory_order_release);
      if (removed->engine) {
        if (!async_stop || !EnqueueAsyncStopLocked(removed->engine)) {
          sync_stop_engine = std::move(removed->engine);
        }
      }
    }
  }
  if (sync_stop_engine) {
    sync_stop_engine->Stop();
  }
}

port_forward::PortForwardMode PortForwardRuntime::HostMode() const {
  std::lock_guard lock(mutex_);
  return host_mode_;
}

void PortForwardRuntime::RefreshHostReservedPorts() {
  owner_.SyncHostPortForwardPolicy(/*announce_capabilities=*/false);
}

std::string PortForwardRuntime::MapEngineErrorCode(
    port_forward::ErrorCode err, std::string_view raw_message,
    bool bind_error) {
  if (err == port_forward::ErrorCode::PolicyDenied) return "policy_denied";
  if (err == port_forward::ErrorCode::TargetForbidden ||
      raw_message == "non_loopback_bind_forbidden" ||
      raw_message == "invalid_remote_target" ||
      raw_message == "invalid_rule_parameters") {
    return "target_forbidden";
  }
  if (err == port_forward::ErrorCode::LimitExceeded) return "limit_exceeded";
  if (bind_error ||
      ContainsCaseInsensitive(raw_message, "in use") ||
      ContainsCaseInsensitive(raw_message, "already") ||
      ContainsCaseInsensitive(raw_message, "usage") ||
      ContainsCaseInsensitive(raw_message, "addrinuse")) {
    return "port_in_use";
  }
  if (err == port_forward::ErrorCode::ConnectTimeout) return "connect_timeout";
  if (err == port_forward::ErrorCode::ConnectRefused) return "connect_refused";
  if (err == port_forward::ErrorCode::ProtocolError) return "protocol_error";
  return raw_message.empty() ? std::string{} : std::string(raw_message);
}

}  // namespace crossdesk
