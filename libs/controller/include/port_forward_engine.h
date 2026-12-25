/*
 * Copyright (c) 2026 by CrossDeck contributors, All Rights Reserved.
 */

#ifndef _PORT_FORWARD_ENGINE_H_
#define _PORT_FORWARD_ENGINE_H_

#ifndef ASIO_STANDALONE
#define ASIO_STANDALONE
#endif

#ifdef _WIN32
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#endif

#include <asio/executor_work_guard.hpp>
#include <asio/io_context.hpp>
#include <asio/ip/address.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/post.hpp>
#include <asio/steady_timer.hpp>
#include <asio/write.hpp>

#include <port_forward_protocol.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace crossdesk::port_forward {

// Matches MiniRtcSendWouldBlock (-3) without introducing a MiniRTC header
// dependency into standalone engine builds and unit tests.
inline constexpr int kSendWouldBlock = -3;

// Transport callback invoked serially on the engine's internal I/O thread.
// Return 0 on acceptance, kSendWouldBlock (-3) when the reliable channel is
// saturated, or any other negative value on fatal transport failure.
using SendFrameFn = std::function<int(const char* data, std::size_t size)>;

struct EngineConfig {
  PortForwardMode host_mode = PortForwardMode::LoopbackOnly;
  std::vector<uint16_t> reserved_loopback_ports;
  uint32_t stream_window_bytes = kDefaultStreamWindowBytes;
  uint32_t window_update_threshold = kWindowUpdateThresholdBytes;
  std::size_t max_session_queued_bytes = kMaxSessionQueuedBytes;
  std::size_t max_streams = kMaxStreamsPerSession;
  uint32_t max_opens_per_second = kMaxOpensPerSecond;
  int connect_timeout_ms = kDefaultConnectTimeoutMs;
  int half_close_timeout_ms = kDefaultHalfCloseTimeoutMs;
  int retry_interval_ms = 5;
  // Upper bounds for total queued outgoing control frames and pending incoming
  // frames awaiting I/O thread dispatch. Exceeding either disconnects the
  // tunnel and tears down active streams to prevent unbounded memory growth.
  std::size_t max_control_queue_frames = 512;
  std::size_t max_control_queue_bytes = 2 * 1024 * 1024;
  std::size_t max_pending_rx_frames = 512;
  std::size_t max_pending_rx_bytes = 2 * 1024 * 1024;
};

struct ForwardRule {
  std::string id;
  std::string label;
  // Loopback-only: "127.0.0.1" (default) or "::1". Non-loopback bind addresses
  // are rejected to avoid exposing remote services onto the local network.
  std::string bind_host = "127.0.0.1";
  // 0 lets the OS assign an ephemeral port, reported via RuleStatus::bound_local_port.
  uint16_t local_port = 0;
  std::string remote_host = "127.0.0.1";
  uint16_t remote_port = 0;
};

enum class RuleState : uint8_t {
  Stopped = 0,
  Listening = 1,
  Error = 2,
};

struct RuleStatus {
  std::string id;
  std::string label;
  std::string bind_host;
  uint16_t requested_local_port = 0;
  uint16_t bound_local_port = 0;
  std::string remote_host;
  uint16_t remote_port = 0;
  RuleState state = RuleState::Stopped;
  uint32_t active_connections = 0;
  uint64_t total_connections = 0;
  uint64_t bytes_sent = 0;
  uint64_t bytes_received = 0;
  ErrorCode last_error = ErrorCode::Ok;
  std::string error_message;
};

struct HostStats {
  PortForwardMode mode = PortForwardMode::Disabled;
  uint32_t active_streams = 0;
  uint64_t total_streams_opened = 0;
  uint64_t total_streams_rejected = 0;
  uint64_t bytes_sent = 0;
  uint64_t bytes_received = 0;
};

struct AuditEvent {
  enum class Kind : uint8_t {
    StreamOpened = 0,
    StreamRejected = 1,
    StreamClosed = 2,
    StreamReset = 3,
  };
  Kind kind = Kind::StreamOpened;
  uint32_t stream_id = 0;
  std::string target_host;
  std::string resolved_ip;
  uint16_t target_port = 0;
  ErrorCode error = ErrorCode::Ok;
  uint64_t bytes_in = 0;
  uint64_t bytes_out = 0;
};

// Callbacks for direct single-stream mode (e.g., CLI --stdio ProxyCommand).
// Invoked on the engine's I/O thread; avoid blocking inside callbacks.
struct DirectStreamCallbacks {
  std::function<void(ErrorCode error)> on_open;
  std::function<void(const char* data, std::size_t size)> on_data;
  std::function<void()> on_writable;
  std::function<void()> on_remote_eof;
  std::function<void(ErrorCode error)> on_close;
};

struct DirectSendResult {
  std::size_t accepted_bytes = 0;
  bool would_block = false;
  bool closed = false;
};

class PortForwardEngine {
 public:
  explicit PortForwardEngine(SendFrameFn send_frame, EngineConfig config = {})
      : impl_(std::make_shared<Impl>(std::move(send_frame), std::move(config))) {}

  ~PortForwardEngine() { Stop(); }

  PortForwardEngine(const PortForwardEngine&) = delete;
  PortForwardEngine& operator=(const PortForwardEngine&) = delete;

  bool Start() { return impl_->Start(); }
  void Stop() { impl_->Stop(); }
  bool Running() const { return impl_->Running(); }
  bool TunnelDisconnected() const { return impl_->TunnelDisconnected(); }

  // Thread-safe entry point for incoming kTunnelStream frames.
  void OnReceiveFrame(const char* data, std::size_t size) {
    impl_->OnReceiveFrame(data, size);
  }

  // Client multi-rule local listener forwarding (-L).
  bool AddAndStartRule(const ForwardRule& rule, RuleStatus* out_status = nullptr) {
    return impl_->AddAndStartRule(rule, out_status);
  }
  bool StartRule(const std::string& rule_id, RuleStatus* out_status = nullptr) {
    return impl_->StartRule(rule_id, out_status);
  }
  bool StopRule(const std::string& rule_id, bool close_active_streams = true) {
    return impl_->StopRule(rule_id, close_active_streams);
  }
  bool RemoveRule(const std::string& rule_id) {
    return impl_->RemoveRule(rule_id);
  }
  std::vector<RuleStatus> GetRuleStatuses() const {
    return impl_->GetRuleStatuses();
  }
  std::optional<RuleStatus> GetRuleStatus(const std::string& rule_id) const {
    return impl_->GetRuleStatus(rule_id);
  }

  // Client direct single-stream mode (for CLI --stdio / SSH ProxyCommand).
  uint32_t OpenDirectStream(const std::string& remote_host,
                            uint16_t remote_port,
                            DirectStreamCallbacks callbacks) {
    return impl_->OpenDirectStream(remote_host, remote_port,
                                   std::move(callbacks));
  }
  DirectSendResult SendDirectData(uint32_t stream_id, const char* data,
                                  std::size_t size) {
    return impl_->SendDirectData(stream_id, data, size);
  }
  void AcknowledgeDirectConsumed(uint32_t stream_id, std::size_t bytes) {
    impl_->AcknowledgeDirectConsumed(stream_id, bytes);
  }
  void HalfCloseDirectStream(uint32_t stream_id) {
    impl_->HalfCloseDirectStream(stream_id);
  }
  void CloseDirectStream(uint32_t stream_id, ErrorCode reason = ErrorCode::Ok) {
    impl_->CloseDirectStream(stream_id, reason);
  }

  // Host policy & session lifecycle controls.
  void SetHostPolicy(PortForwardMode mode,
                     std::vector<uint16_t> reserved_loopback_ports = {},
                     bool close_incompatible_streams = true) {
    impl_->SetHostPolicy(mode, std::move(reserved_loopback_ports),
                         close_incompatible_streams);
  }
  void CloseAllHostStreams(ErrorCode reason = ErrorCode::PolicyDenied) {
    impl_->CloseAllHostStreams(reason);
  }
  void CloseAllStreams(ErrorCode reason = ErrorCode::Ok) {
    impl_->CloseAllStreams(reason);
  }
  HostStats GetHostStats() const { return impl_->GetHostStats(); }

  void SetStatusCallback(std::function<void()> callback) {
    impl_->SetStatusCallback(std::move(callback));
  }
  void SetAuditCallback(std::function<void(const AuditEvent&)> callback) {
    impl_->SetAuditCallback(std::move(callback));
  }

 private:
  struct Impl : public std::enable_shared_from_this<Impl> {
    using Clock = std::chrono::steady_clock;
    using Tcp = asio::ip::tcp;

    enum class StreamRole : uint8_t {
      ClientSocket = 0,
      ClientDirect = 1,
      HostSocket = 2,
    };

    enum class StreamState : uint8_t {
      Opening = 0,
      Open = 1,
      Closing = 2,
    };

    struct PendingTxChunk {
      std::vector<char> frame;
      std::size_t payload_len = 0;
    };

    struct Stream {
      uint32_t id = 0;
      StreamRole role = StreamRole::HostSocket;
      StreamState state = StreamState::Opening;
      std::string rule_id;
      std::string target_host;
      std::string resolved_ip;
      uint16_t target_port = 0;

      std::unique_ptr<Tcp::socket> socket;
      std::unique_ptr<Tcp::resolver> resolver;
      std::unique_ptr<asio::steady_timer> connect_timer;
      std::unique_ptr<asio::steady_timer> half_close_timer;

      std::array<char, kMaxPayloadBytes> read_buf{};
      bool read_in_progress = false;
      bool read_paused = false;

      uint32_t remote_send_window = 0;
      uint32_t local_recv_window = 0;
      uint32_t consumed_since_window_update = 0;

      std::deque<PendingTxChunk> tx_chunks;
      std::size_t tx_queued_bytes = 0;
      bool in_rr_queue = false;

      std::deque<std::vector<char>> rx_write_queue;
      bool rx_write_in_progress = false;

      bool local_eof = false;
      bool pending_local_half_close = false;
      bool local_half_close_sent = false;
      bool remote_eof = false;
      bool remote_closed = false;
      ErrorCode remote_close_reason = ErrorCode::Ok;
      bool local_shutdown_sent = false;
      bool direct_writable_notified = true;

      uint64_t bytes_sent = 0;
      uint64_t bytes_received = 0;
      bool destroyed = false;

      DirectStreamCallbacks direct_callbacks;
    };

    struct RuleEntry {
      ForwardRule config;
      RuleStatus status;
      std::unique_ptr<Tcp::acceptor> acceptor;
    };

    Impl(SendFrameFn send_frame, EngineConfig config)
        : send_frame_(std::move(send_frame)),
          config_(SanitizeConfig(std::move(config))),
          tx_retry_timer_(io_),
          open_tokens_(static_cast<double>(config_.max_opens_per_second)),
          last_token_refill_(Clock::now()) {
      host_stats_.mode = config_.host_mode;
      SyncSnapshotsLocked();
    }

    static EngineConfig SanitizeConfig(EngineConfig cfg) {
      cfg.stream_window_bytes = std::clamp<uint32_t>(
          cfg.stream_window_bytes, static_cast<uint32_t>(kMaxPayloadBytes),
          kMaxStreamWindowBytes);
      cfg.window_update_threshold = std::clamp<uint32_t>(
          cfg.window_update_threshold, static_cast<uint32_t>(kMaxPayloadBytes),
          cfg.stream_window_bytes);
      if (cfg.max_session_queued_bytes < cfg.stream_window_bytes) {
        cfg.max_session_queued_bytes = cfg.stream_window_bytes;
      }
      if (cfg.max_streams == 0 || cfg.max_streams > 1024) {
        cfg.max_streams = kMaxStreamsPerSession;
      }
      if (cfg.max_opens_per_second == 0) {
        cfg.max_opens_per_second = kMaxOpensPerSecond;
      }
      if (cfg.connect_timeout_ms < 100) {
        cfg.connect_timeout_ms = kDefaultConnectTimeoutMs;
      }
      if (cfg.half_close_timeout_ms < 100) {
        cfg.half_close_timeout_ms = kDefaultHalfCloseTimeoutMs;
      }
      if (cfg.retry_interval_ms < 1 || cfg.retry_interval_ms > 200) {
        cfg.retry_interval_ms = 5;
      }
      if (cfg.max_control_queue_frames == 0) {
        cfg.max_control_queue_frames = kMaxTotalControlQueueFrames;
      }
      if (cfg.max_control_queue_bytes == 0) {
        cfg.max_control_queue_bytes = kMaxTotalControlQueueBytes;
      }
      if (cfg.max_pending_rx_frames == 0) {
        cfg.max_pending_rx_frames = kMaxPendingRxFrames;
      }
      if (cfg.max_pending_rx_bytes == 0) {
        cfg.max_pending_rx_bytes = kMaxPendingRxBytes;
      }
      return cfg;
    }

    bool Start() {
      std::lock_guard<std::mutex> lock(lifecycle_mutex_);
      if (running_.load(std::memory_order_acquire)) return true;
      if (!send_frame_) return false;

      {
        std::lock_guard<std::mutex> post_lock(post_mutex_);
        io_.restart();
        work_guard_.emplace(asio::make_work_guard(io_));
        stopping_.store(false, std::memory_order_release);
        overflow_disconnected_.store(false, std::memory_order_release);
        overflow_disconnect_posted_ = false;
        pending_rx_frames_ = 0;
        pending_rx_bytes_ = 0;
        control_tx_bytes_ = 0;
        running_.store(true, std::memory_order_release);
      }

      auto self = shared_from_this();
      worker_ = std::thread([self]() {
        self->io_.run();
      });
      return true;
    }

    void Stop() {
      std::thread worker_to_join;
      {
        std::lock_guard<std::mutex> lock(lifecycle_mutex_);
        if (!running_.load(std::memory_order_acquire)) return;
        {
          std::lock_guard<std::mutex> post_lock(post_mutex_);
          if (stopping_.exchange(true, std::memory_order_acq_rel)) return;
          auto self = shared_from_this();
          asio::post(io_, [self]() { self->ShutdownOnIoThread(); });
        }

        if (worker_.joinable() &&
            worker_.get_id() != std::this_thread::get_id()) {
          worker_to_join = std::move(worker_);
        }
      }

      if (worker_to_join.joinable()) {
        worker_to_join.join();
      }
      {
        std::lock_guard<std::mutex> post_lock(post_mutex_);
        running_.store(false, std::memory_order_release);
      }
    }

    bool Running() const {
      return running_.load(std::memory_order_acquire) &&
             !stopping_.load(std::memory_order_acquire) &&
             !overflow_disconnected_.load(std::memory_order_acquire);
    }

    bool TunnelDisconnected() const {
      return overflow_disconnected_.load(std::memory_order_acquire);
    }

    void OnReceiveFrame(const char* data, std::size_t size) {
      FrameView check{};
      if (!DecodeFrame(data, size, &check)) return;

      std::vector<char> copy(data, data + size);
      auto self = shared_from_this();
      std::lock_guard<std::mutex> post_lock(post_mutex_);
      if (!running_.load(std::memory_order_acquire) ||
          stopping_.load(std::memory_order_acquire) ||
          overflow_disconnected_.load(std::memory_order_acquire)) {
        return;
      }
      if (pending_rx_frames_ >= config_.max_pending_rx_frames ||
          size > config_.max_pending_rx_bytes ||
          pending_rx_bytes_ > config_.max_pending_rx_bytes - size) {
        if (!overflow_disconnect_posted_) {
          overflow_disconnect_posted_ = true;
          asio::post(io_, [self]() {
            if (!self->stopping_.load(std::memory_order_acquire)) {
              self->DisconnectTunnelOnQueueOverflow();
            }
          });
        }
        return;
      }
      pending_rx_frames_ += 1;
      pending_rx_bytes_ += size;
      asio::post(io_, [self, bytes = std::move(copy)]() mutable {
        const std::size_t frame_bytes = bytes.size();
        {
          std::lock_guard<std::mutex> lock(self->post_mutex_);
          if (self->pending_rx_frames_ > 0) self->pending_rx_frames_ -= 1;
          self->pending_rx_bytes_ = self->pending_rx_bytes_ >= frame_bytes
                                        ? self->pending_rx_bytes_ - frame_bytes
                                        : 0;
        }
        if (self->stopping_.load(std::memory_order_acquire) ||
            self->overflow_disconnected_.load(std::memory_order_acquire)) {
          return;
        }
        self->HandleIncomingFrame(bytes.data(), bytes.size());
      });
    }

    bool AddAndStartRule(const ForwardRule& rule, RuleStatus* out_status) {
      if (!Running()) {
        if (out_status) {
          RuleStatus st{};
          st.id = rule.id;
          st.state = RuleState::Error;
          st.last_error = ErrorCode::PolicyDenied;
          st.error_message = "engine_not_running";
          *out_status = std::move(st);
        }
        return false;
      }

      std::string canonical_bind;
      if (rule.id.empty() || rule.remote_port == 0 ||
          !IsValidTargetHostSyntax(rule.remote_host) ||
          !IsAllowedLocalBindHost(rule.bind_host, &canonical_bind)) {
        if (out_status) {
          RuleStatus st{};
          st.id = rule.id;
          st.label = rule.label;
          st.bind_host = rule.bind_host;
          st.requested_local_port = rule.local_port;
          st.remote_host = rule.remote_host;
          st.remote_port = rule.remote_port;
          st.state = RuleState::Error;
          st.last_error = ErrorCode::TargetForbidden;
          st.error_message = "invalid_rule_parameters";
          *out_status = std::move(st);
        }
        return false;
      }

      ForwardRule normalized = rule;
      normalized.bind_host = canonical_bind;

      return RunOnIoSync<bool>([this, normalized = std::move(normalized),
                                out_status]() mutable {
        auto it = rules_.find(normalized.id);
        if (it != rules_.end()) {
          StopRuleOnIo(normalized.id, true);
          it->second->config = normalized;
          it->second->status.label = normalized.label;
          it->second->status.bind_host = normalized.bind_host;
          it->second->status.requested_local_port = normalized.local_port;
          it->second->status.remote_host = normalized.remote_host;
          it->second->status.remote_port = normalized.remote_port;
        } else {
          auto entry = std::make_unique<RuleEntry>();
          entry->config = normalized;
          entry->status.id = normalized.id;
          entry->status.label = normalized.label;
          entry->status.bind_host = normalized.bind_host;
          entry->status.requested_local_port = normalized.local_port;
          entry->status.remote_host = normalized.remote_host;
          entry->status.remote_port = normalized.remote_port;
          rules_.emplace(normalized.id, std::move(entry));
        }

        const bool started = StartRuleOnIo(normalized.id);
        if (out_status) {
          *out_status = rules_.at(normalized.id)->status;
        }
        return started;
      }, false);
    }

    bool StartRule(const std::string& rule_id, RuleStatus* out_status) {
      if (!Running()) return false;
      return RunOnIoSync<bool>([this, rule_id, out_status]() {
        const bool ok = StartRuleOnIo(rule_id);
        if (out_status) {
          const auto it = rules_.find(rule_id);
          if (it != rules_.end()) *out_status = it->second->status;
        }
        return ok;
      }, false);
    }

    bool StopRule(const std::string& rule_id, bool close_active_streams) {
      if (!Running()) return false;
      return RunOnIoSync<bool>([this, rule_id, close_active_streams]() {
        return StopRuleOnIo(rule_id, close_active_streams);
      }, false);
    }

    bool RemoveRule(const std::string& rule_id) {
      if (!Running()) return false;
      return RunOnIoSync<bool>([this, rule_id]() {
        const auto it = rules_.find(rule_id);
        if (it == rules_.end()) return false;
        StopRuleOnIo(rule_id, true);
        rules_.erase(it);
        PublishSnapshots();
        return true;
      }, false);
    }

    std::vector<RuleStatus> GetRuleStatuses() const {
      std::lock_guard<std::mutex> lock(snapshot_mutex_);
      return rule_snapshots_;
    }

    std::optional<RuleStatus> GetRuleStatus(const std::string& rule_id) const {
      std::lock_guard<std::mutex> lock(snapshot_mutex_);
      for (const auto& entry : rule_snapshots_) {
        if (entry.id == rule_id) return entry;
      }
      return std::nullopt;
    }

    uint32_t OpenDirectStream(const std::string& remote_host,
                              uint16_t remote_port,
                              DirectStreamCallbacks callbacks) {
      if (!Running() || remote_port == 0 ||
          !IsValidTargetHostSyntax(remote_host)) {
        return 0;
      }
      return RunOnIoSync<uint32_t>(
          [this, remote_host, remote_port,
           cb = std::move(callbacks)]() mutable -> uint32_t {
            if (streams_.size() >= config_.max_streams) return 0;
            const uint32_t sid = AllocateClientStreamId();
            if (sid == 0) return 0;

            auto stream = std::make_shared<Stream>();
            stream->id = sid;
            stream->role = StreamRole::ClientDirect;
            stream->state = StreamState::Opening;
            stream->target_host = remote_host;
            stream->target_port = remote_port;
            stream->local_recv_window = config_.stream_window_bytes;
            stream->direct_callbacks = std::move(cb);

            OpenRequest req{};
            req.addr_type = ClassifyAddressType(remote_host);
            req.port = remote_port;
            req.host = remote_host;
            req.initial_window = stream->local_recv_window;
            auto frame = EncodeOpen(sid, req);
            if (frame.empty()) return 0;

            streams_.emplace(sid, stream);
            StartConnectTimer(stream);
            EnqueueControlFrame(std::move(frame));
            PumpTx();
            return sid;
          },
          0u);
    }

    DirectSendResult SendDirectData(uint32_t stream_id, const char* data,
                                    std::size_t size) {
      DirectSendResult result{};
      if (!Running() || stream_id == 0 || (!data && size > 0)) {
        result.closed = true;
        return result;
      }
      if (size == 0) return result;

      std::vector<char> copy(data, data + size);
      return RunOnIoSync<DirectSendResult>(
          [this, stream_id, bytes = std::move(copy)]() {
            DirectSendResult res{};
            const auto it = streams_.find(stream_id);
            if (it == streams_.end() ||
                it->second->role != StreamRole::ClientDirect ||
                it->second->destroyed || it->second->local_eof) {
              res.closed = true;
              return res;
            }
            auto stream = it->second;
            if (stream->state != StreamState::Open) {
              res.would_block = true;
              stream->direct_writable_notified = false;
              return res;
            }

            std::size_t offset = 0;
            while (offset < bytes.size()) {
              if (tx_blocked_ || stream->remote_send_window == 0 ||
                  stream->tx_queued_bytes >= config_.stream_window_bytes ||
                  session_tx_queued_bytes_ >= config_.max_session_queued_bytes) {
                res.would_block = true;
                stream->direct_writable_notified = false;
                break;
              }
              const std::size_t stream_room =
                  config_.stream_window_bytes - stream->tx_queued_bytes;
              const std::size_t session_room =
                  config_.max_session_queued_bytes - session_tx_queued_bytes_;
              const std::size_t chunk = std::min<std::size_t>(
                  {bytes.size() - offset, kMaxPayloadBytes,
                   static_cast<std::size_t>(stream->remote_send_window),
                   stream_room, session_room});
              if (chunk == 0) {
                res.would_block = true;
                stream->direct_writable_notified = false;
                break;
              }
              EnqueueStreamData(stream, bytes.data() + offset, chunk);
              offset += chunk;
            }
            res.accepted_bytes = offset;
            if (offset > 0) PumpTx();
            return res;
          },
          DirectSendResult{0, false, true});
    }

    void AcknowledgeDirectConsumed(uint32_t stream_id, std::size_t bytes) {
      if (stream_id == 0 || bytes == 0) return;
      auto self = shared_from_this();
      std::lock_guard<std::mutex> post_lock(post_mutex_);
      if (!running_.load(std::memory_order_acquire) ||
          stopping_.load(std::memory_order_acquire)) {
        return;
      }
      asio::post(io_, [self, stream_id, bytes]() {
        const auto it = self->streams_.find(stream_id);
        if (it == self->streams_.end() ||
            it->second->role != StreamRole::ClientDirect ||
            it->second->destroyed) {
          return;
        }
        auto stream = it->second;
        self->AccountConsumedAndMaybeUpdateWindow(stream, bytes);
      });
    }

    void HalfCloseDirectStream(uint32_t stream_id) {
      if (stream_id == 0) return;
      auto self = shared_from_this();
      std::lock_guard<std::mutex> post_lock(post_mutex_);
      if (!running_.load(std::memory_order_acquire) ||
          stopping_.load(std::memory_order_acquire)) {
        return;
      }
      asio::post(io_, [self, stream_id]() {
        const auto it = self->streams_.find(stream_id);
        if (it == self->streams_.end() ||
            it->second->role != StreamRole::ClientDirect ||
            it->second->destroyed) {
          return;
        }
        auto stream = it->second;
        self->HandleLocalEof(stream);
      });
    }

    void CloseDirectStream(uint32_t stream_id, ErrorCode reason) {
      if (stream_id == 0) return;
      auto self = shared_from_this();
      std::lock_guard<std::mutex> post_lock(post_mutex_);
      if (!running_.load(std::memory_order_acquire) ||
          stopping_.load(std::memory_order_acquire)) {
        return;
      }
      asio::post(io_, [self, stream_id, reason]() {
        const auto it = self->streams_.find(stream_id);
        if (it == self->streams_.end() ||
            it->second->role != StreamRole::ClientDirect) {
          return;
        }
        auto stream = it->second;
        self->SendResetAndDestroy(stream, reason, false);
      });
    }

    void SetHostPolicy(PortForwardMode mode,
                       std::vector<uint16_t> reserved_loopback_ports,
                       bool close_incompatible_streams) {
      if (!Running()) {
        std::lock_guard<std::mutex> lock(snapshot_mutex_);
        config_.host_mode = mode;
        config_.reserved_loopback_ports = std::move(reserved_loopback_ports);
        host_stats_.mode = mode;
        host_stats_snapshot_.mode = mode;
        return;
      }
      RunOnIoSync<int>(
          [this, mode, reserved = std::move(reserved_loopback_ports),
           close_incompatible_streams]() mutable {
            config_.host_mode = mode;
            config_.reserved_loopback_ports = std::move(reserved);
            host_stats_.mode = mode;

            if (close_incompatible_streams) {
              std::vector<std::shared_ptr<Stream>> to_close;
              for (const auto& kv : streams_) {
                const auto& st = kv.second;
                if (st->role != StreamRole::HostSocket) continue;
                bool keep = false;
                if (!st->resolved_ip.empty()) {
                  keep = ValidateResolvedIp(
                             mode, st->resolved_ip, st->target_port,
                             config_.reserved_loopback_ports) == ErrorCode::Ok;
                } else if (mode != PortForwardMode::Disabled) {
                  const auto check = ValidateTargetRequest(
                      mode, st->target_host, st->target_port,
                      config_.reserved_loopback_ports);
                  keep = (check.error == ErrorCode::Ok) &&
                         (!check.needs_dns || mode == PortForwardMode::Lan);
                }
                if (!keep) to_close.push_back(st);
              }
              for (const auto& st : to_close) {
                SendResetAndDestroy(st, ErrorCode::PolicyDenied, true);
              }
            }
            PublishSnapshots();
            return 0;
          },
          0);
    }

    void CloseAllHostStreams(ErrorCode reason) {
      if (!Running()) return;
      RunOnIoSync<int>(
          [this, reason]() {
            std::vector<std::shared_ptr<Stream>> host_streams;
            for (const auto& kv : streams_) {
              if (kv.second->role == StreamRole::HostSocket) {
                host_streams.push_back(kv.second);
              }
            }
            for (const auto& st : host_streams) {
              SendResetAndDestroy(st, reason, true);
            }
            PublishSnapshots();
            return 0;
          },
          0);
    }

    void CloseAllStreams(ErrorCode reason) {
      if (!Running()) return;
      RunOnIoSync<int>(
          [this, reason]() {
            std::vector<std::shared_ptr<Stream>> all;
            all.reserve(streams_.size());
            for (const auto& kv : streams_) all.push_back(kv.second);
            for (const auto& st : all) {
              SendResetAndDestroy(st, reason, true);
            }
            PublishSnapshots();
            return 0;
          },
          0);
    }

    HostStats GetHostStats() const {
      std::lock_guard<std::mutex> lock(snapshot_mutex_);
      return host_stats_snapshot_;
    }

    void SetStatusCallback(std::function<void()> callback) {
      std::lock_guard<std::mutex> lock(callback_mutex_);
      on_status_changed_ = std::move(callback);
    }

    void SetAuditCallback(std::function<void(const AuditEvent&)> callback) {
      std::lock_guard<std::mutex> lock(callback_mutex_);
      on_audit_ = std::move(callback);
    }

   private:
    template <typename T, typename Fn>
    T RunOnIoSync(Fn&& fn, T fallback) {
      if (worker_.get_id() == std::this_thread::get_id()) {
        return fn();
      }
      auto promise = std::make_shared<std::promise<T>>();
      auto future = promise->get_future();
      {
        std::lock_guard<std::mutex> post_lock(post_mutex_);
        if (!running_.load(std::memory_order_acquire) ||
            stopping_.load(std::memory_order_acquire)) {
          return fallback;
        }
        auto self = shared_from_this();
        asio::post(io_, [self, promise, fallback,
                         func = std::forward<Fn>(fn)]() mutable {
          if (self->stopping_.load(std::memory_order_acquire)) {
            promise->set_value(std::move(fallback));
            return;
          }
          try {
            promise->set_value(func());
          } catch (...) {
            promise->set_value(std::move(fallback));
          }
        });
      }
      return future.get();
    }

    static AddressType ClassifyAddressType(std::string_view host) {
      if (host == "127.0.0.1" || host == "::1" || host == "[::1]") {
        return AddressType::Loopback;
      }
      if (host.size() == 9) {
        std::string lower;
        lower.reserve(9);
        for (unsigned char ch : host) {
          lower.push_back(static_cast<char>(std::tolower(ch)));
        }
        if (lower == "localhost") return AddressType::Loopback;
      }
      ParsedIp parsed{};
      if (ParseNumericIp(host, &parsed)) return AddressType::Ip;
      return AddressType::Host;
    }

    uint32_t AllocateClientStreamId() {
      // Odd IDs (1, 3, 5, ...) reserved for client-initiated streams.
      for (std::size_t attempts = 0; attempts < 1024; ++attempts) {
        uint32_t candidate = next_client_stream_id_;
        next_client_stream_id_ += 2u;
        if (next_client_stream_id_ == 0 || (next_client_stream_id_ & 1u) == 0) {
          next_client_stream_id_ = 1u;
        }
        if (candidate != 0 && streams_.find(candidate) == streams_.end()) {
          return candidate;
        }
      }
      return 0;
    }

    bool ConsumeOpenToken() {
      const auto now = Clock::now();
      const double elapsed =
          std::chrono::duration<double>(now - last_token_refill_).count();
      last_token_refill_ = now;
      const double max_tokens =
          static_cast<double>(config_.max_opens_per_second);
      open_tokens_ =
          std::min(max_tokens, open_tokens_ + elapsed * max_tokens);
      if (open_tokens_ < 1.0) return false;
      open_tokens_ -= 1.0;
      return true;
    }

    void ShutdownOnIoThread() {
      tx_retry_timer_.cancel();
      for (auto& kv : rules_) {
        if (kv.second->acceptor) {
          asio::error_code ec;
          kv.second->acceptor->close(ec);
          kv.second->acceptor.reset();
        }
        kv.second->status.state = RuleState::Stopped;
        kv.second->status.bound_local_port = 0;
        kv.second->status.active_connections = 0;
      }

      std::vector<std::shared_ptr<Stream>> active;
      active.reserve(streams_.size());
      for (const auto& kv : streams_) active.push_back(kv.second);
      for (const auto& st : active) {
        DestroyStream(st, ErrorCode::Ok, false, false);
      }

      control_tx_queue_.clear();
      control_tx_bytes_ = 0;
      rr_ready_streams_.clear();
      session_tx_queued_bytes_ = 0;
      tx_blocked_ = false;
      PublishSnapshots();
      work_guard_.reset();
    }

    void DisconnectTunnelOnQueueOverflow() {
      if (overflow_disconnected_.exchange(true, std::memory_order_acq_rel)) {
        return;
      }
      tx_retry_timer_.cancel();
      tx_retry_scheduled_ = false;
      tx_blocked_ = false;
      control_tx_queue_.clear();
      control_tx_bytes_ = 0;
      rr_ready_streams_.clear();
      session_tx_queued_bytes_ = 0;

      for (auto& kv : rules_) {
        if (kv.second->acceptor) {
          asio::error_code ec;
          kv.second->acceptor->cancel(ec);
          kv.second->acceptor->close(ec);
          kv.second->acceptor.reset();
        }
        kv.second->status.state = RuleState::Error;
        kv.second->status.bound_local_port = 0;
        kv.second->status.last_error = ErrorCode::LimitExceeded;
        kv.second->status.error_message = "control_queue_overflow";
      }

      std::vector<std::shared_ptr<Stream>> active;
      active.reserve(streams_.size());
      for (const auto& kv : streams_) active.push_back(kv.second);
      for (const auto& st : active) {
        DestroyStream(st, ErrorCode::LimitExceeded, true, true);
      }
      PublishSnapshots();
    }

    bool StartRuleOnIo(const std::string& rule_id) {
      const auto it = rules_.find(rule_id);
      if (it == rules_.end()) return false;
      auto& entry = *it->second;

      if (entry.acceptor && entry.acceptor->is_open()) {
        return true;
      }

      std::string canonical_bind;
      if (!IsAllowedLocalBindHost(entry.config.bind_host, &canonical_bind)) {
        entry.status.state = RuleState::Error;
        entry.status.last_error = ErrorCode::TargetForbidden;
        entry.status.error_message = "non_loopback_bind_forbidden";
        PublishSnapshots();
        return false;
      }

      asio::error_code ec;
      const auto bind_addr = asio::ip::make_address(canonical_bind, ec);
      if (ec) {
        entry.status.state = RuleState::Error;
        entry.status.last_error = ErrorCode::TargetForbidden;
        entry.status.error_message = ec.message();
        PublishSnapshots();
        return false;
      }

      Tcp::endpoint endpoint(bind_addr, entry.config.local_port);
      auto acceptor = std::make_unique<Tcp::acceptor>(io_);
      acceptor->open(endpoint.protocol(), ec);
      if (!ec) {
#ifndef _WIN32
        // POSIX SO_REUSEADDR avoids TIME_WAIT bind failures without allowing
        // port hijacking. Never set SO_REUSEADDR on Windows.
        acceptor->set_option(Tcp::acceptor::reuse_address(true), ec);
#endif
      }
      if (!ec) acceptor->bind(endpoint, ec);
      if (!ec) acceptor->listen(asio::socket_base::max_listen_connections, ec);

      if (ec) {
        asio::error_code close_ec;
        acceptor->close(close_ec);
        entry.status.state = RuleState::Error;
        entry.status.bound_local_port = 0;
        entry.status.last_error = ErrorCode::ConnectRefused;
        entry.status.error_message = ec.message();
        PublishSnapshots();
        return false;
      }

      const auto bound = acceptor->local_endpoint(ec);
      entry.acceptor = std::move(acceptor);
      entry.status.state = RuleState::Listening;
      entry.status.bound_local_port = ec ? entry.config.local_port : bound.port();
      entry.status.last_error = ErrorCode::Ok;
      entry.status.error_message.clear();
      StartAccept(rule_id);
      PublishSnapshots();
      return true;
    }

    bool StopRuleOnIo(const std::string& rule_id, bool close_active_streams) {
      const auto it = rules_.find(rule_id);
      if (it == rules_.end()) return false;
      auto& entry = *it->second;

      if (entry.acceptor) {
        asio::error_code ec;
        entry.acceptor->cancel(ec);
        entry.acceptor->close(ec);
        entry.acceptor.reset();
      }
      entry.status.state = RuleState::Stopped;
      entry.status.bound_local_port = 0;

      if (close_active_streams) {
        std::vector<std::shared_ptr<Stream>> owned;
        for (const auto& kv : streams_) {
          if (kv.second->role == StreamRole::ClientSocket &&
              kv.second->rule_id == rule_id) {
            owned.push_back(kv.second);
          }
        }
        for (const auto& st : owned) {
          SendResetAndDestroy(st, ErrorCode::Ok, true);
        }
      }

      PublishSnapshots();
      return true;
    }

    void StartAccept(const std::string& rule_id) {
      const auto it = rules_.find(rule_id);
      if (it == rules_.end() || !it->second->acceptor ||
          !it->second->acceptor->is_open()) {
        return;
      }

      auto socket = std::make_shared<Tcp::socket>(io_);
      auto weak_self = weak_from_this();
      it->second->acceptor->async_accept(
          *socket, [weak_self, rule_id, socket](const asio::error_code& ec) {
            auto self = weak_self.lock();
            if (!self || self->stopping_.load(std::memory_order_acquire)) return;
            self->OnAccepted(rule_id, std::move(*socket), ec);
          });
    }

    void OnAccepted(const std::string& rule_id, Tcp::socket socket,
                    const asio::error_code& ec) {
      const auto it = rules_.find(rule_id);
      if (it == rules_.end() || !it->second->acceptor ||
          !it->second->acceptor->is_open()) {
        return;
      }

      if (ec) {
        if (ec != asio::error::operation_aborted) {
          it->second->status.last_error = ErrorCode::ConnectRefused;
          it->second->status.error_message = ec.message();
          PublishSnapshots();
          StartAccept(rule_id);
        }
        return;
      }

      // Immediately schedule next accept so concurrent clients are never blocked.
      StartAccept(rule_id);

      auto& entry = *it->second;
      if (streams_.size() >= config_.max_streams) {
        asio::error_code close_ec;
        socket.close(close_ec);
        entry.status.last_error = ErrorCode::LimitExceeded;
        entry.status.error_message = "max_streams_exceeded";
        PublishSnapshots();
        return;
      }

      const uint32_t sid = AllocateClientStreamId();
      if (sid == 0) {
        asio::error_code close_ec;
        socket.close(close_ec);
        return;
      }

      asio::error_code opt_ec;
      socket.set_option(Tcp::no_delay(true), opt_ec);

      auto stream = std::make_shared<Stream>();
      stream->id = sid;
      stream->role = StreamRole::ClientSocket;
      stream->state = StreamState::Opening;
      stream->rule_id = rule_id;
      stream->target_host = entry.config.remote_host;
      stream->target_port = entry.config.remote_port;
      stream->local_recv_window = config_.stream_window_bytes;
      stream->socket = std::make_unique<Tcp::socket>(std::move(socket));

      OpenRequest req{};
      req.addr_type = ClassifyAddressType(entry.config.remote_host);
      req.port = entry.config.remote_port;
      req.host = entry.config.remote_host;
      req.initial_window = stream->local_recv_window;
      auto frame = EncodeOpen(sid, req);
      if (frame.empty()) {
        asio::error_code close_ec;
        stream->socket->close(close_ec);
        entry.status.last_error = ErrorCode::TargetForbidden;
        entry.status.error_message = "invalid_remote_target";
        PublishSnapshots();
        return;
      }

      streams_.emplace(sid, stream);
      entry.status.active_connections += 1;
      entry.status.total_connections += 1;
      StartConnectTimer(stream);
      EnqueueControlFrame(std::move(frame));
      PumpTx();
      PublishSnapshots();
    }

    void StartConnectTimer(const std::shared_ptr<Stream>& stream) {
      stream->connect_timer = std::make_unique<asio::steady_timer>(io_);
      stream->connect_timer->expires_after(
          std::chrono::milliseconds(config_.connect_timeout_ms));
      auto weak_self = weak_from_this();
      std::weak_ptr<Stream> weak_stream = stream;
      stream->connect_timer->async_wait(
          [weak_self, weak_stream](const asio::error_code& ec) {
            if (ec) return;
            auto self = weak_self.lock();
            auto st = weak_stream.lock();
            if (!self || !st || st->destroyed ||
                st->state != StreamState::Opening) {
              return;
            }
            if (st->role == StreamRole::HostSocket) {
              self->RejectHostOpen(st->id, st->target_host, st->resolved_ip,
                                   st->target_port, ErrorCode::ConnectTimeout);
              self->DestroyStream(st, ErrorCode::ConnectTimeout, false, false);
            } else {
              self->RecordClientRuleError(st->rule_id, ErrorCode::ConnectTimeout,
                                          "connect_timeout");
              self->SendResetAndDestroy(st, ErrorCode::ConnectTimeout, true);
            }
          });
    }

    void StartHalfCloseTimer(const std::shared_ptr<Stream>& stream) {
      if (stream->half_close_timer) return;
      stream->half_close_timer = std::make_unique<asio::steady_timer>(io_);
      stream->half_close_timer->expires_after(
          std::chrono::milliseconds(config_.half_close_timeout_ms));
      auto weak_self = weak_from_this();
      std::weak_ptr<Stream> weak_stream = stream;
      stream->half_close_timer->async_wait(
          [weak_self, weak_stream](const asio::error_code& ec) {
            if (ec) return;
            auto self = weak_self.lock();
            auto st = weak_stream.lock();
            if (!self || !st || st->destroyed) return;
            self->EnqueueControlFrame(EncodeClose(st->id, ErrorCode::Ok));
            self->PumpTx();
            self->DestroyStream(st, ErrorCode::Ok, false, true);
          });
    }

    void HandleIncomingFrame(const char* data, std::size_t size) {
      FrameView frame{};
      if (!DecodeFrame(data, size, &frame)) return;

      switch (frame.header.type) {
        case FrameType::Open:
          HandleOpen(frame);
          break;
        case FrameType::OpenAck:
          HandleOpenAck(frame);
          break;
        case FrameType::Data:
          HandleData(frame);
          break;
        case FrameType::WindowUpdate:
          HandleWindowUpdate(frame);
          break;
        case FrameType::HalfClose:
          HandleHalfClose(frame);
          break;
        case FrameType::Close:
          HandleCloseOrReset(frame, false);
          break;
        case FrameType::Reset:
          HandleCloseOrReset(frame, true);
          break;
        case FrameType::Ping:
          if (control_tx_queue_.size() < kMaxControlQueueSize) {
            EnqueueControlFrame(EncodePong(frame.header.arg, frame.payload,
                                           frame.payload_size));
            PumpTx();
          }
          break;
        case FrameType::Pong:
          break;
      }
    }

    void RejectHostOpen(uint32_t stream_id, const std::string& host,
                        const std::string& resolved_ip, uint16_t port,
                        ErrorCode err) {
      host_stats_.total_streams_rejected += 1;
      auto ack = EncodeOpenAckError(stream_id, err);
      if (!ack.empty()) {
        EnqueueControlFrame(std::move(ack));
        PumpTx();
      }
      EmitAudit({AuditEvent::Kind::StreamRejected, stream_id, host, resolved_ip,
                 port, err, 0, 0});
      PublishSnapshots();
    }

    void HandleOpen(const FrameView& frame) {
      const uint32_t sid = frame.header.stream_id;
      if (streams_.find(sid) != streams_.end()) {
        EnqueueControlFrame(EncodeReset(sid, ErrorCode::ProtocolError));
        PumpTx();
        return;
      }

      OpenRequest req{};
      if (!DecodeOpen(frame, &req)) {
        RejectHostOpen(sid, "", "", 0, ErrorCode::ProtocolError);
        return;
      }

      if (config_.host_mode == PortForwardMode::Disabled) {
        RejectHostOpen(sid, req.host, "", req.port, ErrorCode::PolicyDenied);
        return;
      }

      if (!ConsumeOpenToken() || streams_.size() >= config_.max_streams) {
        RejectHostOpen(sid, req.host, "", req.port, ErrorCode::LimitExceeded);
        return;
      }

      const TargetValidationResult validation = ValidateTargetRequest(
          config_.host_mode, req.host, req.port, config_.reserved_loopback_ports);
      if (validation.error != ErrorCode::Ok) {
        RejectHostOpen(sid, req.host, "", req.port, validation.error);
        return;
      }

      auto stream = std::make_shared<Stream>();
      stream->id = sid;
      stream->role = StreamRole::HostSocket;
      stream->state = StreamState::Opening;
      stream->target_host = req.host;
      stream->target_port = req.port;
      stream->remote_send_window =
          std::min(req.initial_window, config_.stream_window_bytes);
      stream->local_recv_window = config_.stream_window_bytes;
      stream->socket = std::make_unique<Tcp::socket>(io_);

      streams_.emplace(sid, stream);
      host_stats_.active_streams += 1;
      StartConnectTimer(stream);
      PublishSnapshots();

      if (!validation.needs_dns) {
        std::vector<Tcp::endpoint> endpoints;
        endpoints.reserve(validation.resolved_ips.size());
        for (const auto& ip_str : validation.resolved_ips) {
          asio::error_code ec;
          const auto addr = asio::ip::make_address(ip_str, ec);
          if (!ec) endpoints.emplace_back(addr, req.port);
        }
        if (endpoints.empty()) {
          RejectHostOpen(sid, req.host, "", req.port, ErrorCode::TargetForbidden);
          DestroyStream(stream, ErrorCode::TargetForbidden, false, false);
          return;
        }
        ConnectHostEndpoints(stream, std::move(endpoints), 0);
        return;
      }

      // Lan mode hostname: resolve first, validate EVERY resolved address, then
      // connect strictly by validated numeric endpoint (prevents DNS rebinding).
      stream->resolver = std::make_unique<Tcp::resolver>(io_);
      auto weak_self = weak_from_this();
      std::weak_ptr<Stream> weak_stream = stream;
      stream->resolver->async_resolve(
          req.host, std::to_string(req.port),
          [weak_self, weak_stream](const asio::error_code& ec,
                                   Tcp::resolver::results_type results) {
            auto self = weak_self.lock();
            auto st = weak_stream.lock();
            if (!self || !st || st->destroyed ||
                st->state != StreamState::Opening) {
              return;
            }
            st->resolver.reset();
            if (ec || results.empty()) {
              self->RejectHostOpen(st->id, st->target_host, "", st->target_port,
                                   ErrorCode::ConnectRefused);
              self->DestroyStream(st, ErrorCode::ConnectRefused, false, false);
              return;
            }

            std::vector<Tcp::endpoint> validated;
            for (const auto& item : results) {
              const std::string raw_ip = item.endpoint().address().to_string();
              std::string canonical;
              const ErrorCode verr = ValidateResolvedIp(
                  self->config_.host_mode, raw_ip, st->target_port,
                  self->config_.reserved_loopback_ports, &canonical);
              if (verr != ErrorCode::Ok) {
                // Reject the entire request if any DNS record points to a
                // forbidden/metadata/public address.
                self->RejectHostOpen(st->id, st->target_host, raw_ip,
                                     st->target_port, verr);
                self->DestroyStream(st, verr, false, false);
                return;
              }
              asio::error_code addr_ec;
              const auto addr = asio::ip::make_address(canonical, addr_ec);
              if (!addr_ec) {
                validated.emplace_back(addr, st->target_port);
              }
            }
            if (validated.empty()) {
              self->RejectHostOpen(st->id, st->target_host, "", st->target_port,
                                   ErrorCode::TargetForbidden);
              self->DestroyStream(st, ErrorCode::TargetForbidden, false, false);
              return;
            }
            self->ConnectHostEndpoints(st, std::move(validated), 0);
          });
    }

    void ConnectHostEndpoints(const std::shared_ptr<Stream>& stream,
                              std::vector<Tcp::endpoint> endpoints,
                              std::size_t index) {
      if (stream->destroyed || stream->state != StreamState::Opening) return;
      if (index >= endpoints.size()) {
        RejectHostOpen(stream->id, stream->target_host, stream->resolved_ip,
                       stream->target_port, ErrorCode::ConnectRefused);
        DestroyStream(stream, ErrorCode::ConnectRefused, false, false);
        return;
      }

      const Tcp::endpoint target = endpoints[index];
      stream->resolved_ip = target.address().to_string();

      asio::error_code close_ec;
      if (stream->socket->is_open()) stream->socket->close(close_ec);

      auto weak_self = weak_from_this();
      std::weak_ptr<Stream> weak_stream = stream;
      stream->socket->async_connect(
          target, [weak_self, weak_stream,
                   endpoints = std::move(endpoints),
                   index](const asio::error_code& ec) mutable {
            auto self = weak_self.lock();
            auto st = weak_stream.lock();
            if (!self || !st || st->destroyed ||
                st->state != StreamState::Opening) {
              return;
            }
            if (ec) {
              self->ConnectHostEndpoints(st, std::move(endpoints), index + 1);
              return;
            }

            if (st->connect_timer) {
              st->connect_timer->cancel();
              st->connect_timer.reset();
            }
            asio::error_code opt_ec;
            st->socket->set_option(Tcp::no_delay(true), opt_ec);
            st->state = StreamState::Open;
            self->host_stats_.total_streams_opened += 1;

            self->EnqueueControlFrame(
                EncodeOpenAckOk(st->id, st->local_recv_window));
            self->PumpTx();
            self->EmitAudit({AuditEvent::Kind::StreamOpened, st->id,
                             st->target_host, st->resolved_ip, st->target_port,
                             ErrorCode::Ok, 0, 0});
            self->PublishSnapshots();
            self->StartSocketRead(st);
          });
    }

    void HandleOpenAck(const FrameView& frame) {
      const auto it = streams_.find(frame.header.stream_id);
      if (it == streams_.end()) return;
      auto stream = it->second;
      if (stream->role == StreamRole::HostSocket ||
          stream->state != StreamState::Opening) {
        SendResetAndDestroy(stream, ErrorCode::ProtocolError, true);
        return;
      }

      if (stream->connect_timer) {
        stream->connect_timer->cancel();
        stream->connect_timer.reset();
      }

      const bool failed = (frame.header.flags & kOpenAckFlagFailed) != 0;
      if (failed) {
        const ErrorCode err = static_cast<ErrorCode>(frame.header.arg);
        if (stream->role == StreamRole::ClientSocket) {
          RecordClientRuleError(stream->rule_id, err, ErrorCodeName(err));
        } else if (stream->role == StreamRole::ClientDirect &&
                   stream->direct_callbacks.on_open) {
          stream->direct_callbacks.on_open(err);
        }
        DestroyStream(stream, err, false, false);
        return;
      }

      stream->state = StreamState::Open;
      stream->remote_send_window =
          std::min(frame.header.arg, config_.stream_window_bytes);

      if (stream->role == StreamRole::ClientSocket) {
        const auto rit = rules_.find(stream->rule_id);
        if (rit != rules_.end()) {
          rit->second->status.last_error = ErrorCode::Ok;
          rit->second->status.error_message.clear();
          PublishSnapshots();
        }
        StartSocketRead(stream);
      } else if (stream->role == StreamRole::ClientDirect) {
        if (stream->direct_callbacks.on_open) {
          stream->direct_callbacks.on_open(ErrorCode::Ok);
        }
        if (stream->destroyed) return;
        if (stream->pending_local_half_close && stream->tx_chunks.empty()) {
          stream->pending_local_half_close = false;
          stream->local_half_close_sent = true;
          EnqueueControlFrame(EncodeHalfClose(stream->id));
          PumpTx();
          if (!MaybeFinishHalfClosedStream(stream)) {
            StartHalfCloseTimer(stream);
          }
          return;
        }
        MaybeResumeReader(stream);
      }
    }

    void HandleData(const FrameView& frame) {
      const auto it = streams_.find(frame.header.stream_id);
      if (it == streams_.end()) return;
      auto stream = it->second;
      if (stream->destroyed || stream->state != StreamState::Open ||
          stream->remote_eof) {
        SendResetAndDestroy(stream, ErrorCode::ProtocolError, true);
        return;
      }

      const std::size_t n = frame.payload_size;
      if (n > stream->local_recv_window) {
        // Peer violated credit flow control window.
        SendResetAndDestroy(stream, ErrorCode::ProtocolError, true);
        return;
      }

      stream->local_recv_window -= static_cast<uint32_t>(n);
      stream->bytes_received += n;
      AccountReceivedBytes(stream, n);
      PublishSnapshots(false);

      if (stream->role == StreamRole::ClientDirect) {
        if (stream->direct_callbacks.on_data) {
          stream->direct_callbacks.on_data(frame.payload, n);
        } else {
          AccountConsumedAndMaybeUpdateWindow(stream, n);
        }
        return;
      }

      stream->rx_write_queue.emplace_back(frame.payload, frame.payload + n);
      if (!stream->rx_write_in_progress) {
        PumpSocketWrite(stream);
      }
    }

    void HandleWindowUpdate(const FrameView& frame) {
      const auto it = streams_.find(frame.header.stream_id);
      if (it == streams_.end()) return;
      auto stream = it->second;
      if (stream->destroyed || stream->state != StreamState::Open) return;

      const uint64_t next_window =
          static_cast<uint64_t>(stream->remote_send_window) + frame.header.arg;
      if (next_window > kMaxStreamWindowBytes) {
        SendResetAndDestroy(stream, ErrorCode::ProtocolError, true);
        return;
      }
      stream->remote_send_window = static_cast<uint32_t>(next_window);
      MaybeResumeReader(stream);
    }

    void HandleHalfClose(const FrameView& frame) {
      const auto it = streams_.find(frame.header.stream_id);
      if (it == streams_.end()) return;
      auto stream = it->second;
      if (stream->destroyed || stream->state != StreamState::Open) return;
      if (stream->remote_eof) return;
      stream->remote_eof = true;

      if (stream->role == StreamRole::ClientDirect) {
        if (stream->direct_callbacks.on_remote_eof) {
          stream->direct_callbacks.on_remote_eof();
        }
      } else if (stream->rx_write_queue.empty() && !stream->rx_write_in_progress) {
        ShutdownSocketSend(stream);
      }

      if (!MaybeFinishHalfClosedStream(stream)) {
        StartHalfCloseTimer(stream);
      }
    }

    void HandleCloseOrReset(const FrameView& frame, bool is_reset) {
      const auto it = streams_.find(frame.header.stream_id);
      if (it == streams_.end()) return;
      auto stream = it->second;
      const ErrorCode err = static_cast<ErrorCode>(frame.header.arg);
      if (is_reset) {
        if (err != ErrorCode::Ok && stream->role == StreamRole::ClientSocket) {
          RecordClientRuleError(stream->rule_id, err, ErrorCodeName(err));
        }
        DestroyStream(stream, err, true, true);
        return;
      }

      // Graceful CLOSE: never truncate already-received tail bytes waiting to
      // drain into the local TCP socket.
      stream->remote_eof = true;
      stream->remote_closed = true;
      stream->remote_close_reason = err;
      if (stream->role != StreamRole::ClientDirect &&
          (!stream->rx_write_queue.empty() || stream->rx_write_in_progress)) {
        StartHalfCloseTimer(stream);
        return;
      }
      if (stream->role != StreamRole::ClientDirect) {
        ShutdownSocketSend(stream);
      }
      DestroyStream(stream, err, false, true);
    }

    bool CanReadFromLocal(const std::shared_ptr<Stream>& stream) const {
      return !tx_blocked_ && !overflow_disconnected_.load(std::memory_order_acquire) &&
             !stream->destroyed &&
             stream->state == StreamState::Open && !stream->local_eof &&
             stream->remote_send_window > 0 &&
             stream->tx_queued_bytes < config_.stream_window_bytes &&
             session_tx_queued_bytes_ < config_.max_session_queued_bytes;
    }

    void StartSocketRead(const std::shared_ptr<Stream>& stream) {
      if (stream->read_in_progress || !stream->socket ||
          !stream->socket->is_open()) {
        return;
      }
      if (!CanReadFromLocal(stream)) {
        stream->read_paused = true;
        return;
      }
      stream->read_paused = false;
      stream->read_in_progress = true;

      const std::size_t stream_room =
          config_.stream_window_bytes - stream->tx_queued_bytes;
      const std::size_t session_room =
          config_.max_session_queued_bytes - session_tx_queued_bytes_;
      const std::size_t max_read = std::min<std::size_t>(
          {kMaxPayloadBytes,
           static_cast<std::size_t>(stream->remote_send_window), stream_room,
           session_room});

      auto weak_self = weak_from_this();
      std::weak_ptr<Stream> weak_stream = stream;
      stream->socket->async_read_some(
          asio::buffer(stream->read_buf.data(), max_read),
          [weak_self, weak_stream](const asio::error_code& ec,
                                   std::size_t bytes) {
            auto self = weak_self.lock();
            auto st = weak_stream.lock();
            if (!self || !st) return;
            st->read_in_progress = false;
            if (st->destroyed || self->stopping_.load(std::memory_order_acquire)) {
              return;
            }
            if (bytes > 0) {
              self->EnqueueStreamData(st, st->read_buf.data(), bytes);
              self->PumpTx();
            }
            if (ec) {
              if (ec == asio::error::eof) {
                self->HandleLocalEof(st);
              } else if (ec != asio::error::operation_aborted) {
                self->SendResetAndDestroy(st, ErrorCode::Ok, true);
              }
              return;
            }
            self->StartSocketRead(st);
          });
    }

    void EnqueueStreamData(const std::shared_ptr<Stream>& stream,
                           const char* data, std::size_t size) {
      stream->remote_send_window -= static_cast<uint32_t>(size);
      auto frame = EncodeData(stream->id, data, size);
      stream->tx_chunks.push_back(PendingTxChunk{std::move(frame), size});
      stream->tx_queued_bytes += size;
      session_tx_queued_bytes_ += size;
      if (!stream->in_rr_queue) {
        stream->in_rr_queue = true;
        rr_ready_streams_.push_back(stream->id);
      }
    }

    void HandleLocalEof(std::shared_ptr<Stream> stream) {
      if (!stream || stream->local_eof || stream->destroyed) return;
      stream->local_eof = true;
      if (stream->state != StreamState::Open || !stream->tx_chunks.empty()) {
        stream->pending_local_half_close = true;
        return;
      }
      stream->local_half_close_sent = true;
      EnqueueControlFrame(EncodeHalfClose(stream->id));
      PumpTx();
      if (!MaybeFinishHalfClosedStream(stream)) {
        StartHalfCloseTimer(stream);
      }
    }

    void PumpSocketWrite(const std::shared_ptr<Stream>& stream) {
      if (stream->destroyed || stream->rx_write_in_progress ||
          !stream->socket || !stream->socket->is_open()) {
        return;
      }
      if (stream->rx_write_queue.empty()) {
        if (stream->remote_eof) {
          ShutdownSocketSend(stream);
          if (stream->remote_closed) {
            DestroyStream(stream, stream->remote_close_reason, false, true);
            return;
          }
          MaybeFinishHalfClosedStream(stream);
        }
        return;
      }

      stream->rx_write_in_progress = true;
      const auto& front = stream->rx_write_queue.front();
      auto weak_self = weak_from_this();
      std::weak_ptr<Stream> weak_stream = stream;
      asio::async_write(
          *stream->socket, asio::buffer(front.data(), front.size()),
          [weak_self, weak_stream](const asio::error_code& ec,
                                   std::size_t written) {
            auto self = weak_self.lock();
            auto st = weak_stream.lock();
            if (!self || !st) return;
            st->rx_write_in_progress = false;
            if (st->destroyed || self->stopping_.load(std::memory_order_acquire)) {
              return;
            }
            if (ec) {
              if (ec != asio::error::operation_aborted) {
                self->SendResetAndDestroy(st, ErrorCode::Ok, true);
              }
              return;
            }
            if (!st->rx_write_queue.empty()) {
              st->rx_write_queue.pop_front();
            }
            self->AccountConsumedAndMaybeUpdateWindow(st, written);
            self->PumpSocketWrite(st);
          });
    }

    void ShutdownSocketSend(const std::shared_ptr<Stream>& stream) {
      if (stream->local_shutdown_sent || !stream->socket ||
          !stream->socket->is_open()) {
        return;
      }
      stream->local_shutdown_sent = true;
      asio::error_code ec;
      stream->socket->shutdown(Tcp::socket::shutdown_send, ec);
    }

    void AccountConsumedAndMaybeUpdateWindow(
        const std::shared_ptr<Stream>& stream, std::size_t bytes) {
      if (stream->destroyed || stream->remote_eof || bytes == 0) return;
      const uint64_t accumulated =
          static_cast<uint64_t>(stream->consumed_since_window_update) + bytes;
      const uint32_t max_return =
          config_.stream_window_bytes - stream->local_recv_window;
      const uint32_t clamped = static_cast<uint32_t>(
          std::min<uint64_t>(accumulated, max_return));
      stream->consumed_since_window_update = clamped;

      const bool low_window =
          stream->local_recv_window < (config_.stream_window_bytes / 2u);
      if (stream->consumed_since_window_update >=
              config_.window_update_threshold ||
          (low_window && stream->consumed_since_window_update > 0)) {
        const uint32_t delta = stream->consumed_since_window_update;
        stream->consumed_since_window_update = 0;
        stream->local_recv_window += delta;
        EnqueueControlFrame(EncodeWindowUpdate(stream->id, delta));
        PumpTx();
      }
    }

    bool MaybeFinishHalfClosedStream(const std::shared_ptr<Stream>& stream) {
      if (stream->destroyed) return true;
      if (stream->local_half_close_sent && stream->tx_chunks.empty() &&
          stream->remote_eof && stream->rx_write_queue.empty() &&
          !stream->rx_write_in_progress) {
        EnqueueControlFrame(EncodeClose(stream->id, ErrorCode::Ok));
        PumpTx();
        DestroyStream(stream, ErrorCode::Ok, false, true);
        return true;
      }
      return false;
    }

    void EnqueueControlFrame(std::vector<char> frame) {
      if (frame.empty() || stopping_.load(std::memory_order_acquire) ||
          overflow_disconnected_.load(std::memory_order_acquire)) {
        return;
      }
      if (control_tx_queue_.size() >= config_.max_control_queue_frames ||
          frame.size() > config_.max_control_queue_bytes ||
          control_tx_bytes_ > config_.max_control_queue_bytes - frame.size()) {
        DisconnectTunnelOnQueueOverflow();
        return;
      }
      control_tx_bytes_ += frame.size();
      control_tx_queue_.push_back(std::move(frame));
    }

    void ScheduleTxRetry() {
      if (tx_retry_scheduled_ || stopping_.load(std::memory_order_acquire)) {
        return;
      }
      tx_retry_scheduled_ = true;
      tx_retry_timer_.expires_after(
          std::chrono::milliseconds(config_.retry_interval_ms));
      auto weak_self = weak_from_this();
      tx_retry_timer_.async_wait([weak_self](const asio::error_code& ec) {
        auto self = weak_self.lock();
        if (!self) return;
        self->tx_retry_scheduled_ = false;
        if (ec || self->stopping_.load(std::memory_order_acquire)) return;
        self->tx_blocked_ = false;
        self->PumpTx();
        if (!self->tx_blocked_) {
          self->ResumePausedReaders();
        }
      });
    }

    void PumpTx() {
      if (pumping_tx_ || tx_blocked_ ||
          stopping_.load(std::memory_order_acquire) ||
          overflow_disconnected_.load(std::memory_order_acquire) ||
          !send_frame_) {
        return;
      }
      pumping_tx_ = true;
      bool drained_any_data = false;

      while (!tx_blocked_ && !stopping_.load(std::memory_order_acquire) &&
             !overflow_disconnected_.load(std::memory_order_acquire) &&
             (!control_tx_queue_.empty() || !rr_ready_streams_.empty())) {
        // 1. Always drain compact control frames first (WINDOW_UPDATE / RESET /
        //    OPEN_ACK) so flow-control credits can never starve behind bulk DATA.
        if (!control_tx_queue_.empty()) {
          const auto& frame = control_tx_queue_.front();
          const std::size_t frame_size = frame.size();
          const int rc = send_frame_(frame.data(), frame_size);
          if (rc == kSendWouldBlock) {
            tx_blocked_ = true;
            ScheduleTxRetry();
            break;
          }
          control_tx_queue_.pop_front();
          control_tx_bytes_ = control_tx_bytes_ >= frame_size
                                  ? control_tx_bytes_ - frame_size
                                  : 0;
          if (rc < 0) {
            // Fatal transport error; stop pumping further frames.
            break;
          }
          continue;
        }

        // 2. Fair 16 KiB/turn Round-Robin scheduling across active DATA streams.
        const uint32_t sid = rr_ready_streams_.front();
        rr_ready_streams_.pop_front();

        const auto it = streams_.find(sid);
        if (it == streams_.end() || it->second->destroyed) continue;
        auto stream = it->second;
        stream->in_rr_queue = false;

        if (stream->tx_chunks.empty()) continue;

        const auto& chunk = stream->tx_chunks.front();
        const int rc = send_frame_(chunk.frame.data(), chunk.frame.size());
        if (rc == kSendWouldBlock) {
          stream->in_rr_queue = true;
          rr_ready_streams_.push_front(sid);
          tx_blocked_ = true;
          ScheduleTxRetry();
          break;
        }

        const std::size_t payload_len = chunk.payload_len;
        stream->tx_chunks.pop_front();
        stream->tx_queued_bytes -= payload_len;
        session_tx_queued_bytes_ -= payload_len;
        drained_any_data = true;

        if (rc < 0) {
          DestroyStream(stream, ErrorCode::Ok, true, true);
          break;
        }

        stream->bytes_sent += payload_len;
        AccountSentBytes(stream, payload_len);

        if (!stream->tx_chunks.empty()) {
          stream->in_rr_queue = true;
          rr_ready_streams_.push_back(sid);
        } else if (stream->pending_local_half_close) {
          stream->pending_local_half_close = false;
          stream->local_half_close_sent = true;
          EnqueueControlFrame(EncodeHalfClose(stream->id));
          if (!MaybeFinishHalfClosedStream(stream)) {
            StartHalfCloseTimer(stream);
          }
        }
      }

      pumping_tx_ = false;
      if (drained_any_data) {
        ResumePausedReaders();
        PublishSnapshots(false);
      }
    }

    void MaybeResumeReader(const std::shared_ptr<Stream>& stream) {
      if (stream->destroyed || stream->state != StreamState::Open) return;
      if (stream->role == StreamRole::ClientDirect) {
        if (!stream->direct_writable_notified && CanReadFromLocal(stream)) {
          stream->direct_writable_notified = true;
          if (stream->direct_callbacks.on_writable) {
            stream->direct_callbacks.on_writable();
          }
        }
        return;
      }
      if (stream->read_paused && CanReadFromLocal(stream)) {
        StartSocketRead(stream);
      }
    }

    void ResumePausedReaders() {
      if (stopping_.load(std::memory_order_acquire)) return;
      std::vector<std::shared_ptr<Stream>> snapshot;
      snapshot.reserve(streams_.size());
      for (const auto& kv : streams_) {
        snapshot.push_back(kv.second);
      }
      for (const auto& st : snapshot) {
        if (stopping_.load(std::memory_order_acquire)) break;
        MaybeResumeReader(st);
      }
    }

    void SendResetAndDestroy(std::shared_ptr<Stream> stream,
                             ErrorCode reason, bool send_wire_reset) {
      if (!stream || stream->destroyed) return;
      if (send_wire_reset) {
        EnqueueControlFrame(EncodeReset(stream->id, reason));
        PumpTx();
      }
      DestroyStream(std::move(stream), reason, true, true);
    }

    void DestroyStream(std::shared_ptr<Stream> stream, ErrorCode reason,
                       bool was_reset, bool emit_callbacks) {
      if (!stream || stream->destroyed) return;
      stream->destroyed = true;
      stream->state = StreamState::Closing;

      if (stream->connect_timer) {
        stream->connect_timer->cancel();
        stream->connect_timer.reset();
      }
      if (stream->half_close_timer) {
        stream->half_close_timer->cancel();
        stream->half_close_timer.reset();
      }
      if (stream->resolver) {
        stream->resolver->cancel();
        stream->resolver.reset();
      }
      if (stream->socket) {
        asio::error_code ec;
        stream->socket->cancel(ec);
        stream->socket->close(ec);
        stream->socket.reset();
      }

      if (stream->tx_queued_bytes > 0) {
        session_tx_queued_bytes_ =
            session_tx_queued_bytes_ >= stream->tx_queued_bytes
                ? session_tx_queued_bytes_ - stream->tx_queued_bytes
                : 0;
        stream->tx_queued_bytes = 0;
      }
      stream->tx_chunks.clear();
      stream->rx_write_queue.clear();

      streams_.erase(stream->id);

      if (stream->role == StreamRole::ClientSocket) {
        const auto rit = rules_.find(stream->rule_id);
        if (rit != rules_.end() && rit->second->status.active_connections > 0) {
          rit->second->status.active_connections -= 1;
        }
      } else if (stream->role == StreamRole::HostSocket) {
        if (host_stats_.active_streams > 0) host_stats_.active_streams -= 1;
        if (emit_callbacks) {
          EmitAudit({was_reset ? AuditEvent::Kind::StreamReset
                               : AuditEvent::Kind::StreamClosed,
                     stream->id, stream->target_host, stream->resolved_ip,
                     stream->target_port, reason, stream->bytes_received,
                     stream->bytes_sent});
        }
      } else if (stream->role == StreamRole::ClientDirect && emit_callbacks) {
        if (stream->direct_callbacks.on_close) {
          stream->direct_callbacks.on_close(reason);
        }
      }

      ResumePausedReaders();
      PublishSnapshots();
    }

    void AccountSentBytes(const std::shared_ptr<Stream>& stream,
                          std::size_t bytes) {
      if (stream->role == StreamRole::ClientSocket) {
        const auto it = rules_.find(stream->rule_id);
        if (it != rules_.end()) it->second->status.bytes_sent += bytes;
      } else if (stream->role == StreamRole::HostSocket) {
        host_stats_.bytes_sent += bytes;
      }
    }

    void AccountReceivedBytes(const std::shared_ptr<Stream>& stream,
                              std::size_t bytes) {
      if (stream->role == StreamRole::ClientSocket) {
        const auto it = rules_.find(stream->rule_id);
        if (it != rules_.end()) it->second->status.bytes_received += bytes;
      } else if (stream->role == StreamRole::HostSocket) {
        host_stats_.bytes_received += bytes;
      }
    }

    void RecordClientRuleError(const std::string& rule_id, ErrorCode err,
                               const std::string& message) {
      const auto it = rules_.find(rule_id);
      if (it == rules_.end()) return;
      it->second->status.last_error = err;
      it->second->status.error_message = message;
      PublishSnapshots();
    }

    void SyncSnapshotsLocked() {
      rule_snapshots_.clear();
      rule_snapshots_.reserve(rules_.size());
      for (const auto& kv : rules_) {
        rule_snapshots_.push_back(kv.second->status);
      }
      host_stats_snapshot_ = host_stats_;
    }

    void PublishSnapshots(bool notify_callback = true) {
      {
        std::lock_guard<std::mutex> lock(snapshot_mutex_);
        SyncSnapshotsLocked();
      }
      if (!notify_callback) return;
      std::function<void()> cb;
      {
        std::lock_guard<std::mutex> lock(callback_mutex_);
        cb = on_status_changed_;
      }
      if (cb) cb();
    }

    void EmitAudit(const AuditEvent& event) {
      std::function<void(const AuditEvent&)> cb;
      {
        std::lock_guard<std::mutex> lock(callback_mutex_);
        cb = on_audit_;
      }
      if (cb) cb(event);
    }

    SendFrameFn send_frame_;
    EngineConfig config_;

    asio::io_context io_;
    std::optional<asio::executor_work_guard<asio::io_context::executor_type>>
        work_guard_;
    asio::steady_timer tx_retry_timer_;
    std::thread worker_;
    std::mutex lifecycle_mutex_;
    std::mutex post_mutex_;
    std::atomic<bool> running_{false};
    std::atomic<bool> stopping_{false};
    std::atomic<bool> overflow_disconnected_{false};
    bool overflow_disconnect_posted_ = false;
    std::size_t pending_rx_frames_ = 0;
    std::size_t pending_rx_bytes_ = 0;

    // I/O thread owned state:
    static constexpr std::size_t kMaxControlQueueSize = 256;
    static constexpr std::size_t kMaxTotalControlQueueFrames = 512;
    static constexpr std::size_t kMaxTotalControlQueueBytes = 2 * 1024 * 1024;
    static constexpr std::size_t kMaxPendingRxFrames = 512;
    static constexpr std::size_t kMaxPendingRxBytes = 2 * 1024 * 1024;
    uint32_t next_client_stream_id_ = 1u;
    std::map<std::string, std::unique_ptr<RuleEntry>> rules_;
    std::unordered_map<uint32_t, std::shared_ptr<Stream>> streams_;
    std::deque<std::vector<char>> control_tx_queue_;
    std::size_t control_tx_bytes_ = 0;
    std::deque<uint32_t> rr_ready_streams_;
    std::size_t session_tx_queued_bytes_ = 0;
    bool pumping_tx_ = false;
    bool tx_blocked_ = false;
    bool tx_retry_scheduled_ = false;
    double open_tokens_ = 0.0;
    Clock::time_point last_token_refill_;
    HostStats host_stats_{};

    // Thread-safe snapshots and callbacks:
    mutable std::mutex snapshot_mutex_;
    std::vector<RuleStatus> rule_snapshots_;
    HostStats host_stats_snapshot_{};
    std::mutex callback_mutex_;
    std::function<void()> on_status_changed_;
    std::function<void(const AuditEvent&)> on_audit_;
  };

  std::shared_ptr<Impl> impl_;
};

}  // namespace crossdesk::port_forward

#endif  // _PORT_FORWARD_ENGINE_H_
