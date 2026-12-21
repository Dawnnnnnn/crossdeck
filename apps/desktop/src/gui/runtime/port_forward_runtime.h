/*
 * Copyright (c) 2026 CrossDeck Contributors, All Rights Reserved.
 */

#ifndef _PORT_FORWARD_RUNTIME_H_
#define _PORT_FORWARD_RUNTIME_H_

#include <port_forward_protocol.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include "features/settings/port_forwarding_store.h"

namespace crossdesk {

class GuiRuntime;

struct PortForwardRuleView {
  PortForwardSavedRule saved;
  bool enabled = false;
  uint16_t bound_local_port = 0;
  uint8_t state = 0;  // 0 = Stopped, 1 = Listening, 2 = Error
  uint32_t active_connections = 0;
  uint64_t total_connections = 0;
  uint64_t bytes_sent = 0;
  uint64_t bytes_received = 0;
  port_forward::ErrorCode last_error = port_forward::ErrorCode::Ok;
  std::string error_message;
};

// Manages per-session TCP port-forwarding engines for both controller (client)
// sessions and incoming controlled (host) connections, including Windows
// unattended SYSTEM host termination.
class PortForwardRuntime {
 public:
  explicit PortForwardRuntime(GuiRuntime& owner);
  ~PortForwardRuntime();

  PortForwardRuntime(const PortForwardRuntime&) = delete;
  PortForwardRuntime& operator=(const PortForwardRuntime&) = delete;

  bool LoadStore(const std::filesystem::path& path);
  void Shutdown();

  // Controller-side (viewer) session management.
  bool EnsureClientSession(const std::string& remote_id,
                           const std::string& device_key);
  void DetachClientSession(const std::string& remote_id,
                           bool async_stop = false);
  void OnClientFrame(const std::string& remote_id, const char* data,
                     std::size_t size);
  void AutoStartSavedRules(const std::string& remote_id,
                           const std::string& device_key,
                           bool allow_lan_targets);

  bool AddAndStartRule(const std::string& remote_id,
                       const std::string& device_key,
                       PortForwardSavedRule rule,
                       bool allow_lan_targets,
                       std::string* error_code = nullptr);
  bool StartRule(const std::string& remote_id,
                 const std::string& device_key,
                 const std::string& rule_id,
                 bool allow_lan_targets,
                 std::string* error_code = nullptr);
  bool StopRule(const std::string& remote_id, const std::string& rule_id);
  void StopAllClientRules(const std::string& remote_id);
  bool RemoveRule(const std::string& remote_id,
                  const std::string& device_key,
                  const std::string& rule_id);

  std::vector<PortForwardRuleView> GetClientRules(
      const std::string& remote_id, const std::string& device_key) const;
  bool HasActiveClientRules(const std::string& remote_id) const;
  bool HasSavedAutoStartRules(const std::string& device_key) const;
  std::vector<uint16_t> ActiveClientBoundPorts() const;

  uint64_t StatusRevision() const {
    return status_revision_->load(std::memory_order_acquire);
  }

  // Host-side (controlled) session management.
  void SetHostPolicy(port_forward::PortForwardMode mode,
                     std::vector<uint16_t> reserved_loopback_ports,
                     bool close_incompatible_streams = true);
  void OnHostFrame(const std::string& remote_id, const char* data,
                   std::size_t size);
  void RemoveHostSession(const std::string& remote_id,
                         bool async_stop = false);
  port_forward::PortForwardMode HostMode() const;

  // Pure policy / logging helpers exposed for unit testing.
  static port_forward::PortForwardMode ModeFromInt(int raw) {
    const int clamped = raw < 0 ? 0 : (raw > 2 ? 2 : raw);
    return static_cast<port_forward::PortForwardMode>(clamped);
  }
  static std::string SanitizeLogField(std::string_view value,
                                      std::size_t max_len = 128) {
    // Never leak any credential suffix such as id@password into audit logs.
    if (const auto at = value.find('@'); at != std::string_view::npos) {
      value = value.substr(0, at);
    }
    const std::size_t n = value.size() < max_len ? value.size() : max_len;
    std::string out;
    out.reserve(n);
    for (std::size_t i = 0; i < n; ++i) {
      const unsigned char ch = static_cast<unsigned char>(value[i]);
      out.push_back((ch < 0x20 || ch == 0x7F) ? '_' : static_cast<char>(ch));
    }
    return out;
  }
  static std::string MapEngineErrorCode(port_forward::ErrorCode err,
                                        std::string_view raw_message,
                                        bool bind_error = false);

 private:
  struct ClientSession;
  struct HostSession;

  std::shared_ptr<ClientSession> FindClientSession(
      const std::string& remote_id) const;
  bool EnqueueAsyncStopLocked(std::shared_ptr<void> engine_holder);
  void ReapPendingStopsLocked();
  void BumpRevision() {
    status_revision_->fetch_add(1, std::memory_order_release);
  }
  void RefreshHostReservedPorts();

  GuiRuntime& owner_;
  PortForwardingStore store_;

  mutable std::mutex mutex_;
  bool shutting_down_ = false;
  port_forward::PortForwardMode host_mode_ =
      port_forward::PortForwardMode::LoopbackOnly;
  std::vector<uint16_t> reserved_loopback_ports_;
  std::map<std::string, std::shared_ptr<ClientSession>> client_sessions_;
  std::map<std::string, std::shared_ptr<HostSession>> host_sessions_;
  std::vector<std::future<void>> pending_stops_;
  std::shared_ptr<std::atomic<uint64_t>> status_revision_ =
      std::make_shared<std::atomic<uint64_t>>(0);
};

}  // namespace crossdesk

#endif  // _PORT_FORWARD_RUNTIME_H_
