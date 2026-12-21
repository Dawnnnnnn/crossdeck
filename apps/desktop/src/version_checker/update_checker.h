/*
 * @Author: DI JUNKUN
 * @Date: 2026-09-24
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _UPDATE_CHECKER_H_
#define _UPDATE_CHECKER_H_

#include <chrono>
#include <cstdint>
#include <functional>
#include <future>
#include <optional>
#include <string>

#include "version_checker.h"

namespace crossdesk {

// Owned and polled by the UI thread. Only the fetch function runs on a worker;
// it returns a value and never accesses application or UI state.
class UpdateChecker {
 public:
  // Wall time includes suspend time, so an overdue check runs on the first UI
  // tick after wake, including on platforms whose steady clock pauses in sleep.
  using Clock = std::chrono::system_clock;
  using TimePoint = Clock::time_point;
  using Fetch = std::function<UpdateCheckResult()>;
  using DetailedFetch = std::function<UpdateCheckOutcome()>;
  enum class Status { Idle, Checking, UpToDate, Available, Failed, CertificateError };

  explicit UpdateChecker(std::string current_version,
                         Fetch fetch = CheckUpdate);
  UpdateChecker(std::string current_version, DetailedFetch fetch);
  ~UpdateChecker();

  // Manual requests bypass the schedule, but share an already running check.
  bool RequestCheck(TimePoint now = Clock::now());
  // Clears cached mirror route/failure backoff when the update mirror changes.
  // Any in-flight result from the previous mirror is discarded once ready and
  // immediately followed by a fresh check on the next Poll.
  void NotifyMirrorChanged(TimePoint now = Clock::now());
  // Starts due checks and consumes ready results without blocking. Returns true
  // when a result was consumed; failure leaves the last successful info intact.
  bool Poll(TimePoint now = Clock::now());
  void Stop();

  Status status() const { return status_; }
  bool update_available() const { return update_available_; }
  const std::optional<VersionInfo>& latest() const { return latest_; }
  const std::optional<updater::UpdateMirror>& last_effective_mirror() const {
    return last_effective_mirror_;
  }
  const std::string& last_failed_host() const { return last_failed_host_; }
  std::string reported_server_host() const {
    return last_failed_host_.empty() ? std::string(kUpdateServerHost) : last_failed_host_;
  }

 private:
  void ScheduleRetry(TimePoint now, UpdateCheckError error = UpdateCheckError::Failed);

  std::string current_version_;
  DetailedFetch fetch_;
  std::future<UpdateCheckOutcome> pending_;
  std::optional<VersionInfo> latest_;
  std::optional<updater::UpdateMirror> last_effective_mirror_;
  std::string last_failed_host_;
  TimePoint next_check_{};
  Status status_ = Status::Idle;
  unsigned int failures_ = 0;
  std::uint64_t config_generation_ = 0;
  std::uint64_t pending_generation_ = 0;
  bool update_available_ = false;
  bool stopped_ = false;
};

}  // namespace crossdesk

#endif
