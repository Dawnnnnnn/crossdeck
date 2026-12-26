/*
 * Copyright (c) 2026 CrossDeck Contributors, All Rights Reserved.
 */

#ifndef _SHELL_RUNTIME_H_
#define _SHELL_RUNTIME_H_

#include <shell_protocol.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#if defined(_WIN32)
#include "platform/windows/pty_host.h"
#define CROSSDESK_HAS_NATIVE_PTY_HOST 1
#elif defined(__APPLE__)
#include <TargetConditionals.h>
#if !TARGET_OS_IPHONE
#include "platform/macos/pty_host.h"
#define CROSSDESK_HAS_NATIVE_PTY_HOST 1
#else
#define CROSSDESK_HAS_NATIVE_PTY_HOST 0
#endif
#elif defined(__linux__) && !defined(__ANDROID__)
#include "platform/linux/pty_host.h"
#define CROSSDESK_HAS_NATIVE_PTY_HOST 1
#else
#define CROSSDESK_HAS_NATIVE_PTY_HOST 0
#endif

namespace crossdesk {

struct RemoteShellSessionSummary {
  std::string remote_id;
  uint32_t session_id = 0;
  std::string shell;
  bool is_exec = false;
  uint64_t started_at_ms = 0;
};

struct RemoteShellHostCapabilities {
  bool supported = false;
  bool allowed = false;
  std::string default_shell;
};

class ShellRuntime {
 public:
  // Matches MiniRtcSendWouldBlock (-3) from minirtc.h without requiring a
  // direct MiniRTC dependency in standalone unit tests.
  static constexpr int kSendWouldBlock = -3;

  using SendFrameFn = std::function<int(const std::string& remote_id,
                                        const char* data, std::size_t size)>;
  using AuditLogFn = std::function<void(bool warn, const std::string& message)>;
  using PromptAuthorizerFn =
      std::function<bool(const std::string& remote_id, uint32_t session_id,
                         bool is_exec)>;

  explicit ShellRuntime(SendFrameFn send_fn = {}, AuditLogFn audit_fn = {})
      : send_fn_(std::move(send_fn)), audit_fn_(std::move(audit_fn)) {}

  ~ShellRuntime() { Shutdown(); }

  ShellRuntime(const ShellRuntime&) = delete;
  ShellRuntime& operator=(const ShellRuntime&) = delete;

  void SetSendCallback(SendFrameFn send_fn) {
    std::lock_guard lock(mutex_);
    send_fn_ = std::move(send_fn);
  }

  void SetAuditCallback(AuditLogFn audit_fn) {
    std::lock_guard lock(mutex_);
    audit_fn_ = std::move(audit_fn);
  }

  void SetPromptAuthorizer(PromptAuthorizerFn authorizer) {
    std::lock_guard lock(mutex_);
    prompt_authorizer_ = std::move(authorizer);
  }

  void SetMaxSessionsPerPeer(std::size_t limit) {
    std::lock_guard lock(mutex_);
    max_sessions_per_peer_ =
        limit == 0 ? 1 : (std::min)(limit, shell_protocol::kMaxSessionsPerPeer * 4);
  }

  void SetIdleTimeoutSeconds(uint32_t seconds) {
    std::lock_guard lock(mutex_);
    idle_timeout_sec_ = seconds;
  }

  // Test hook to verify LocalSystem denial deterministically on any OS.
  void SetForceLocalSystemForTest(bool force) {
    force_local_system_.store(force, std::memory_order_release);
  }

  bool IsLocalSystemBlocked() const noexcept {
    if (force_local_system_.load(std::memory_order_acquire)) return true;
#if CROSSDESK_HAS_NATIVE_PTY_HOST
    return pty_host::IsRunningAsLocalSystem();
#else
    return false;
#endif
  }

  static shell_protocol::RemoteShellMode ModeFromInt(int raw) noexcept {
    if (raw == static_cast<int>(shell_protocol::RemoteShellMode::Prompt)) {
      return shell_protocol::RemoteShellMode::Prompt;
    }
    if (raw == static_cast<int>(shell_protocol::RemoteShellMode::Enabled)) {
      return shell_protocol::RemoteShellMode::Enabled;
    }
    return shell_protocol::RemoteShellMode::Disabled;
  }

  static std::string SanitizeLogField(std::string_view value,
                                      std::size_t max_len = 128) {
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

  RemoteShellHostCapabilities QueryHostCapabilities() const {
    RemoteShellHostCapabilities caps{};
#if CROSSDESK_HAS_NATIVE_PTY_HOST
    caps.supported = true;
    const auto mode = HostMode();
    caps.allowed = !IsLocalSystemBlocked() &&
                   mode != shell_protocol::RemoteShellMode::Disabled;
    caps.default_shell = pty_host::DetectDefaultShell().name;
#else
    caps.supported = false;
    caps.allowed = false;
#endif
    return caps;
  }

  shell_protocol::RemoteShellMode HostMode() const {
    std::lock_guard lock(mutex_);
    return host_mode_;
  }

  void SetHostPolicy(shell_protocol::RemoteShellMode mode,
                     bool close_active_when_disabled = true) {
    bool should_close = false;
    {
      std::lock_guard lock(mutex_);
      if (host_mode_ == mode) return;
      host_mode_ = mode;
      if (mode == shell_protocol::RemoteShellMode::Disabled) {
        approved_peers_.clear();
        pending_prompt_peers_.clear();
        should_close = close_active_when_disabled;
      }
    }
    BumpRevision();
    if (should_close) {
      DisconnectAll("policy_disabled");
    }
  }

  void ApprovePeer(const std::string& remote_id) {
    if (remote_id.empty()) return;
    std::lock_guard lock(mutex_);
    approved_peers_.insert(remote_id);
    pending_prompt_peers_.erase(remote_id);
    BumpRevision();
  }

  void DenyPeer(const std::string& remote_id) {
    if (remote_id.empty()) return;
    {
      std::lock_guard lock(mutex_);
      approved_peers_.erase(remote_id);
      pending_prompt_peers_.erase(remote_id);
    }
    RemovePeer(remote_id, "denied");
  }

  std::size_t ActiveSessionCount() const {
    std::lock_guard lock(mutex_);
    std::size_t total = 0;
    for (const auto& [_, peer_sessions] : sessions_) {
      for (const auto& [__, entry] : peer_sessions) {
        if (entry && !entry->closed.load(std::memory_order_acquire)) {
          ++total;
        }
      }
    }
    return total;
  }

  std::vector<RemoteShellSessionSummary> GetActiveSessions() const {
    std::vector<RemoteShellSessionSummary> out;
    std::lock_guard lock(mutex_);
    for (const auto& [remote_id, peer_sessions] : sessions_) {
      for (const auto& [session_id, entry] : peer_sessions) {
        if (!entry || entry->closed.load(std::memory_order_acquire)) continue;
        RemoteShellSessionSummary summary{};
        summary.remote_id = remote_id;
        summary.session_id = session_id;
        summary.shell = entry->shell_name;
        summary.is_exec = entry->is_exec;
        summary.started_at_ms = entry->started_at_ms;
        out.push_back(std::move(summary));
      }
    }
    return out;
  }

  uint64_t StatusRevision() const noexcept {
    return status_revision_.load(std::memory_order_acquire);
  }

  void OnHostFrame(const std::string& remote_id, const char* data,
                   std::size_t size) {
    if (remote_id.empty() || !data || size < shell_protocol::kFrameHeaderSize) {
      return;
    }
    ReapRetiredSessions();

    shell_protocol::FrameView frame{};
    if (!shell_protocol::DecodeFrame(data, size, &frame)) {
      Audit(true, "RemoteShell audit: event=invalid_frame remote=" +
                      SanitizeLogField(remote_id) +
                      " bytes=" + std::to_string(size));
      SendRawFrame(remote_id,
                   shell_protocol::EncodeError(
                       0, shell_protocol::kErrorInvalidRequest,
                       "Malformed shell protocol frame"));
      return;
    }

    switch (frame.header.type) {
      case shell_protocol::FrameType::Open:
        HandleOpen(remote_id, frame);
        break;
      case shell_protocol::FrameType::Exec:
        HandleExec(remote_id, frame);
        break;
      case shell_protocol::FrameType::Stdin:
        HandleStdin(remote_id, frame);
        break;
      case shell_protocol::FrameType::Resize:
        HandleResize(remote_id, frame);
        break;
      case shell_protocol::FrameType::Signal:
        HandleSignal(remote_id, frame);
        break;
      case shell_protocol::FrameType::Close:
        HandleClose(remote_id, frame);
        break;
      case shell_protocol::FrameType::WindowUpdate:
        HandleWindowUpdate(remote_id, frame);
        break;
      default:
        // Host ignores client-bound frame types (Opened/Stdout/Stderr/Exit/Error).
        break;
    }
  }

  void Tick() {
    ReapRetiredSessions();

    const uint64_t now_ms = SteadyNowMs();
    std::vector<std::shared_ptr<SessionEntry>> expired;
    {
      std::lock_guard lock(mutex_);
      if (idle_timeout_sec_ == 0) return;
      const uint64_t timeout_ms =
          static_cast<uint64_t>(idle_timeout_sec_) * 1000ULL;
      for (auto peer_it = sessions_.begin(); peer_it != sessions_.end();) {
        auto& peer_map = peer_it->second;
        for (auto it = peer_map.begin(); it != peer_map.end();) {
          auto& entry = it->second;
          if (!entry || entry->closed.load(std::memory_order_acquire)) {
            if (entry) retired_.push_back(entry);
            it = peer_map.erase(it);
            continue;
          }
          const uint64_t last_ms =
              entry->last_activity_ms.load(std::memory_order_acquire);
          if (now_ms >= last_ms && (now_ms - last_ms) >= timeout_ms) {
            entry->closed.store(true, std::memory_order_release);
            expired.push_back(entry);
            it = peer_map.erase(it);
          } else {
            ++it;
          }
        }
        if (peer_map.empty()) {
          peer_it = sessions_.erase(peer_it);
        } else {
          ++peer_it;
        }
      }
    }

    if (!expired.empty()) {
      for (auto& entry : expired) {
        Audit(true, "RemoteShell audit: event=idle_timeout remote=" +
                        SanitizeLogField(entry->remote_id) +
                        " session=" + std::to_string(entry->session_id));
        SendRawFrame(entry->remote_id,
                     shell_protocol::EncodeError(
                         entry->session_id, shell_protocol::kErrorIdleTimeout,
                         "Remote shell session closed due to inactivity"));
        SendRawFrame(entry->remote_id,
                     shell_protocol::EncodeClose(entry->session_id,
                                                 shell_protocol::kErrorIdleTimeout));
        TerminateSessionEntry(entry, shell_protocol::kErrorIdleTimeout);
      }
      BumpRevision();
    }
  }

  void RemovePeer(const std::string& remote_id,
                  std::string_view reason = "peer_disconnected") {
    if (auto cleanup = DetachPeerForCleanup(remote_id, reason)) {
      cleanup();
    }
    ReapRetiredSessions();
  }

  // Detaches all sessions for |remote_id| immediately (non-blocking) and
  // returns a cleanup closure that finishes process-group teardown off-thread.
  std::function<void()> DetachPeerForCleanup(
      const std::string& remote_id,
      std::string_view reason = "peer_disconnected") {
    if (remote_id.empty()) return {};
    std::vector<std::shared_ptr<SessionEntry>> to_stop;
    {
      std::lock_guard lock(mutex_);
      approved_peers_.erase(remote_id);
      pending_prompt_peers_.erase(remote_id);
      if (const auto it = sessions_.find(remote_id); it != sessions_.end()) {
        for (auto& [_, entry] : it->second) {
          if (entry) {
            entry->closed.store(true, std::memory_order_release);
            entry->detached.store(true, std::memory_order_release);
            to_stop.push_back(std::move(entry));
          }
        }
        sessions_.erase(it);
      }
    }
    if (to_stop.empty()) return {};
    BumpRevision();
    const std::string reason_str(reason);
    for (auto& entry : to_stop) {
      if (reason_str != "peer_disconnected") {
        SendRawFrame(entry->remote_id,
                     shell_protocol::EncodeClose(entry->session_id, reason_str));
      }
      Audit(false, "RemoteShell audit: event=closed remote=" +
                       SanitizeLogField(entry->remote_id) + " session=" +
                       std::to_string(entry->session_id) + " reason=" +
                       SanitizeLogField(reason_str));
    }
    auto entries =
        std::make_shared<std::vector<std::shared_ptr<SessionEntry>>>(
            std::move(to_stop));
    return [entries = std::move(entries), reason_str]() {
      for (auto& entry : *entries) {
        TerminateSessionEntryStatic(entry, reason_str);
      }
    };
  }

  void DisconnectAll(std::string_view reason = "host_disconnected") {
    std::vector<std::shared_ptr<SessionEntry>> to_stop;
    {
      std::lock_guard lock(mutex_);
      approved_peers_.clear();
      pending_prompt_peers_.clear();
      for (auto& [_, peer_map] : sessions_) {
        for (auto& [__, entry] : peer_map) {
          if (entry) {
            entry->closed.store(true, std::memory_order_release);
            to_stop.push_back(std::move(entry));
          }
        }
      }
      sessions_.clear();
    }
    for (auto& entry : to_stop) {
      SendRawFrame(entry->remote_id,
                   shell_protocol::EncodeClose(entry->session_id, reason));
      TerminateSessionEntry(entry, reason);
    }
    if (!to_stop.empty()) {
      BumpRevision();
    }
    ReapRetiredSessions();
  }

  void Shutdown() {
    alive_->store(false, std::memory_order_release);
    {
      std::lock_guard lock(mutex_);
      shutting_down_ = true;
    }
    DisconnectAll("host_shutdown");
    ReapRetiredSessions();
    {
      std::lock_guard lock(mutex_);
      send_fn_ = {};
      audit_fn_ = {};
      prompt_authorizer_ = {};
    }
  }

 private:
  struct SessionEntry {
    std::string remote_id;
    uint32_t session_id = 0;
    std::string shell_name;
    bool is_exec = false;
    uint64_t started_at_ms = 0;
    std::atomic<uint64_t> last_activity_ms{0};
    std::atomic<uint64_t> bytes_in{0};
    std::atomic<uint64_t> bytes_out{0};
    std::atomic<bool> closed{false};
    std::atomic<bool> detached{false};
    std::atomic<bool> exited{false};
    std::mutex opened_mutex;
    std::condition_variable opened_cv;
    bool opened_ready = false;
#if CROSSDESK_HAS_NATIVE_PTY_HOST
    mutable std::mutex process_mutex;
    std::shared_ptr<pty_host::NativeShellProcess> process;
#endif
  };

#if CROSSDESK_HAS_NATIVE_PTY_HOST
  static std::shared_ptr<pty_host::NativeShellProcess> GetEntryProcess(
      const std::shared_ptr<SessionEntry>& entry) {
    if (!entry) return nullptr;
    std::lock_guard lock(entry->process_mutex);
    return entry->process;
  }
#endif

  static void MarkOpenedReady(const std::shared_ptr<SessionEntry>& entry) {
    if (!entry) return;
    {
      std::lock_guard lock(entry->opened_mutex);
      entry->opened_ready = true;
    }
    entry->opened_cv.notify_all();
  }

  static void WaitOpenedReady(const std::shared_ptr<SessionEntry>& entry) {
    if (!entry) return;
    std::unique_lock lock(entry->opened_mutex);
    entry->opened_cv.wait(lock, [&]() {
      return entry->opened_ready ||
             entry->closed.load(std::memory_order_acquire);
    });
  }

  static uint64_t SteadyNowMs() noexcept {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
  }

  static uint64_t WallNowMs() noexcept {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch())
            .count());
  }

  void BumpRevision() noexcept {
    status_revision_.fetch_add(1, std::memory_order_release);
  }

  void Audit(bool warn, const std::string& msg) const {
    AuditLogFn fn;
    {
      std::lock_guard lock(mutex_);
      fn = audit_fn_;
    }
    if (fn) {
      fn(warn, msg);
    }
  }

  bool SendRawFrame(const std::string& remote_id,
                    const std::vector<char>& frame,
                    const std::shared_ptr<SessionEntry>& session = nullptr) const {
    if (frame.empty()) return false;
    SendFrameFn fn;
    {
      std::lock_guard lock(mutex_);
      fn = send_fn_;
    }
    if (!fn) return false;

    // Handle MiniRtcSendWouldBlock (-3) with bounded backoff so output never
    // drops bytes and OS PTY/pipe buffers naturally throttle fast producers.
    constexpr int kMaxBackpressureMs = 15000;
    int waited_ms = 0;
    int sleep_ms = 2;
    while (true) {
      if (session && session->closed.load(std::memory_order_acquire)) {
        return false;
      }
      const int rc = fn(remote_id, frame.data(), frame.size());
      if (rc == 0) return true;
      if (rc != kSendWouldBlock) return false;
      if (waited_ms >= kMaxBackpressureMs) {
        return false;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(sleep_ms));
      waited_ms += sleep_ms;
      sleep_ms = (std::min)(sleep_ms * 2, 20);
    }
  }

  bool CheckPolicyAndQuota(const std::string& remote_id, uint32_t session_id,
                           bool is_exec, std::string* err_code,
                           std::string* err_msg) {
#if !CROSSDESK_HAS_NATIVE_PTY_HOST
    (void)remote_id;
    (void)session_id;
    (void)is_exec;
    *err_code = shell_protocol::kErrorUnsupportedPlatform;
    *err_msg = "Remote shell is unsupported on this host platform";
    return false;
#else
    if (IsLocalSystemBlocked()) {
      *err_code = shell_protocol::kErrorLocalSystemForbidden;
      *err_msg = "Remote shell is forbidden in Windows LocalSystem context";
      return false;
    }

    shell_protocol::RemoteShellMode mode =
        shell_protocol::RemoteShellMode::Disabled;
    PromptAuthorizerFn prompt_fn;
    bool peer_approved = false;
    {
      std::lock_guard lock(mutex_);
      if (shutting_down_) {
        *err_code = shell_protocol::kErrorDisabled;
        *err_msg = "Host runtime is shutting down";
        return false;
      }
      mode = host_mode_;
      if (mode == shell_protocol::RemoteShellMode::Disabled) {
        *err_code = shell_protocol::kErrorDisabled;
        *err_msg = "Remote shell is disabled on this host";
        return false;
      }
      if (const auto peer_it = sessions_.find(remote_id);
          peer_it != sessions_.end()) {
        if (peer_it->second.count(session_id) > 0) {
          *err_code = shell_protocol::kErrorInvalidRequest;
          *err_msg = "Session ID already exists";
          return false;
        }
        if (peer_it->second.size() >= max_sessions_per_peer_) {
          *err_code = shell_protocol::kErrorLimitExceeded;
          *err_msg = "Maximum concurrent remote shell sessions reached";
          return false;
        }
      }
      peer_approved = approved_peers_.count(remote_id) > 0;
      prompt_fn = prompt_authorizer_;
    }

    if (mode == shell_protocol::RemoteShellMode::Prompt && !peer_approved) {
      bool granted = false;
      if (prompt_fn) {
        granted = prompt_fn(remote_id, session_id, is_exec);
      }
      if (granted) {
        std::lock_guard lock(mutex_);
        approved_peers_.insert(remote_id);
        pending_prompt_peers_.erase(remote_id);
      } else {
        {
          std::lock_guard lock(mutex_);
          pending_prompt_peers_.insert(remote_id);
        }
        BumpRevision();
        *err_code = shell_protocol::kErrorPromptRequired;
        *err_msg = "Remote shell requires host confirmation";
        return false;
      }
    }
    return true;
#endif
  }

  void HandleOpen(const std::string& remote_id,
                  const shell_protocol::FrameView& frame) {
    shell_protocol::OpenRequest req{};
    if (!shell_protocol::DecodeOpen(frame, &req)) {
      Audit(true, "RemoteShell audit: event=rejected remote=" +
                      SanitizeLogField(remote_id) + " session=" +
                      std::to_string(frame.header.session_id) +
                      " reason=invalid_request");
      SendRawFrame(remote_id,
                   shell_protocol::EncodeError(
                       frame.header.session_id,
                       shell_protocol::kErrorInvalidRequest,
                       "Invalid shell open request"));
      return;
    }

    std::string err_code;
    std::string err_msg;
    if (!CheckPolicyAndQuota(remote_id, frame.header.session_id,
                             /*is_exec=*/false, &err_code, &err_msg)) {
      Audit(true, "RemoteShell audit: event=rejected remote=" +
                      SanitizeLogField(remote_id) + " session=" +
                      std::to_string(frame.header.session_id) +
                      " reason=" + err_code);
      SendRawFrame(remote_id,
                   shell_protocol::EncodeError(frame.header.session_id,
                                               err_code, err_msg));
      return;
    }

#if CROSSDESK_HAS_NATIVE_PTY_HOST
    auto entry = std::make_shared<SessionEntry>();
    entry->remote_id = remote_id;
    entry->session_id = frame.header.session_id;
    entry->is_exec = false;
    entry->started_at_ms = WallNowMs();
    entry->last_activity_ms.store(SteadyNowMs(), std::memory_order_release);

    pty_host::PtyOpenOptions opts{};
    opts.shell = req.shell;
    opts.cwd = req.cwd;
    opts.term = req.term;
    opts.cols = req.cols;
    opts.rows = req.rows;
    opts.login = req.login;

    // Reserve session slot (with process == nullptr) before spawning so
    // concurrent teardown cannot race with StartPty() or self-deadlock on mutex_.
    bool slot_failed = false;
    {
      std::lock_guard lock(mutex_);
      if (shutting_down_ ||
          host_mode_ == shell_protocol::RemoteShellMode::Disabled ||
          sessions_[remote_id].size() >= max_sessions_per_peer_ ||
          sessions_[remote_id].count(entry->session_id) > 0) {
        slot_failed = true;
      } else {
        sessions_[remote_id][entry->session_id] = entry;
      }
    }
    if (slot_failed) {
      SendRawFrame(remote_id,
                   shell_protocol::EncodeError(
                       entry->session_id,
                       shell_protocol::kErrorLimitExceeded,
                       "Unable to allocate shell session slot"));
      return;
    }

    auto proc = std::make_shared<pty_host::NativeShellProcess>();
    pty_host::Callbacks cbs = BuildCallbacks(entry);
    pty_host::ResolvedShell resolved{};
    uint32_t pid = 0;
    if (!proc->StartPty(opts, std::move(cbs), &resolved, &pid, &err_code,
                        &err_msg)) {
      entry->closed.store(true, std::memory_order_release);
      RemoveEntryLocked(remote_id, entry->session_id, entry);
      MarkOpenedReady(entry);
      Audit(true, "RemoteShell audit: event=spawn_failed remote=" +
                      SanitizeLogField(remote_id) + " session=" +
                      std::to_string(entry->session_id) +
                      " reason=" + err_code);
      SendRawFrame(remote_id,
                   shell_protocol::EncodeError(entry->session_id, err_code,
                                               err_msg));
      return;
    }

    bool cancelled_during_open = false;
    {
      std::lock_guard lock(mutex_);
      bool still_registered = false;
      if (const auto pit = sessions_.find(remote_id); pit != sessions_.end()) {
        const auto sit = pit->second.find(entry->session_id);
        still_registered = (sit != pit->second.end() && sit->second == entry);
      }
      if (!still_registered || shutting_down_ ||
          host_mode_ == shell_protocol::RemoteShellMode::Disabled ||
          entry->closed.load(std::memory_order_acquire) ||
          entry->detached.load(std::memory_order_acquire)) {
        entry->closed.store(true, std::memory_order_release);
        entry->detached.store(true, std::memory_order_release);
        if (still_registered) {
          sessions_[remote_id].erase(entry->session_id);
          if (sessions_[remote_id].empty()) sessions_.erase(remote_id);
        }
        cancelled_during_open = true;
      } else {
        entry->shell_name = resolved.name;
        std::lock_guard proc_lock(entry->process_mutex);
        entry->process = std::move(proc);
      }
    }
    if (cancelled_during_open) {
      MarkOpenedReady(entry);
      proc->Terminate("cancelled_during_open");
      return;
    }
    BumpRevision();
    Audit(false, "RemoteShell audit: event=opened remote=" +
                     SanitizeLogField(remote_id) + " session=" +
                     std::to_string(entry->session_id) + " mode=pty shell=" +
                     SanitizeLogField(resolved.name) +
                     " pid=" + std::to_string(pid) + " size=" +
                     std::to_string(req.cols) + "x" +
                     std::to_string(req.rows));

    shell_protocol::OpenedResponse opened{};
    opened.shell = resolved.name;
    opened.shell_path = resolved.path;
    opened.pid = pid;
    opened.platform = pty_host::HostPlatformName();
    opened.pty = true;
    opened.cols = req.cols;
    opened.rows = req.rows;
    SendRawFrame(remote_id,
                 shell_protocol::EncodeOpened(entry->session_id, opened),
                 entry);
    MarkOpenedReady(entry);
#endif
  }

  void HandleExec(const std::string& remote_id,
                  const shell_protocol::FrameView& frame) {
    shell_protocol::ExecRequest req{};
    if (!shell_protocol::DecodeExec(frame, &req)) {
      Audit(true, "RemoteShell audit: event=rejected remote=" +
                      SanitizeLogField(remote_id) + " session=" +
                      std::to_string(frame.header.session_id) +
                      " reason=invalid_request");
      SendRawFrame(remote_id,
                   shell_protocol::EncodeError(
                       frame.header.session_id,
                       shell_protocol::kErrorInvalidRequest,
                       "Invalid shell exec request"));
      return;
    }

    std::string err_code;
    std::string err_msg;
    if (!CheckPolicyAndQuota(remote_id, frame.header.session_id,
                             /*is_exec=*/true, &err_code, &err_msg)) {
      Audit(true, "RemoteShell audit: event=rejected remote=" +
                      SanitizeLogField(remote_id) + " session=" +
                      std::to_string(frame.header.session_id) +
                      " reason=" + err_code);
      SendRawFrame(remote_id,
                   shell_protocol::EncodeError(frame.header.session_id,
                                               err_code, err_msg));
      return;
    }

#if CROSSDESK_HAS_NATIVE_PTY_HOST
    auto entry = std::make_shared<SessionEntry>();
    entry->remote_id = remote_id;
    entry->session_id = frame.header.session_id;
    entry->is_exec = true;
    entry->started_at_ms = WallNowMs();
    entry->last_activity_ms.store(SteadyNowMs(), std::memory_order_release);

    pty_host::ExecOptions opts{};
    opts.command = req.command;
    opts.args = req.args;
    opts.shell = req.shell;
    opts.cwd = req.cwd;
    opts.timeout_sec = req.timeout_sec;

    bool slot_failed = false;
    {
      std::lock_guard lock(mutex_);
      if (shutting_down_ ||
          host_mode_ == shell_protocol::RemoteShellMode::Disabled ||
          sessions_[remote_id].size() >= max_sessions_per_peer_ ||
          sessions_[remote_id].count(entry->session_id) > 0) {
        slot_failed = true;
      } else {
        sessions_[remote_id][entry->session_id] = entry;
      }
    }
    if (slot_failed) {
      SendRawFrame(remote_id,
                   shell_protocol::EncodeError(
                       entry->session_id,
                       shell_protocol::kErrorLimitExceeded,
                       "Unable to allocate shell exec slot"));
      return;
    }

    auto proc = std::make_shared<pty_host::NativeShellProcess>();
    pty_host::Callbacks cbs = BuildCallbacks(entry);
    pty_host::ResolvedShell resolved{};
    uint32_t pid = 0;
    if (!proc->StartExec(opts, std::move(cbs), &resolved, &pid, &err_code,
                         &err_msg)) {
      entry->closed.store(true, std::memory_order_release);
      RemoveEntryLocked(remote_id, entry->session_id, entry);
      MarkOpenedReady(entry);
      Audit(true, "RemoteShell audit: event=spawn_failed remote=" +
                      SanitizeLogField(remote_id) + " session=" +
                      std::to_string(entry->session_id) +
                      " reason=" + err_code);
      SendRawFrame(remote_id,
                   shell_protocol::EncodeError(entry->session_id, err_code,
                                               err_msg));
      return;
    }

    bool cancelled_during_open = false;
    {
      std::lock_guard lock(mutex_);
      bool still_registered = false;
      if (const auto pit = sessions_.find(remote_id); pit != sessions_.end()) {
        const auto sit = pit->second.find(entry->session_id);
        still_registered = (sit != pit->second.end() && sit->second == entry);
      }
      if (!still_registered || shutting_down_ ||
          host_mode_ == shell_protocol::RemoteShellMode::Disabled ||
          entry->closed.load(std::memory_order_acquire) ||
          entry->detached.load(std::memory_order_acquire)) {
        entry->closed.store(true, std::memory_order_release);
        entry->detached.store(true, std::memory_order_release);
        if (still_registered) {
          sessions_[remote_id].erase(entry->session_id);
          if (sessions_[remote_id].empty()) sessions_.erase(remote_id);
        }
        cancelled_during_open = true;
      } else {
        entry->shell_name = resolved.name;
        std::lock_guard proc_lock(entry->process_mutex);
        entry->process = std::move(proc);
      }
    }
    if (cancelled_during_open) {
      MarkOpenedReady(entry);
      proc->Terminate("cancelled_during_open");
      return;
    }
    BumpRevision();
    // Never log command arguments or stdin plaintext to avoid secret leakage.
    Audit(false, "RemoteShell audit: event=exec remote=" +
                     SanitizeLogField(remote_id) + " session=" +
                     std::to_string(entry->session_id) + " shell=" +
                     SanitizeLogField(resolved.name) +
                     " pid=" + std::to_string(pid) + " cmd_bytes=" +
                     std::to_string(req.command.size()) + " timeout_sec=" +
                     std::to_string(req.timeout_sec));

    shell_protocol::OpenedResponse opened{};
    opened.shell = resolved.name;
    opened.shell_path = resolved.path;
    opened.pid = pid;
    opened.platform = pty_host::HostPlatformName();
    opened.pty = false;
    opened.cols = 0;
    opened.rows = 0;
    SendRawFrame(remote_id,
                 shell_protocol::EncodeOpened(entry->session_id, opened),
                 entry);
    MarkOpenedReady(entry);
#endif
  }

  void HandleStdin(const std::string& remote_id,
                   const shell_protocol::FrameView& frame) {
    auto entry = FindSession(remote_id, frame.header.session_id);
    if (!entry) return;
    entry->last_activity_ms.store(SteadyNowMs(), std::memory_order_release);
    entry->bytes_in.fetch_add(frame.payload_size, std::memory_order_relaxed);
#if CROSSDESK_HAS_NATIVE_PTY_HOST
    if (auto proc = GetEntryProcess(entry)) {
      const bool eof = (frame.header.flags & shell_protocol::kFlagEof) != 0;
      (void)proc->WriteStdin(frame.payload, frame.payload_size, eof);
    }
#endif
  }

  void HandleResize(const std::string& remote_id,
                    const shell_protocol::FrameView& frame) {
    shell_protocol::ResizeRequest req{};
    if (!shell_protocol::DecodeResize(frame, &req)) return;
    auto entry = FindSession(remote_id, frame.header.session_id);
    if (!entry) return;
    entry->last_activity_ms.store(SteadyNowMs(), std::memory_order_release);
#if CROSSDESK_HAS_NATIVE_PTY_HOST
    if (auto proc = GetEntryProcess(entry)) {
      (void)proc->Resize(req.cols, req.rows);
    }
#endif
  }

  void HandleSignal(const std::string& remote_id,
                    const shell_protocol::FrameView& frame) {
    shell_protocol::SignalRequest req{};
    if (!shell_protocol::DecodeSignal(frame, &req)) return;
    auto entry = FindSession(remote_id, frame.header.session_id);
    if (!entry) return;
    entry->last_activity_ms.store(SteadyNowMs(), std::memory_order_release);
    Audit(false, "RemoteShell audit: event=signal remote=" +
                     SanitizeLogField(remote_id) + " session=" +
                     std::to_string(entry->session_id) + " signal=" +
                     req.signal);
#if CROSSDESK_HAS_NATIVE_PTY_HOST
    if (auto proc = GetEntryProcess(entry)) {
      (void)proc->SendSignal(req.signal);
    }
#endif
  }

  void HandleClose(const std::string& remote_id,
                   const shell_protocol::FrameView& frame) {
    shell_protocol::CloseRequest req{};
    (void)shell_protocol::DecodeClose(frame, &req);
    if (frame.header.session_id == 0) {
      RemovePeer(remote_id,
                 req.reason.empty() ? std::string_view("client_closed")
                                    : std::string_view(req.reason));
      return;
    }
    std::shared_ptr<SessionEntry> entry;
    {
      std::lock_guard lock(mutex_);
      if (const auto pit = sessions_.find(remote_id); pit != sessions_.end()) {
        if (const auto sit = pit->second.find(frame.header.session_id);
            sit != pit->second.end()) {
          entry = std::move(sit->second);
          if (entry) {
            entry->closed.store(true, std::memory_order_release);
          }
          pit->second.erase(sit);
          if (pit->second.empty()) sessions_.erase(pit);
        }
      }
    }
    if (entry) {
      Audit(false, "RemoteShell audit: event=closed remote=" +
                       SanitizeLogField(remote_id) + " session=" +
                       std::to_string(entry->session_id) + " reason=" +
                       SanitizeLogField(req.reason.empty() ? "client_closed"
                                                           : req.reason));
      TerminateSessionEntry(entry, req.reason);
      BumpRevision();
    }
  }

  void HandleWindowUpdate(const std::string& remote_id,
                          const shell_protocol::FrameView& frame) {
    shell_protocol::WindowUpdateEvent evt{};
    if (!shell_protocol::DecodeWindowUpdate(frame, &evt)) return;
    if (auto entry = FindSession(remote_id, frame.header.session_id)) {
      entry->last_activity_ms.store(SteadyNowMs(), std::memory_order_release);
    }
  }

#if CROSSDESK_HAS_NATIVE_PTY_HOST
  pty_host::Callbacks BuildCallbacks(
      const std::shared_ptr<SessionEntry>& entry) {
    pty_host::Callbacks cbs{};
    auto alive = alive_;
    auto send_chunks = [this, alive, entry](bool is_err, const char* data,
                                            std::size_t size, bool eof) {
      if (!alive->load(std::memory_order_acquire) ||
          entry->detached.load(std::memory_order_acquire) ||
          entry->closed.load(std::memory_order_acquire)) {
        return;
      }
      WaitOpenedReady(entry);
      if (!alive->load(std::memory_order_acquire) ||
          entry->detached.load(std::memory_order_acquire) ||
          entry->closed.load(std::memory_order_acquire)) {
        return;
      }
      entry->last_activity_ms.store(SteadyNowMs(), std::memory_order_release);
      if (size == 0) {
        if (eof) {
          auto frame = is_err
                           ? shell_protocol::EncodeStderr(entry->session_id,
                                                          nullptr, 0, true)
                           : shell_protocol::EncodeStdout(entry->session_id,
                                                          nullptr, 0, true);
          (void)SendRawFrame(entry->remote_id, frame, entry);
        }
        return;
      }
      std::size_t offset = 0;
      while (offset < size && alive->load(std::memory_order_acquire) &&
             !entry->detached.load(std::memory_order_acquire) &&
             !entry->closed.load(std::memory_order_acquire)) {
        const std::size_t chunk = (std::min)(
            size - offset, shell_protocol::kMaxPayloadBytes);
        const bool chunk_eof = eof && (offset + chunk == size);
        auto frame =
            is_err ? shell_protocol::EncodeStderr(
                         entry->session_id, data + offset, chunk, chunk_eof)
                   : shell_protocol::EncodeStdout(
                         entry->session_id, data + offset, chunk, chunk_eof);
        if (!SendRawFrame(entry->remote_id, frame, entry)) {
          break;
        }
        entry->bytes_out.fetch_add(chunk, std::memory_order_relaxed);
        offset += chunk;
      }
    };

    cbs.on_stdout = [send_chunks](const char* data, std::size_t size,
                                  bool eof) {
      send_chunks(false, data, size, eof);
    };
    cbs.on_stderr = [send_chunks](const char* data, std::size_t size,
                                  bool eof) {
      send_chunks(true, data, size, eof);
    };
    cbs.on_exit = [this, alive, entry](const pty_host::ExitResult& res) {
      WaitOpenedReady(entry);
      entry->exited.store(true, std::memory_order_release);
      if (!alive->load(std::memory_order_acquire) ||
          entry->detached.load(std::memory_order_acquire)) {
        return;
      }
      if (!entry->closed.exchange(true, std::memory_order_acq_rel)) {
        shell_protocol::ExitEvent evt{};
        evt.exit_code = res.exit_code;
        evt.signal = res.signal;
        evt.timed_out = res.timed_out;
        (void)SendRawFrame(entry->remote_id,
                           shell_protocol::EncodeExit(entry->session_id, evt));
        Audit(false, "RemoteShell audit: event=exit remote=" +
                         SanitizeLogField(entry->remote_id) + " session=" +
                         std::to_string(entry->session_id) + " exit_code=" +
                         std::to_string(res.exit_code) + " timed_out=" +
                         (res.timed_out ? "true" : "false") + " bytes_in=" +
                         std::to_string(entry->bytes_in.load()) +
                         " bytes_out=" +
                         std::to_string(entry->bytes_out.load()));
      }
      if (!alive->load(std::memory_order_acquire) ||
          entry->detached.load(std::memory_order_acquire)) {
        return;
      }
      {
        std::lock_guard lock(mutex_);
        if (const auto pit = sessions_.find(entry->remote_id);
            pit != sessions_.end()) {
          if (const auto sit = pit->second.find(entry->session_id);
              sit != pit->second.end() && sit->second == entry) {
            pit->second.erase(sit);
            if (pit->second.empty()) sessions_.erase(pit);
          }
        }
        // Keep entry alive until reaped from another thread so NativeShellProcess
        // joins cleanly instead of detaching on its own worker thread.
        retired_.push_back(entry);
      }
      BumpRevision();
    };
    return cbs;
  }
#endif

  std::shared_ptr<SessionEntry> FindSession(const std::string& remote_id,
                                            uint32_t session_id) const {
    std::lock_guard lock(mutex_);
    const auto pit = sessions_.find(remote_id);
    if (pit == sessions_.end()) return nullptr;
    const auto sit = pit->second.find(session_id);
    if (sit == pit->second.end()) return nullptr;
    if (!sit->second || sit->second->closed.load(std::memory_order_acquire)) {
      return nullptr;
    }
    return sit->second;
  }

  void RemoveEntryLocked(const std::string& remote_id, uint32_t session_id,
                         const std::shared_ptr<SessionEntry>& entry) {
    std::lock_guard lock(mutex_);
    if (const auto pit = sessions_.find(remote_id); pit != sessions_.end()) {
      if (const auto sit = pit->second.find(session_id);
          sit != pit->second.end() && sit->second == entry) {
        pit->second.erase(sit);
        if (pit->second.empty()) sessions_.erase(pit);
      }
    }
  }

  static void TerminateSessionEntryStatic(
      const std::shared_ptr<SessionEntry>& entry, std::string_view reason) {
    if (!entry) return;
    MarkOpenedReady(entry);
#if CROSSDESK_HAS_NATIVE_PTY_HOST
    if (auto proc = GetEntryProcess(entry)) {
      proc->Terminate(reason);
    }
#else
    (void)reason;
#endif
  }

  void TerminateSessionEntry(const std::shared_ptr<SessionEntry>& entry,
                             std::string_view reason) {
    TerminateSessionEntryStatic(entry, reason);
  }

  void ReapRetiredSessions() {
    std::vector<std::shared_ptr<SessionEntry>> to_reap;
    {
      std::lock_guard lock(mutex_);
      if (retired_.empty()) return;
      to_reap.swap(retired_);
    }
    for (auto& entry : to_reap) {
      TerminateSessionEntry(entry, "reaped");
    }
  }

  std::shared_ptr<std::atomic<bool>> alive_ =
      std::make_shared<std::atomic<bool>>(true);
  mutable std::mutex mutex_;
  SendFrameFn send_fn_;
  AuditLogFn audit_fn_;
  PromptAuthorizerFn prompt_authorizer_;
  shell_protocol::RemoteShellMode host_mode_ =
      shell_protocol::RemoteShellMode::Disabled;
  std::size_t max_sessions_per_peer_ = shell_protocol::kMaxSessionsPerPeer;
  uint32_t idle_timeout_sec_ = shell_protocol::kDefaultIdleTimeoutSec;
  bool shutting_down_ = false;
  std::atomic<bool> force_local_system_{false};
  std::set<std::string> approved_peers_;
  std::set<std::string> pending_prompt_peers_;
  std::map<std::string, std::map<uint32_t, std::shared_ptr<SessionEntry>>>
      sessions_;
  std::vector<std::shared_ptr<SessionEntry>> retired_;
  std::atomic<uint64_t> status_revision_{0};
};

}  // namespace crossdesk

#endif  // _SHELL_RUNTIME_H_
