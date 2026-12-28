/*
 * @Author: DI JUNKUN
 * @Date: 2026-10-20
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _UPDATE_CONTROLLER_H_
#define _UPDATE_CONTROLLER_H_

#include "updater/update_core.h"
#include <chrono>
#include <future>
#include <mutex>
#include <optional>
#include <string>

namespace crossdesk::updater {
class Controller {
 public:
  // Only Windows can initiate installation without an explicit user request.
#ifdef _WIN32
  static constexpr bool kSupportsIdleInstall = true;
#else
  static constexpr bool kSupportsIdleInstall = false;
#endif
  enum class State { Idle, Downloading, WaitingToRetry, Downloaded, Preparing, Ready, Failed };
  struct AutomaticUpdate {
    bool download;
    bool install;
    bool idle;
    bool confirming = false;
    UpdateMirror mirror = UpdateMirror::Auto;
    std::optional<UpdateMirror> preferred_mirror = std::nullopt;
  };
  using Clock = std::chrono::steady_clock;

  struct RemoteOps {
    std::function<RemoteUpdateCapability()> query_capability;
    std::function<std::string()> current_version;
    std::function<std::string()> platform_key;
    std::function<bool()> maintenance_active;
    std::function<OfficialManifestCheck(const std::string& platform,
                                        const std::string& current_version,
                                        const HttpProxyRoute& proxy,
                                        UpdateMirror mirror,
                                        std::optional<UpdateMirror> preferred_mirror,
                                        const std::atomic<bool>* cancel)>
        fetch_manifest;
    std::function<void(const Artifact& artifact, const fs::path& destination,
                       std::atomic<int>& progress, const std::atomic<bool>& cancel,
                       const HttpProxyRoute& proxy, UpdateMirror mirror,
                       std::optional<UpdateMirror> preferred_mirror)>
        download_package;
    std::function<bool(UpdateMirror mirror, std::string* error_code, std::string* reason)>
        trigger_service_update;
    struct ServiceStatus {
      bool ok = false;
      bool active = false;
      std::string stage;
      int progress = 0;
      std::string current_version;
      std::string target_version;
      int estimated_restart_seconds = 0;
      std::string error_code;
      std::string reason;
    };
    std::function<ServiceStatus()> query_service_status;
    std::function<bool()> cancel_service_update;
    std::function<bool()> ack_service_restart;
    std::function<bool()> start_local_auth_install_override;
    std::function<bool(bool allow_commit, bool* ready_for_restart,
                       std::string* error_out)>
        poll_local_auth_override;
  };

  explicit Controller(fs::path cache);
  Controller(fs::path cache, RemoteOps remote_ops);
  ~Controller();
  bool Supported() const;
  bool Available(const std::string& envelope, const std::string& version) const;
  void Start(const std::string& envelope, HttpProxyRoute proxy = {},
             UpdateMirror mirror = UpdateMirror::Auto,
             std::optional<UpdateMirror> preferred_mirror = std::nullopt);
  // Call before Poll, including while downloading or awaiting authorization.
  // A null candidate withdraws permission for an automatic job only.
  bool ScheduleAutomatic(const std::string* envelope, AutomaticUpdate options,
                         const std::function<HttpProxyRoute()>& proxy,
                         Clock::time_point now = Clock::now());
  void Defer(const std::string& envelope);
  bool installing_when_idle() const { return action_ == Action::IdleInstall && busy(); }
  bool downloading_in_background() const { return action_ == Action::Download && busy(); }
  // Returns true only after a live helper has acknowledged the prepared job.
  bool Poll(bool allow_commit = true, Clock::time_point now = Clock::now());
  void Cancel();
  void ConfirmStartup();
  State state() const { return state_; }
  int progress() const { return progress_.load(); }
  const std::string& error() const { return error_; }
  bool busy() const { return state_ == State::Downloading || state_ == State::Preparing; }

  // Remote one-click upgrade engine (Zero-Trust: never accepts URL or path).
  RemoteUpdateCapability QueryRemoteCapability() const;
  void SetRemoteUpdateCallback(RemoteUpdateCallback callback);
  bool TriggerRemoteUpdate(const RemoteUpdateRequest& request = {});
  bool CheckRemoteUpdate(const RemoteUpdateRequest& request = {});
  bool StartRemoteUpdate(const RemoteUpdateRequest& request = {});
  bool ConfirmLocalAuthInstall();
  void CancelRemoteUpdate();
  void AcknowledgeRemoteRestart();
  bool PollRemoteUpdate(Clock::time_point now = Clock::now());
  RemoteUpdateSnapshot RemoteSnapshot() const;
  bool remote_update_active() const;

  static bool AllowsRemoteUpdateTrigger(
      bool check_only, bool remote_active, bool has_remote_check,
      bool has_remote_prefetch, bool has_service_trigger, bool service_active,
      bool local_busy, bool local_downloading_in_background,
      bool local_ready) noexcept {
    if (remote_active || has_remote_check || has_remote_prefetch ||
        has_service_trigger || service_active || local_ready) {
      return false;
    }
    if (local_busy && !(check_only && local_downloading_in_background)) {
      return false;
    }
    return true;
  }

 private:
  enum class Action { Download, IdleInstall, ManualInstall };
  struct RemotePrefetchOutcome {
    enum class Kind { UpToDate, Verified, Cancelled, Failed };
    Kind kind = Kind::Failed;
    std::string latest_version;
    std::string envelope;
    std::optional<Artifact> artifact;
    std::optional<UpdateMirror> effective_mirror;
    std::string error_code;
    std::string reason;
  };
  struct ServiceTriggerOutcome {
    bool ok = false;
    std::string error_code;
    std::string reason;
  };

  void Begin(Action action, const std::string& envelope, HttpProxyRoute proxy,
             UpdateMirror mirror, std::optional<UpdateMirror> preferred_mirror);
  void PublishRemoteSnapshot(RemoteUpdateSnapshot snapshot);
  bool BeginLocalAuthInstall(const RemoteUpdateCapability& cap);
  fs::path cache_, job_;
  State state_ = State::Idle;
  Action action_ = Action::ManualInstall;
  UpdateMirror active_mirror_ = UpdateMirror::Auto;
  std::string error_;
  mutable std::string checked_envelope_;
  mutable std::string verified_version_;
  std::string candidate_, deferred_envelope_;
  std::optional<Clock::time_point> idle_since_;
  std::atomic<int> progress_{0};
  std::atomic<bool> cancel_{false};
  std::future<fs::path> pending_;
  std::size_t retry_step_ = 0;
  Clock::time_point deadline_{};  // Next download attempt or helper readiness timeout.

  RemoteOps remote_ops_;
  mutable std::mutex remote_mutex_;
  RemoteUpdateSnapshot remote_snapshot_;
  RemoteUpdateCallback remote_callback_;
  std::atomic<bool> remote_cancel_{false};
  std::atomic<int> remote_worker_stage_{0};
  std::atomic<int> remote_worker_progress_{0};
  std::mutex remote_target_mutex_;
  std::string remote_worker_target_version_;
  RemoteUpdateRequest remote_request_;
  RemoteUpdateCapability remote_capability_;
  std::string remote_verified_envelope_;
  std::optional<Artifact> remote_verified_artifact_;
  std::optional<UpdateMirror> remote_effective_mirror_;
  std::future<OfficialManifestCheck> remote_check_future_;
  std::future<RemotePrefetchOutcome> remote_prefetch_future_;
  std::future<ServiceTriggerOutcome> remote_service_trigger_future_;
  std::future<RemoteOps::ServiceStatus> remote_service_poll_future_;
  bool remote_service_active_ = false;
  bool remote_using_local_coordinator_ = false;
  bool remote_restart_notified_ = false;
  bool remote_restart_acked_ = false;
  bool remote_service_ack_sent_ = false;
  int remote_service_poll_failures_ = 0;
  Clock::time_point remote_next_service_poll_{};
  Clock::time_point remote_restart_notified_at_{};
};
}  // namespace crossdesk::updater

#endif
