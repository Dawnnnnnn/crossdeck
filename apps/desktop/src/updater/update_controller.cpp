#include "updater/update_controller.h"
#include "updater/update_platform.h"
#include "common/filesystem_utf8.h"
#include "common/private_file.h"

#include <algorithm>
#include <array>
#include <nlohmann/json.hpp>
#include <stdexcept>

namespace crossdesk::updater {
namespace {
using namespace std::chrono_literals;
constexpr std::array<std::chrono::seconds, 5> kDownloadRetryDelays{1min, 5min, 15min, 30min, 6h};
constexpr auto kRemoteServicePollInterval = 250ms;
constexpr auto kRemoteRestartFlushGrace = 1500ms;
constexpr int kDefaultEstimatedRestartSeconds = 30;
constexpr int kMaxConsecutiveServicePollFailures = 8;

Controller::RemoteOps BuildDefaultRemoteOps() {
  Controller::RemoteOps ops;
  ops.query_capability = []() { return QueryRemoteUpdateCapability(); };
  ops.current_version = []() { return CurrentUpdateVersion(); };
  ops.platform_key = []() {
    try {
      return PlatformKey(ExecutablePath());
    } catch (const std::exception&) {
      return std::string{};
    }
  };
  ops.maintenance_active = []() {
    try {
      return MaintenanceActive(ExecutablePath());
    } catch (const std::exception&) {
      return false;
    }
  };
  ops.fetch_manifest = [](const std::string& platform,
                          const std::string& current_version,
                          const HttpProxyRoute& proxy,
                          UpdateMirror mirror,
                          std::optional<UpdateMirror> preferred_mirror,
                          const std::atomic<bool>* cancel) {
    return FetchOfficialSignedUpdate(platform, current_version, proxy, mirror,
                                     preferred_mirror, cancel);
  };
  ops.download_package = [](const Artifact& artifact, const fs::path& destination,
                            std::atomic<int>& progress, const std::atomic<bool>& cancel,
                            const HttpProxyRoute& proxy, UpdateMirror mirror,
                            std::optional<UpdateMirror> preferred_mirror) {
    DownloadPackage(artifact, destination, progress, cancel, proxy, mirror,
                    preferred_mirror);
  };
#ifdef _WIN32
  ops.trigger_service_update = [](UpdateMirror mirror, std::string* error_code,
                                  std::string* reason) {
    return TriggerWindowsServiceUpdate(mirror, error_code, reason);
  };
  ops.query_service_status = []() {
    const auto raw = QueryWindowsServiceUpdateStatus();
    Controller::RemoteOps::ServiceStatus status;
    status.ok = raw.ok;
    status.active = raw.active;
    status.stage = raw.stage;
    status.progress = raw.progress;
    status.current_version = raw.current_version;
    status.target_version = raw.target_version;
    status.estimated_restart_seconds = raw.estimated_restart_seconds;
    status.error_code = raw.error_code;
    status.reason = raw.reason;
    return status;
  };
  ops.cancel_service_update = []() { return CancelWindowsServiceUpdate(); };
  ops.ack_service_restart = []() { return AcknowledgeWindowsServiceRestart(); };
#endif
  return ops;
}

RemoteUpdateState ParseRemoteStageString(std::string_view stage) noexcept {
  if (stage == "idle") return RemoteUpdateState::Idle;
  if (stage == "checking") return RemoteUpdateState::Checking;
  if (stage == "up_to_date") return RemoteUpdateState::UpToDate;
  if (stage == "available") return RemoteUpdateState::Available;
  if (stage == "downloading") return RemoteUpdateState::Downloading;
  if (stage == "verifying") return RemoteUpdateState::Verifying;
  if (stage == "ready_for_auth") return RemoteUpdateState::ReadyForAuth;
  if (stage == "installing") return RemoteUpdateState::Installing;
  if (stage == "restarting") return RemoteUpdateState::Restarting;
  return RemoteUpdateState::Failed;
}

bool IsActiveRemoteState(RemoteUpdateState state) noexcept {
  return state == RemoteUpdateState::Checking ||
         state == RemoteUpdateState::Downloading ||
         state == RemoteUpdateState::Verifying ||
         state == RemoteUpdateState::Installing ||
         state == RemoteUpdateState::Restarting;
}

bool SnapshotsEqual(const RemoteUpdateSnapshot& a, const RemoteUpdateSnapshot& b) noexcept {
  return a.state == b.state && a.progress == b.progress &&
         a.current_version == b.current_version &&
         a.target_version == b.target_version &&
         a.estimated_restart_seconds == b.estimated_restart_seconds &&
         a.silent_capable == b.silent_capable &&
         a.requires_local_auth == b.requires_local_auth &&
         a.should_exit_for_update == b.should_exit_for_update &&
         a.error_code == b.error_code && a.reason == b.reason;
}

// Keep at most one complete download. Its contents are trusted only after
// verification against the current signed manifest, even across restarts.
bool CachedPackage(const fs::path& package, const Artifact& artifact) {
  std::error_code error;
  if (!fs::is_regular_file(fs::symlink_status(package, error))) return false;
  try {
    private_file::EnsureDirectory(package.parent_path());
    VerifyPackage(package, artifact);
    return true;
  } catch (const std::exception&) {
    return false;
  }
}

void Prefetch(const fs::path& package, const Artifact& artifact, std::atomic<int>& progress,
              const std::atomic<bool>& cancel, const HttpProxyRoute& proxy, UpdateMirror mirror,
              std::optional<UpdateMirror> preferred_mirror) {
  if (CachedPackage(package, artifact)) return;
  private_file::EnsureDirectory(package.parent_path());
  fs::remove(package);
  const auto partial = package.parent_path() / "package.partial";
  fs::remove(partial);
  try {
    DownloadPackage(artifact, partial, progress, cancel, proxy, mirror, preferred_mirror);
    if (cancel) throw std::runtime_error("Update cancelled");
    fs::rename(partial, package);
  } catch (...) {
    std::error_code ignored;
    fs::remove(partial, ignored);
    throw;
  }
}
}  // namespace

Controller::Controller(fs::path cache)
    : Controller(std::move(cache), BuildDefaultRemoteOps()) {}

Controller::Controller(fs::path cache, RemoteOps remote_ops)
    : cache_(std::move(cache)), remote_ops_(std::move(remote_ops)) {
  if (!remote_ops_.query_capability) {
    remote_ops_.query_capability = BuildDefaultRemoteOps().query_capability;
  }
  if (!remote_ops_.current_version) {
    remote_ops_.current_version = BuildDefaultRemoteOps().current_version;
  }
  if (!remote_ops_.platform_key) {
    remote_ops_.platform_key = BuildDefaultRemoteOps().platform_key;
  }
  if (!remote_ops_.maintenance_active) {
    remote_ops_.maintenance_active = BuildDefaultRemoteOps().maintenance_active;
  }
  if (!remote_ops_.fetch_manifest) {
    remote_ops_.fetch_manifest = BuildDefaultRemoteOps().fetch_manifest;
  }
  if (!remote_ops_.download_package) {
    remote_ops_.download_package = BuildDefaultRemoteOps().download_package;
  }
  remote_snapshot_.current_version = remote_ops_.current_version();
  // A previous result survives a restart. Incomplete jobs are never replayed.
  try {
    const auto previous = PathFromUtf8(ReadText(cache_ / "last-update", 32768));
    // Do not automatically repeat the same installation after a failed
    // restart (including a declined Windows authorization prompt).
    try {
      const auto request = nlohmann::json::parse(ReadText(previous / "request.json"));
      candidate_ = deferred_envelope_ = request.value("envelope", std::string{});
    } catch (const std::exception&) {}
    if (!fs::exists(previous / "result.json")) {
      state_ = State::Failed;
      error_ = "The previous update was interrupted. Download and retry.\n" + PathUtf8(previous);
      return;
    }
    const auto result = nlohmann::json::parse(ReadText(previous / "result.json"));
    if (!result.value("success", false)) {
      state_ = State::Failed;
      error_ = result.value("error", std::string("Update did not complete")) +
               "\n" + PathUtf8(previous);
    } else if (fs::exists(previous / "started")) {
      // Retire receipts confirmed by older clients too, before temporary
      // storage is cleaned by the OS and a successful update looks interrupted.
      fs::remove(cache_ / "last-update");
    }
  } catch (const std::exception&) {}
}
void Controller::ConfirmStartup() {
  try {
    const auto previous = PathFromUtf8(ReadText(cache_ / "last-update", 32768));
    const auto result = nlohmann::json::parse(ReadText(previous / "result.json"));
    if (!result.value("success", false)) return;
    const auto request = nlohmann::json::parse(ReadText(previous / "request.json"));
    const auto artifact = VerifyEnvelope(request.at("envelope").get<std::string>(), PublicKey(),
                                         PlatformKey(ExecutablePath()), "0.0.0");
    auto built = BuildVersion();
    if (!built.empty() && built[0] == 'v') built.erase(0, 1);
    if (artifact.version == built) {
      WriteText(previous / "started", "started\n");
      // Acknowledge the coordinator first. Successful startup no longer needs
      // a persistent pointer into a temporary job directory.
      fs::remove(cache_ / "last-update");
    }
  } catch (const std::exception&) {}
}
Controller::~Controller() {
  bool exiting_for_update = false;
  {
    std::lock_guard<std::mutex> lock(remote_mutex_);
    // Never invoke caller callbacks during destruction.
    remote_callback_ = nullptr;
    exiting_for_update =
        remote_snapshot_.should_exit_for_update || remote_restart_notified_;
  }
  remote_cancel_ = true;
  if (!exiting_for_update) {
    if (remote_service_active_ && remote_ops_.cancel_service_update) {
      try { remote_ops_.cancel_service_update(); } catch (const std::exception&) {}
    }
    if (remote_using_local_coordinator_) {
      Cancel();
    }
  }
  remote_service_active_ = false;
  remote_using_local_coordinator_ = false;
  if (remote_check_future_.valid()) {
    try { remote_check_future_.wait(); } catch (const std::exception&) {}
  }
  if (remote_prefetch_future_.valid()) {
    try { remote_prefetch_future_.wait(); } catch (const std::exception&) {}
  }
  if (remote_service_trigger_future_.valid()) {
    try { remote_service_trigger_future_.wait(); } catch (const std::exception&) {}
  }
  if (remote_service_poll_future_.valid()) {
    try { remote_service_poll_future_.wait(); } catch (const std::exception&) {}
  }
  Cancel();
  if (pending_.valid()) {
    try {
      const auto prepared = pending_.get();
      if (!prepared.empty()) WriteText(prepared / "cancel", "cancel\n");
    } catch (const std::exception&) {}
  }
}
bool Controller::Supported() const {
  try {
    return PublicKey().size() == 64 && SupportedInstallation(ExecutablePath());
  } catch (const std::exception&) { return false; }
}
bool Controller::Available(const std::string& envelope, const std::string& version) const {
  if (envelope.empty() || version.empty()) return false;
  if (checked_envelope_ != envelope) {
    checked_envelope_ = envelope;
    verified_version_.clear();
    try {
      const auto application = ExecutablePath();
      if (SupportedInstallation(application))
        verified_version_ = VerifyEnvelope(envelope, PublicKey(), PlatformKey(application),
                                           BuildVersion()).version;
    } catch (const std::exception&) {}
  }
  return verified_version_ == version;
}
void Controller::Defer(const std::string& envelope) {
  deferred_envelope_ = envelope;
  idle_since_.reset();
}
bool Controller::ScheduleAutomatic(const std::string* envelope, AutomaticUpdate options,
                                   const std::function<HttpProxyRoute()>& proxy,
                                   Clock::time_point now) {
  const auto mirror = NormalizeUpdateMirror(options.mirror);
  const bool mirror_changed = mirror != active_mirror_;
  const bool current = envelope && *envelope == candidate_;
  if (busy()) {
    if (downloading_in_background() && (!current || !options.download || mirror_changed)) Cancel();
    if (installing_when_idle() && !cancel_ && (!current || !options.install || !options.idle)) {
      // Re-arm after interrupted downloads, but never prompt twice for the
      // same installation after the coordinator has requested authorization.
      if (state_ == State::Downloading) deferred_envelope_.clear();
      Cancel();
    }
    return false;
  }
  if (state_ == State::WaitingToRetry && (!options.download || !current || mirror_changed))
    Cancel();
  if (!envelope || envelope->empty() || state_ == State::Ready) {
    idle_since_.reset();
    return false;
  }
  if (current && state_ == State::Failed && mirror_changed) {
    state_ = State::Idle;
    error_.clear();
  }
  if (!current) {
    if (state_ == State::Downloaded || (state_ == State::Failed && !candidate_.empty())) {
      state_ = State::Idle;
      error_.clear();
    }
    candidate_ = *envelope;
    idle_since_.reset();
  }
  // Starting a background job would dismiss a pending manual confirmation.
  if (state_ == State::Failed || options.confirming) return false;
  if (options.download && (state_ == State::Idle || state_ == State::WaitingToRetry)) {
    if (state_ == State::WaitingToRetry && now < deadline_) return false;
    Begin(Action::Download, *envelope, proxy(), mirror, options.preferred_mirror);
    return false;
  }
  const bool scheduled = kSupportsIdleInstall && options.install &&
                         *envelope != deferred_envelope_;
  if (!scheduled || !options.idle) {
    idle_since_.reset();
    return scheduled;
  }
  if (!idle_since_) idle_since_ = now;
  if (now - *idle_since_ < std::chrono::minutes(5)) return true;
  Begin(Action::IdleInstall, *envelope, proxy(), mirror, options.preferred_mirror);
  return false;
}
void Controller::Start(const std::string& envelope, HttpProxyRoute proxy, UpdateMirror mirror,
                       std::optional<UpdateMirror> preferred_mirror) {
  if (!busy() && state_ != State::Ready)
    Begin(Action::ManualInstall, envelope, std::move(proxy), mirror, preferred_mirror);
}
void Controller::Begin(Action action, const std::string& envelope, HttpProxyRoute proxy,
                       UpdateMirror mirror, std::optional<UpdateMirror> preferred_mirror) {
  if (action != Action::Download || state_ != State::WaitingToRetry) retry_step_ = 0;
  candidate_ = envelope;
  action_ = action;
  active_mirror_ = NormalizeUpdateMirror(mirror);
  idle_since_.reset();
  if (action != Action::Download) Defer(envelope);
  error_.clear();
  progress_ = 0;
  cancel_ = false;
  state_ = state_ == State::Downloaded ? State::Preparing : State::Downloading;
  job_.clear();
  try {
    pending_ = std::async(
        std::launch::async,
        [this, action, envelope, proxy = std::move(proxy), mirror = active_mirror_,
         preferred_mirror] {
          const auto application = ExecutablePath();
          if (!SupportedInstallation(application))
            throw std::runtime_error("Unsupported installation");
          const auto artifact =
              VerifyEnvelope(envelope, PublicKey(), PlatformKey(application), BuildVersion());
          const auto package = cache_ / "updates" / "package";
          if (action == Action::Download) {
            Prefetch(package, artifact, progress_, cancel_, proxy, mirror, preferred_mirror);
            return fs::path{};  // No request, helper, or system authorization.
          }
          const auto job = PrivateDirectory();
          try {
            WriteText(job / "request.json",
                      nlohmann::json{{"application", PathUtf8(application)},
                                     {"envelope", envelope},
                                     {"restart_arguments", RestartArguments()}}
                          .dump());
            if (CachedPackage(package, artifact))
              CopyPackage(package, job / artifact.filename, artifact);
            else
              DownloadPackage(artifact, job / artifact.filename, progress_, cancel_, proxy, mirror,
                              preferred_mirror);
            if (cancel_) throw std::runtime_error("Update cancelled");
            // Relocate the coordinator so package installation can replace the
            // installed helper too. Its crypto/runtime dependencies are static.
            const auto helper = job / HelperPath(application).filename();
            fs::copy_file(HelperPath(application), helper);
            fs::permissions(helper, fs::perms::owner_all);
            if (cancel_) throw std::runtime_error("Update cancelled");
            Launch(helper, {"--coordinate", PathUtf8(job)});
            return job;
          } catch (...) {
            // Only this freshly created directory is owned by this worker.
            std::error_code ignored;
            fs::remove_all(job, ignored);
            throw;
          }
        });
  } catch (const std::exception& exception) {
    error_ = exception.what();
    state_ = State::Failed;
  }
}
bool Controller::Poll(bool allow_commit, Clock::time_point now) {
  try {
    if (pending_.valid()) {
      if (pending_.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
        return false;
      try {
        job_ = pending_.get();
      } catch (const TransientDownloadError& failure) {
        // Never repeat an installation or an authorization prompt.
        if (cancel_ || action_ != Action::Download) throw;
        const auto delay = (std::max)(kDownloadRetryDelays[retry_step_], failure.retry_after);
        if (delay > std::chrono::duration_cast<std::chrono::seconds>(Clock::time_point::max() - now))
          throw;
        deadline_ = now + delay;
        if (retry_step_ + 1 < kDownloadRetryDelays.size()) ++retry_step_;
        error_ = failure.what();
        state_ = State::WaitingToRetry;
        return false;
      }
      if (action_ == Action::Download) {
        state_ = cancel_ ? State::Idle : State::Downloaded;
        return false;
      }
      // POSIX readiness includes the system authorization dialog and staging
      // the verified package; keep the GUI available while the user approves.
      deadline_ = now + 5min;
      state_ = State::Preparing;
    }
    if (state_ != State::Preparing) return false;
    if (cancel_) throw std::runtime_error("Update cancelled");
    if (fs::exists(job_ / "result.json")) {
      const auto result = nlohmann::json::parse(ReadText(job_ / "result.json"));
      throw std::runtime_error(result.value("error", std::string("Update preparation failed")));
    }
    if (allow_commit && fs::exists(job_ / "ready")) {
      WriteText(cache_ / "last-update", PathUtf8(job_));
      WriteText(job_ / "commit", "install\n");
      state_ = State::Ready;
      // Cache cleanup must not turn a committed installation into a failure.
      try {
        const auto directory = cache_ / "updates";
        if (fs::exists(directory)) {
          private_file::EnsureDirectory(directory);
          fs::remove(directory / "package");
        }
      } catch (const std::exception&) {}
      return true;
    }
    if (now >= deadline_)
      throw std::runtime_error("Update helper did not become ready");
  } catch (const std::exception& exception) {
    const bool cancelled = cancel_.load();
    if (state_ == State::Preparing) Cancel();
    error_ = exception.what();
    state_ = cancelled ? State::Idle : State::Failed;
    if (cancelled) error_.clear();
  }
  return false;
}
void Controller::Cancel() {
  cancel_ = true;
  if (state_ == State::WaitingToRetry) {
    state_ = State::Idle;
    error_.clear();
  }
  if (state_ == State::Preparing && !job_.empty()) {
    try { WriteText(job_ / "cancel", "cancel\n"); } catch (const std::exception&) {}
  }
}

RemoteUpdateCapability Controller::QueryRemoteCapability() const {
  try {
    return remote_ops_.query_capability ? remote_ops_.query_capability()
                                        : RemoteUpdateCapability{};
  } catch (const std::exception&) {
    return RemoteUpdateCapability{false, false, false, "capability_query_failed"};
  }
}

void Controller::SetRemoteUpdateCallback(RemoteUpdateCallback callback) {
  std::lock_guard<std::mutex> lock(remote_mutex_);
  remote_callback_ = std::move(callback);
}

RemoteUpdateSnapshot Controller::RemoteSnapshot() const {
  std::lock_guard<std::mutex> lock(remote_mutex_);
  return remote_snapshot_;
}

bool Controller::remote_update_active() const {
  std::lock_guard<std::mutex> lock(remote_mutex_);
  return IsActiveRemoteState(remote_snapshot_.state) ||
         (remote_snapshot_.state == RemoteUpdateState::ReadyForAuth &&
          remote_using_local_coordinator_);
}

void Controller::PublishRemoteSnapshot(RemoteUpdateSnapshot snapshot) {
  RemoteUpdateCallback callback;
  bool changed = false;
  {
    std::lock_guard<std::mutex> lock(remote_mutex_);
    if (!SnapshotsEqual(remote_snapshot_, snapshot)) {
      remote_snapshot_ = snapshot;
      callback = remote_callback_;
      changed = true;
    }
  }
  if (changed && callback) {
    callback(snapshot);
  }
}

bool Controller::CheckRemoteUpdate(const RemoteUpdateRequest& request) {
  RemoteUpdateRequest check_req = request;
  check_req.check_only = true;
  return TriggerRemoteUpdate(check_req);
}

bool Controller::StartRemoteUpdate(const RemoteUpdateRequest& request) {
  RemoteUpdateRequest start_req = request;
  start_req.check_only = false;
  return TriggerRemoteUpdate(start_req);
}

bool Controller::TriggerRemoteUpdate(const RemoteUpdateRequest& request) {
  // Reject re-entrant remote updates or conflicts with an active local update.
  // A read-only manifest check does not touch local download state or cached
  // package files, so allow it while a passive background prefetch is running.
  if (!AllowsRemoteUpdateTrigger(
          request.check_only, remote_update_active(),
          remote_check_future_.valid(), remote_prefetch_future_.valid(),
          remote_service_trigger_future_.valid(), remote_service_active_,
          busy(), downloading_in_background(), state_ == State::Ready)) {
    return false;
  }

  const RemoteUpdateCapability cap = QueryRemoteCapability();
  const std::string current_ver =
      remote_ops_.current_version ? remote_ops_.current_version() : CurrentUpdateVersion();

  if (!cap.supported) {
    RemoteUpdateSnapshot snap;
    snap.state = RemoteUpdateState::Failed;
    snap.current_version = current_ver;
    snap.silent_capable = cap.silent_capable;
    snap.requires_local_auth = cap.requires_local_auth;
    snap.error_code = "unsupported";
    snap.reason = cap.reason.empty() ? "unsupported_installation" : cap.reason;
    PublishRemoteSnapshot(std::move(snap));
    return false;
  }

  if (!request.check_only && remote_ops_.maintenance_active &&
      remote_ops_.maintenance_active()) {
    RemoteUpdateSnapshot snap;
    snap.state = RemoteUpdateState::Failed;
    snap.current_version = current_ver;
    snap.silent_capable = cap.silent_capable;
    snap.requires_local_auth = cap.requires_local_auth;
    snap.error_code = "already_running";
    snap.reason = "An update is already running";
    PublishRemoteSnapshot(std::move(snap));
    return false;
  }

  remote_request_ = request;
  remote_request_.mirror = NormalizeUpdateMirror(request.mirror);
  remote_capability_ = cap;
  remote_cancel_ = false;
  remote_worker_stage_ = static_cast<int>(RemoteUpdateState::Checking);
  remote_worker_progress_ = 0;
  {
    std::lock_guard<std::mutex> lock(remote_target_mutex_);
    remote_worker_target_version_.clear();
  }
  remote_using_local_coordinator_ = false;
  remote_restart_notified_ = false;
  remote_restart_acked_ = false;
  remote_service_ack_sent_ = false;
  remote_service_poll_failures_ = 0;

  RemoteUpdateSnapshot checking;
  checking.state = RemoteUpdateState::Checking;
  checking.progress = 0;
  checking.current_version = current_ver;
  checking.silent_capable = cap.silent_capable;
  checking.requires_local_auth = cap.requires_local_auth;
  PublishRemoteSnapshot(checking);

  const std::string platform = remote_ops_.platform_key ? remote_ops_.platform_key() : std::string{};

  if (request.check_only) {
    try {
      auto fetch_fn = remote_ops_.fetch_manifest;
      remote_check_future_ = std::async(
          std::launch::async,
          [this, fetch_fn = std::move(fetch_fn), platform, current_ver, req = remote_request_]() {
            return fetch_fn(platform, current_ver, req.proxy, req.mirror, req.preferred_mirror,
                            &remote_cancel_);
          });
      return true;
    } catch (const std::exception& e) {
      RemoteUpdateSnapshot failed = checking;
      failed.state = RemoteUpdateState::Failed;
      failed.error_code = "worker_start_failed";
      failed.reason = e.what();
      PublishRemoteSnapshot(std::move(failed));
      return false;
    }
  }

  // Path 1: Windows installed + CrossDeckService running -> full silent SYSTEM update.
  if (cap.silent_capable && remote_ops_.trigger_service_update) {
    try {
      auto trigger_fn = remote_ops_.trigger_service_update;
      remote_service_trigger_future_ = std::async(
          std::launch::async,
          [trigger_fn = std::move(trigger_fn), mirror = remote_request_.mirror]() {
            ServiceTriggerOutcome out;
            out.ok = trigger_fn(mirror, &out.error_code, &out.reason);
            return out;
          });
      return true;
    } catch (const std::exception& e) {
      RemoteUpdateSnapshot failed = checking;
      failed.state = RemoteUpdateState::Failed;
      failed.error_code = "service_trigger_failed";
      failed.reason = e.what();
      PublishRemoteSnapshot(std::move(failed));
      return false;
    }
  }

  // Path 2: Non-silent platforms (macOS, Linux desktop polkit, Windows without service).
  // Zero-Trust check -> silent background download -> SHA-256 verify -> ReadyForAuth.
  try {
    auto fetch_fn = remote_ops_.fetch_manifest;
    auto download_fn = remote_ops_.download_package;
    const fs::path cache_dir = cache_;
    remote_prefetch_future_ = std::async(
        std::launch::async,
        [this, fetch_fn = std::move(fetch_fn), download_fn = std::move(download_fn),
         cache_dir, platform, current_ver, req = remote_request_]() -> RemotePrefetchOutcome {
          RemotePrefetchOutcome out;
          const auto checked = fetch_fn(platform, current_ver, req.proxy, req.mirror,
                                        req.preferred_mirror, &remote_cancel_);
          if (remote_cancel_.load()) {
            out.kind = RemotePrefetchOutcome::Kind::Cancelled;
            return out;
          }
          if (checked.status == OfficialManifestCheck::Status::UpToDate) {
            out.kind = RemotePrefetchOutcome::Kind::UpToDate;
            out.latest_version = checked.latest_version;
            return out;
          }
          if (checked.status != OfficialManifestCheck::Status::UpdateAvailable ||
              !checked.artifact.has_value()) {
            out.kind = RemotePrefetchOutcome::Kind::Failed;
            out.error_code = checked.error_code.empty() ? "manifest_check_failed"
                                                        : checked.error_code;
            out.reason = checked.error_message;
            return out;
          }

          const Artifact artifact = *checked.artifact;
          {
            std::lock_guard<std::mutex> lock(remote_target_mutex_);
            remote_worker_target_version_ = artifact.version;
          }
          remote_worker_progress_ = 0;
          remote_worker_stage_ = static_cast<int>(RemoteUpdateState::Downloading);

          try {
            const fs::path package_dir = cache_dir / "updates";
            const fs::path package = package_dir / "package";
            if (!CachedPackage(package, artifact)) {
              private_file::EnsureDirectory(package_dir);
              std::error_code ignored;
              fs::remove(package, ignored);
              const fs::path partial = package_dir / "package.partial";
              fs::remove(partial, ignored);
              try {
                download_fn(artifact, partial, remote_worker_progress_, remote_cancel_,
                            req.proxy, req.mirror,
                            checked.effective_mirror ? checked.effective_mirror
                                                     : req.preferred_mirror);
                if (remote_cancel_.load()) {
                  fs::remove(partial, ignored);
                  out.kind = RemotePrefetchOutcome::Kind::Cancelled;
                  return out;
                }
                remote_worker_stage_ = static_cast<int>(RemoteUpdateState::Verifying);
                remote_worker_progress_ = 100;
                VerifyPackage(partial, artifact);
                fs::rename(partial, package);
              } catch (...) {
                fs::remove(partial, ignored);
                throw;
              }
            } else {
              remote_worker_stage_ = static_cast<int>(RemoteUpdateState::Verifying);
              remote_worker_progress_ = 100;
              VerifyPackage(package, artifact);
            }
            if (remote_cancel_.load()) {
              out.kind = RemotePrefetchOutcome::Kind::Cancelled;
              return out;
            }
            out.kind = RemotePrefetchOutcome::Kind::Verified;
            out.latest_version = artifact.version;
            out.envelope = checked.envelope;
            out.artifact = artifact;
            out.effective_mirror = checked.effective_mirror;
            return out;
          } catch (const std::exception& e) {
            if (remote_cancel_.load()) {
              out.kind = RemotePrefetchOutcome::Kind::Cancelled;
              return out;
            }
            out.kind = RemotePrefetchOutcome::Kind::Failed;
            const std::string msg = e.what();
            if (msg.find("verification") != std::string::npos ||
                msg.find("hash") != std::string::npos) {
              out.error_code = "verification_failed";
            } else {
              out.error_code = "download_failed";
            }
            out.reason = msg;
            return out;
          }
        });
    return true;
  } catch (const std::exception& e) {
    RemoteUpdateSnapshot failed = checking;
    failed.state = RemoteUpdateState::Failed;
    failed.error_code = "worker_start_failed";
    failed.reason = e.what();
    PublishRemoteSnapshot(std::move(failed));
    return false;
  }
}

bool Controller::BeginLocalAuthInstall(const RemoteUpdateCapability& cap) {
  if (remote_verified_envelope_.empty()) return false;
  if (remote_ops_.start_local_auth_install_override) {
    if (!remote_ops_.start_local_auth_install_override()) return false;
    remote_using_local_coordinator_ = true;
    return true;
  }
  Start(remote_verified_envelope_, remote_request_.proxy, remote_request_.mirror,
        remote_effective_mirror_ ? remote_effective_mirror_
                                 : remote_request_.preferred_mirror);
  if (state_ == State::Failed) {
    RemoteUpdateSnapshot failed = RemoteSnapshot();
    failed.state = RemoteUpdateState::Failed;
    failed.silent_capable = cap.silent_capable;
    failed.requires_local_auth = cap.requires_local_auth;
    failed.error_code = "install_launch_failed";
    failed.reason = error_;
    PublishRemoteSnapshot(std::move(failed));
    return false;
  }
  remote_using_local_coordinator_ = true;
  return true;
}

bool Controller::ConfirmLocalAuthInstall() {
  const auto snap = RemoteSnapshot();
  if (snap.state != RemoteUpdateState::ReadyForAuth ||
      remote_using_local_coordinator_ || remote_verified_envelope_.empty()) {
    return false;
  }
  return BeginLocalAuthInstall(remote_capability_);
}

void Controller::CancelRemoteUpdate() {
  remote_cancel_ = true;
  if (remote_service_active_ && remote_ops_.cancel_service_update) {
    try { remote_ops_.cancel_service_update(); } catch (const std::exception&) {}
    remote_service_active_ = false;
  }
  if (remote_using_local_coordinator_) {
    Cancel();
    remote_using_local_coordinator_ = false;
  }
  const auto current = RemoteSnapshot();
  if (IsActiveRemoteState(current.state) ||
      current.state == RemoteUpdateState::ReadyForAuth) {
    RemoteUpdateSnapshot idle;
    idle.state = RemoteUpdateState::Idle;
    idle.current_version = current.current_version;
    idle.silent_capable = current.silent_capable;
    idle.requires_local_auth = current.requires_local_auth;
    PublishRemoteSnapshot(std::move(idle));
  }
}

void Controller::AcknowledgeRemoteRestart() {
  remote_restart_acked_ = true;
  if (remote_service_active_ && !remote_service_ack_sent_ &&
      remote_ops_.ack_service_restart) {
    remote_service_ack_sent_ = true;
    try { remote_ops_.ack_service_restart(); } catch (const std::exception&) {}
  }
}

bool Controller::PollRemoteUpdate(Clock::time_point now) {
  const std::string current_ver =
      remote_ops_.current_version ? remote_ops_.current_version() : CurrentUpdateVersion();

  // Drain any stale service poll future left over from a cancelled run.
  if (!remote_service_active_ && remote_service_poll_future_.valid() &&
      remote_service_poll_future_.wait_for(0ms) == std::future_status::ready) {
    try {
      (void)remote_service_poll_future_.get();
    } catch (const std::exception&) {}
  }

  // 1. Check-only completion.
  if (remote_check_future_.valid() &&
      remote_check_future_.wait_for(0ms) == std::future_status::ready) {
    OfficialManifestCheck checked;
    try {
      checked = remote_check_future_.get();
    } catch (const std::exception& e) {
      checked.status = OfficialManifestCheck::Status::Failed;
      checked.error_code = "manifest_check_failed";
      checked.error_message = e.what();
    }
    if (remote_cancel_.load()) {
      RemoteUpdateSnapshot idle;
      idle.state = RemoteUpdateState::Idle;
      idle.current_version = current_ver;
      idle.silent_capable = remote_capability_.silent_capable;
      idle.requires_local_auth = remote_capability_.requires_local_auth;
      PublishRemoteSnapshot(std::move(idle));
      return false;
    }
    RemoteUpdateSnapshot snap;
    snap.current_version = current_ver;
    snap.silent_capable = remote_capability_.silent_capable;
    snap.requires_local_auth = remote_capability_.requires_local_auth;
    if (checked.status == OfficialManifestCheck::Status::UpToDate) {
      snap.state = RemoteUpdateState::UpToDate;
      snap.progress = 100;
      snap.target_version = checked.latest_version;
    } else if (checked.status == OfficialManifestCheck::Status::UpdateAvailable &&
               checked.artifact.has_value()) {
      remote_verified_envelope_ = checked.envelope;
      remote_verified_artifact_ = checked.artifact;
      remote_effective_mirror_ = checked.effective_mirror;
      snap.state = RemoteUpdateState::Available;
      snap.progress = 0;
      snap.target_version = checked.artifact->version;
    } else {
      snap.state = RemoteUpdateState::Failed;
      snap.error_code = checked.error_code.empty() ? "manifest_check_failed"
                                                   : checked.error_code;
      snap.reason = checked.error_message;
    }
    PublishRemoteSnapshot(std::move(snap));
    return false;
  }

  // 2. Windows silent service trigger completion.
  if (remote_service_trigger_future_.valid() &&
      remote_service_trigger_future_.wait_for(0ms) == std::future_status::ready) {
    ServiceTriggerOutcome triggered;
    try {
      triggered = remote_service_trigger_future_.get();
    } catch (const std::exception& e) {
      triggered.ok = false;
      triggered.error_code = "service_trigger_failed";
      triggered.reason = e.what();
    }
    if (remote_cancel_.load()) {
      if (triggered.ok && remote_ops_.cancel_service_update) {
        try { remote_ops_.cancel_service_update(); } catch (const std::exception&) {}
      }
      return false;
    }
    if (!triggered.ok) {
      RemoteUpdateSnapshot failed;
      failed.state = RemoteUpdateState::Failed;
      failed.current_version = current_ver;
      failed.silent_capable = remote_capability_.silent_capable;
      failed.requires_local_auth = remote_capability_.requires_local_auth;
      failed.error_code = triggered.error_code.empty() ? "service_trigger_failed"
                                                       : triggered.error_code;
      failed.reason = triggered.reason;
      PublishRemoteSnapshot(std::move(failed));
      return false;
    }
    remote_service_active_ = true;
    remote_service_poll_failures_ = 0;
    remote_next_service_poll_ = now;
  }

  // 3. Windows silent service status polling.
  if (remote_service_active_) {
    if (remote_service_poll_future_.valid() &&
        remote_service_poll_future_.wait_for(0ms) == std::future_status::ready) {
      RemoteOps::ServiceStatus svc;
      try {
        svc = remote_service_poll_future_.get();
      } catch (const std::exception& e) {
        svc.ok = false;
        svc.error_code = "service_poll_failed";
        svc.reason = e.what();
      }

      if (!svc.ok) {
        if (remote_restart_notified_) {
          // CrossDeckService was stopped by crossdeck_updater --service-update
          // to begin NSIS installation; exit cleanly now.
          RemoteUpdateSnapshot exiting = RemoteSnapshot();
          exiting.state = RemoteUpdateState::Restarting;
          exiting.progress = 100;
          exiting.estimated_restart_seconds =
              exiting.estimated_restart_seconds > 0 ? exiting.estimated_restart_seconds
                                                    : kDefaultEstimatedRestartSeconds;
          exiting.should_exit_for_update = true;
          PublishRemoteSnapshot(exiting);
          return true;
        }
        if (++remote_service_poll_failures_ >= kMaxConsecutiveServicePollFailures) {
          remote_service_active_ = false;
          RemoteUpdateSnapshot failed;
          failed.state = RemoteUpdateState::Failed;
          failed.current_version = current_ver;
          failed.silent_capable = remote_capability_.silent_capable;
          failed.requires_local_auth = remote_capability_.requires_local_auth;
          failed.error_code = svc.error_code.empty() ? "service_connection_lost"
                                                     : svc.error_code;
          failed.reason = svc.reason.empty() ? "Lost connection to CrossDeckService"
                                             : svc.reason;
          PublishRemoteSnapshot(std::move(failed));
          return false;
        }
      } else {
        remote_service_poll_failures_ = 0;
        const RemoteUpdateState mapped = ParseRemoteStageString(svc.stage);
        RemoteUpdateSnapshot snap;
        snap.state = mapped;
        snap.progress = (std::max)(0, (std::min)(100, svc.progress));
        snap.current_version = svc.current_version.empty() ? current_ver : svc.current_version;
        snap.target_version = svc.target_version;
        snap.estimated_restart_seconds = svc.estimated_restart_seconds;
        snap.silent_capable = true;
        snap.requires_local_auth = false;
        snap.error_code = svc.error_code;
        snap.reason = svc.reason;

        if (mapped == RemoteUpdateState::UpToDate ||
            mapped == RemoteUpdateState::Failed) {
          remote_service_active_ = false;
          PublishRemoteSnapshot(std::move(snap));
          return false;
        }
        if (mapped == RemoteUpdateState::Restarting) {
          if (snap.estimated_restart_seconds <= 0) {
            snap.estimated_restart_seconds = kDefaultEstimatedRestartSeconds;
          }
          if (!remote_restart_notified_) {
            remote_restart_notified_ = true;
            remote_restart_notified_at_ = now;
            PublishRemoteSnapshot(snap);
            return false;
          }
        }
        if (mapped == RemoteUpdateState::Installing) {
          if (snap.estimated_restart_seconds <= 0) {
            snap.estimated_restart_seconds = kDefaultEstimatedRestartSeconds;
          }
          snap.should_exit_for_update = true;
          PublishRemoteSnapshot(snap);
          return true;
        }
        PublishRemoteSnapshot(std::move(snap));
      }
    }

    if (remote_restart_notified_) {
      if (remote_restart_acked_ || now - remote_restart_notified_at_ >= kRemoteRestartFlushGrace) {
        if (!remote_service_ack_sent_ && remote_ops_.ack_service_restart) {
          remote_service_ack_sent_ = true;
          try { remote_ops_.ack_service_restart(); } catch (const std::exception&) {}
        }
        RemoteUpdateSnapshot exiting = RemoteSnapshot();
        exiting.should_exit_for_update = true;
        PublishRemoteSnapshot(exiting);
        return true;
      }
    }

    if (remote_service_active_ && !remote_service_poll_future_.valid() &&
        now >= remote_next_service_poll_ && remote_ops_.query_service_status) {
      remote_next_service_poll_ = now + kRemoteServicePollInterval;
      try {
        auto poll_fn = remote_ops_.query_service_status;
        remote_service_poll_future_ = std::async(std::launch::async, std::move(poll_fn));
      } catch (const std::exception&) {}
    }
    return false;
  }

  // 4. Non-silent prefetch worker progress & completion.
  if (remote_prefetch_future_.valid()) {
    if (remote_prefetch_future_.wait_for(0ms) != std::future_status::ready) {
      if (!remote_cancel_.load()) {
        const auto worker_state =
            static_cast<RemoteUpdateState>(remote_worker_stage_.load());
        if (worker_state == RemoteUpdateState::Downloading ||
            worker_state == RemoteUpdateState::Verifying) {
          RemoteUpdateSnapshot progress_snap;
          progress_snap.state = worker_state;
          progress_snap.progress =
              (std::max)(0, (std::min)(100, remote_worker_progress_.load()));
          progress_snap.current_version = current_ver;
          {
            std::lock_guard<std::mutex> lock(remote_target_mutex_);
            progress_snap.target_version = remote_worker_target_version_;
          }
          progress_snap.silent_capable = remote_capability_.silent_capable;
          progress_snap.requires_local_auth = remote_capability_.requires_local_auth;
          PublishRemoteSnapshot(std::move(progress_snap));
        }
      }
      return false;
    }

    RemotePrefetchOutcome prefetched;
    try {
      prefetched = remote_prefetch_future_.get();
    } catch (const std::exception& e) {
      prefetched.kind = RemotePrefetchOutcome::Kind::Failed;
      prefetched.error_code = "download_failed";
      prefetched.reason = e.what();
    }

    if (prefetched.kind == RemotePrefetchOutcome::Kind::Cancelled ||
        remote_cancel_.load()) {
      RemoteUpdateSnapshot idle;
      idle.state = RemoteUpdateState::Idle;
      idle.current_version = current_ver;
      idle.silent_capable = remote_capability_.silent_capable;
      idle.requires_local_auth = remote_capability_.requires_local_auth;
      PublishRemoteSnapshot(std::move(idle));
      return false;
    }
    if (prefetched.kind == RemotePrefetchOutcome::Kind::UpToDate) {
      RemoteUpdateSnapshot up_to_date;
      up_to_date.state = RemoteUpdateState::UpToDate;
      up_to_date.progress = 100;
      up_to_date.current_version = current_ver;
      up_to_date.target_version = prefetched.latest_version;
      up_to_date.silent_capable = remote_capability_.silent_capable;
      up_to_date.requires_local_auth = remote_capability_.requires_local_auth;
      PublishRemoteSnapshot(std::move(up_to_date));
      return false;
    }
    if (prefetched.kind != RemotePrefetchOutcome::Kind::Verified ||
        !prefetched.artifact.has_value()) {
      RemoteUpdateSnapshot failed;
      failed.state = RemoteUpdateState::Failed;
      failed.current_version = current_ver;
      failed.silent_capable = remote_capability_.silent_capable;
      failed.requires_local_auth = remote_capability_.requires_local_auth;
      failed.error_code = prefetched.error_code.empty() ? "download_failed"
                                                        : prefetched.error_code;
      failed.reason = prefetched.reason;
      PublishRemoteSnapshot(std::move(failed));
      return false;
    }

    remote_verified_envelope_ = prefetched.envelope;
    remote_verified_artifact_ = prefetched.artifact;
    remote_effective_mirror_ = prefetched.effective_mirror;

    RemoteUpdateSnapshot ready_auth;
    ready_auth.state = RemoteUpdateState::ReadyForAuth;
    ready_auth.progress = 100;
    ready_auth.current_version = current_ver;
    ready_auth.target_version = prefetched.artifact->version;
    ready_auth.silent_capable = remote_capability_.silent_capable;
    ready_auth.requires_local_auth = remote_capability_.requires_local_auth;
    ready_auth.reason = remote_capability_.reason;
    PublishRemoteSnapshot(ready_auth);

    // On macOS/Linux desktop, the auth prompt is interactive on the remote
    // desktop so we can launch it automatically when requested. On Windows
    // without service, UAC appears only after CrossDeck exits (disconnecting
    // the controller), so stay at ReadyForAuth unless explicitly confirmed.
    const bool safe_auto_prompt =
        remote_request_.auto_launch_auth_install &&
        remote_capability_.reason != "service_not_running";
    if (safe_auto_prompt) {
      BeginLocalAuthInstall(remote_capability_);
    }
    return false;
  }

  // 5. Local authorization coordinator polling (macOS osascript / Linux pkexec / manual confirm).
  if (remote_using_local_coordinator_) {
    bool ready_for_restart = false;
    std::string local_error;
    bool committed = false;

    if (remote_ops_.poll_local_auth_override) {
      const bool allow_commit =
          remote_restart_notified_ &&
          (remote_restart_acked_ || now - remote_restart_notified_at_ >= kRemoteRestartFlushGrace);
      committed = remote_ops_.poll_local_auth_override(
          allow_commit, &ready_for_restart, &local_error);
      if (!local_error.empty()) {
        remote_using_local_coordinator_ = false;
        RemoteUpdateSnapshot failed = RemoteSnapshot();
        failed.state = RemoteUpdateState::Failed;
        failed.error_code = "auth_cancelled_or_failed";
        failed.reason = local_error;
        PublishRemoteSnapshot(std::move(failed));
        return false;
      }
    } else {
      const bool allow_commit =
          remote_restart_notified_ &&
          (remote_restart_acked_ || now - remote_restart_notified_at_ >= kRemoteRestartFlushGrace);
      committed = Poll(allow_commit, now);
      if (state_ == State::Failed) {
        remote_using_local_coordinator_ = false;
        RemoteUpdateSnapshot failed = RemoteSnapshot();
        failed.state = RemoteUpdateState::Failed;
        failed.error_code = "auth_cancelled_or_failed";
        failed.reason = error_;
        PublishRemoteSnapshot(std::move(failed));
        return false;
      }
      if (state_ == State::Idle) {
        remote_using_local_coordinator_ = false;
        return false;
      }
      if (state_ == State::Preparing && !job_.empty() && fs::exists(job_ / "ready")) {
        ready_for_restart = true;
      }
    }

    if (ready_for_restart && !remote_restart_notified_) {
      remote_restart_notified_ = true;
      remote_restart_notified_at_ = now;
      RemoteUpdateSnapshot restarting = RemoteSnapshot();
      restarting.state = RemoteUpdateState::Restarting;
      restarting.progress = 100;
      restarting.estimated_restart_seconds = kDefaultEstimatedRestartSeconds;
      restarting.reason.clear();
      PublishRemoteSnapshot(std::move(restarting));
      return false;
    }

    if (committed) {
      remote_using_local_coordinator_ = false;
      RemoteUpdateSnapshot exiting = RemoteSnapshot();
      exiting.state = RemoteUpdateState::Restarting;
      exiting.progress = 100;
      exiting.estimated_restart_seconds = kDefaultEstimatedRestartSeconds;
      exiting.should_exit_for_update = true;
      PublishRemoteSnapshot(exiting);
      return true;
    }
  }

  return false;
}
}  // namespace crossdesk::updater
