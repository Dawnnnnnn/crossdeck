/*
 * @Author: DI JUNKUN
 * @Date: 2026-12-22
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#include "runtime/display_dpi_runtime.h"

#include <algorithm>
#include <system_error>
#include <utility>

#include "common/private_file.h"
#include "rd_log.h"
#include "runtime/display_dpi_recovery.h"

#ifdef _WIN32
#include "interactive_desktop.h"
#include "platform/windows/screen_capturer/display_dpi_win.h"
#include "platform/windows/screen_capturer/display_resolution_win.h"
#elif defined(__APPLE__)
#include "platform/macos/screen_capturer/display_resolution_mac.h"
#endif

namespace crossdesk {
namespace {

#ifdef _WIN32
DisplayDpiJournalStorage MakePrivateFileDpiJournalStorage() {
  DisplayDpiJournalStorage storage{};
  storage.exists = [](const std::filesystem::path& path) {
    std::error_code ec;
    return std::filesystem::exists(path, ec);
  };
  storage.read = [](const std::filesystem::path& path) {
    return private_file::Read(path);
  };
  storage.write = [](const std::filesystem::path& path,
                     const std::string& text) {
    const auto parent = path.parent_path();
    if (!parent.empty()) {
      std::error_code ec;
      if (!std::filesystem::exists(parent, ec)) {
        private_file::EnsureDirectory(parent);
      }
    }
    private_file::Write(path, text);
  };
  storage.remove = [](const std::filesystem::path& path) {
    std::error_code ec;
    std::filesystem::remove(path, ec);
    return !ec;
  };
  return storage;
}

DisplayDpiRecoverAction ToRecoverAction(WindowsDpiRecoverStatus status) {
  switch (status) {
    case WindowsDpiRecoverStatus::kRestored:
      return DisplayDpiRecoverAction::kRestored;
    case WindowsDpiRecoverStatus::kSkippedLocalChange:
      return DisplayDpiRecoverAction::kSkippedLocalChange;
    case WindowsDpiRecoverStatus::kSkippedVirtualRemoved:
      return DisplayDpiRecoverAction::kSkippedVirtualRemoved;
    case WindowsDpiRecoverStatus::kRetryLater:
    default:
      return DisplayDpiRecoverAction::kRetryLater;
  }
}

DisplayDpiInfo QueryWindowsSlotLocked(const std::vector<DisplayInfo>& displays,
                                      int display_id,
                                      const WindowsDpiApi& api) {
  DisplayDpiInfo info{};
  info.display_id = display_id;
  if (display_id < 0 || display_id >= static_cast<int>(displays.size())) {
    info.reason = "invalid_display";
    return info;
  }

  std::wstring device;
  if (!ResolveWindowsResolutionDisplay(displays[static_cast<size_t>(display_id)],
                                       device, info.display_key)) {
    info.reason = "device_not_found";
    return info;
  }

  WindowsDpiScaleInfo native{};
  const bool ok = QueryWindowsDpiForDevice(device, api, native);
  info.is_virtual = native.is_virtual;
  info.current_percent = native.current_percent;
  info.recommended_percent = native.recommended_percent;
  info.is_hidpi = native.current_percent > 100;
  if (!ok || !native.supported) {
    info.supported = false;
    info.read_only = true;
    info.reason = native.reason.empty() ? "query_failed" : native.reason;
    return info;
  }

  info.supported = true;
  info.read_only = native.supported_scales.size() <= 1;
  info.supported_scales = std::move(native.supported_scales);
  info.reason.clear();
  return info;
}
#endif

#ifdef __APPLE__
DisplayDpiInfo QueryMacSlotLocked(const std::vector<DisplayInfo>& displays,
                                  int display_id) {
  DisplayDpiInfo info{};
  info.display_id = display_id;
  info.supported = false;
  info.read_only = true;
  if (display_id < 0 || display_id >= static_cast<int>(displays.size())) {
    info.reason = "invalid_display";
    return info;
  }
  MacDisplayHidpiInfo hidpi{};
  if (!QueryMacDisplayHidpiScale(displays[static_cast<size_t>(display_id)],
                                 hidpi)) {
    info.reason = "device_not_found";
    return info;
  }
  info.display_key = std::move(hidpi.display_key);
  info.is_hidpi = hidpi.is_hidpi;
  info.current_percent = hidpi.current_scale_percent;
  info.recommended_percent = hidpi.recommended_scale_percent;
  info.reason = "macos_hidpi_logical_resolution";
  return info;
}
#endif

}  // namespace

struct DisplayDpiRuntime::Impl {
  DisplayDpiRecoveryJournal journal;
#ifdef _WIN32
  WindowsDpiApi api = MakeDefaultWindowsDpiApi();
#endif
  bool initialized = false;
};

DisplayDpiRuntime::DisplayDpiRuntime() : impl_(std::make_unique<Impl>()) {}

DisplayDpiRuntime::~DisplayDpiRuntime() = default;

bool DisplayDpiRuntime::PlatformSupportsRemoteDpi() {
#ifdef _WIN32
  return true;
#else
  return false;
#endif
}

bool DisplayDpiRuntime::Initialize(const std::filesystem::path& cache_dir) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (impl_->initialized) {
    return impl_->journal.Healthy() || !PlatformSupportsRemoteDpi();
  }
#ifdef _WIN32
  if (cache_dir.empty()) {
    LOG_WARN("Display DPI: cannot initialize recovery journal with empty cache_dir");
    return false;
  }
  const auto journal_path = cache_dir / kDisplayDpiRecoveryFilename;
  std::string error;
  const bool ok = impl_->journal.Load(
      journal_path, MakePrivateFileDpiJournalStorage(), &error);
  impl_->initialized = true;
  if (!ok) {
    LOG_WARN("Display DPI: recovery journal unreadable ({}); remote DPI edits "
             "disabled to protect user baseline",
             error);
    return false;
  }
  if (!impl_->journal.Empty()) {
    LOG_INFO("Display DPI: loaded {} pending recovery record(s) from {}",
             impl_->journal.Size(), kDisplayDpiRecoveryFilename);
  }
  return true;
#else
  (void)cache_dir;
  impl_->initialized = true;
  return true;
#endif
}

bool DisplayDpiRuntime::IsInitialized() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return impl_->initialized;
}

DisplayDpiRestoreOutcome DisplayDpiRuntime::RecoverOnStartup() {
  return RestoreAll();
}

std::vector<DisplayDpiInfo> DisplayDpiRuntime::QueryAll(
    const std::vector<DisplayInfo>& displays) const {
  std::lock_guard<std::mutex> lock(mutex_);
  std::vector<DisplayDpiInfo> result;
  const int count = static_cast<int>(
      (std::min)(displays.size(), kMaxDisplayDpiRecoveryEntries));
  result.reserve(static_cast<size_t>(count));
  for (int index = 0; index < count; ++index) {
#ifdef _WIN32
    result.push_back(QueryWindowsSlotLocked(displays, index, impl_->api));
#elif defined(__APPLE__)
    result.push_back(QueryMacSlotLocked(displays, index));
#else
    DisplayDpiInfo info{};
    info.display_id = index;
    info.supported = false;
    info.read_only = true;
    info.reason = "unsupported_platform";
    result.push_back(std::move(info));
#endif
  }
  return result;
}

DisplayDpiInfo DisplayDpiRuntime::QueryDisplay(
    const std::vector<DisplayInfo>& displays, int display_id) const {
  std::lock_guard<std::mutex> lock(mutex_);
#ifdef _WIN32
  return QueryWindowsSlotLocked(displays, display_id, impl_->api);
#elif defined(__APPLE__)
  return QueryMacSlotLocked(displays, display_id);
#else
  DisplayDpiInfo info{};
  info.display_id = display_id;
  info.supported = false;
  info.read_only = true;
  info.reason = (display_id < 0 ||
                 display_id >= static_cast<int>(displays.size()))
                    ? "invalid_display"
                    : "unsupported_platform";
  return info;
#endif
}

DisplayDpiApplyOutcome DisplayDpiRuntime::Apply(
    const std::vector<DisplayInfo>& displays,
    const DisplayDpiChangeRequest& request) {
  std::lock_guard<std::mutex> lock(mutex_);
  DisplayDpiApplyOutcome outcome{};

#ifdef _WIN32
  if (request.display_id < 0 ||
      request.display_id >= static_cast<int>(displays.size())) {
    outcome.reason = "invalid_display";
    return outcome;
  }

  if (!IsCurrentSessionUserDesktopActive()) {
    LOG_WARN("Display DPI: request={} rejected while user desktop inactive",
             request.request_id);
    outcome.display_info =
        QueryWindowsSlotLocked(displays, request.display_id, impl_->api);
    outcome.reason = "desktop_inactive";
    return outcome;
  }

  if (!impl_->journal.Healthy()) {
    LOG_WARN("Display DPI: request={} rejected because recovery journal is {}",
             request.request_id,
             impl_->journal.Corrupted() ? "corrupted" : "uninitialized");
    outcome.display_info =
        QueryWindowsSlotLocked(displays, request.display_id, impl_->api);
    outcome.reason = "recovery_journal_unavailable";
    return outcome;
  }

  std::wstring device;
  std::string resolved_key;
  if (!ResolveWindowsResolutionDisplay(
          displays[static_cast<size_t>(request.display_id)], device,
          resolved_key)) {
    outcome.reason = "device_not_found";
    return outcome;
  }
  if (!request.display_key.empty() && resolved_key != request.display_key) {
    LOG_WARN("Display DPI: request={} slot={} display_key mismatch",
             request.request_id, request.display_id);
    outcome.display_info =
        QueryWindowsSlotLocked(displays, request.display_id, impl_->api);
    outcome.reason = "display_key_mismatch";
    return outcome;
  }

  const std::string expected_key =
      request.display_key.empty() ? resolved_key : request.display_key;

  std::string journal_error;
  const auto before_change = [&](const WindowsDpiPendingChange& pending) {
    const bool prepared = impl_->journal.Prepare(
        pending.display_key, pending.current_rel, pending.target_rel,
        pending.current_percent, pending.target_percent, pending.is_virtual,
        &journal_error);
    if (!prepared) {
      LOG_WARN("Display DPI: request={} failed to write recovery journal: {}",
               request.request_id, journal_error);
    }
    return prepared;
  };

  const WindowsDpiApplyResult native = ApplyWindowsDpiForDevice(
      device, expected_key, request.target_dpi_percent, impl_->api,
      before_change);

  if (native.accepted) {
    if (native.changed) {
      std::string commit_err;
      if (!impl_->journal.Commit(native.display_key, &commit_err)) {
        LOG_WARN("Display DPI: request={} journal commit warning: {}",
                 request.request_id, commit_err);
      }
      LOG_INFO("Display DPI: request={} slot={} applied {}% (rel={})",
               request.request_id, request.display_id, native.applied_percent,
               native.applied_rel);
    }
    outcome.accepted = true;
    outcome.changed = native.changed;
    outcome.applied_percent = native.applied_percent;
    outcome.display_info =
        QueryWindowsSlotLocked(displays, request.display_id, impl_->api);
    return outcome;
  }

  if (native.journal_prepared && native.has_active_rel_after_failure) {
    std::string rb_err;
    impl_->journal.RollbackPrepared(native.display_key,
                                    native.active_rel_after_failure,
                                    native.active_percent_after_failure,
                                    &rb_err);
  }
  LOG_WARN("Display DPI: request={} slot={} target={}% failed: {} (err={}, "
           "rolled_back={})",
           request.request_id, request.display_id, request.target_dpi_percent,
           native.reason, native.platform_error, native.rolled_back);
  outcome.accepted = false;
  outcome.changed = false;
  outcome.reason = native.reason.empty() ? "apply_failed" : native.reason;
  outcome.display_info =
      QueryWindowsSlotLocked(displays, request.display_id, impl_->api);
  outcome.applied_percent = outcome.display_info.current_percent;
  return outcome;
#else
  outcome.display_info =
      (request.display_id >= 0 &&
       request.display_id < static_cast<int>(displays.size()))
#ifdef __APPLE__
          ? QueryMacSlotLocked(displays, request.display_id)
#else
          ? DisplayDpiInfo{request.display_id, "", false, true, false, false, 0,
                           0, {}, "unsupported_platform"}
#endif
          : DisplayDpiInfo{request.display_id, "", false, true, false, false, 0,
                           0, {}, "invalid_display"};
  outcome.applied_percent = outcome.display_info.current_percent;
  outcome.reason = "unsupported_platform";
  return outcome;
#endif
}

DisplayDpiRestoreOutcome DisplayDpiRuntime::RestoreAll() {
  std::lock_guard<std::mutex> lock(mutex_);
  DisplayDpiRestoreOutcome outcome{};
#ifdef _WIN32
  if (!impl_->journal.Initialized()) {
    outcome.all_restored = true;
    return outcome;
  }
  if (impl_->journal.Corrupted()) {
    outcome.all_restored = false;
    outcome.reason = "recovery_journal_corrupted";
    return outcome;
  }
  if (impl_->journal.Empty()) {
    outcome.all_restored = true;
    return outcome;
  }
  if (!IsCurrentSessionUserDesktopActive()) {
    outcome.all_restored = false;
    outcome.pending_count = static_cast<int>(impl_->journal.Size());
    outcome.reason = "desktop_inactive";
    return outcome;
  }

  std::string journal_error;
  const auto summary = impl_->journal.RecoverAll(
      [&](const std::string& display_key,
          const DisplayDpiRecoveryRecord& record) {
        WindowsDpiRecoveryTarget target{};
        target.display_key = display_key;
        target.original_rel = record.original_rel;
        target.applied_rel = record.applied_rel;
        target.previous_rel = record.previous_rel;
        target.is_virtual = record.is_virtual;
        std::string detail;
        const auto status =
            RecoverWindowsDpiTarget(target, impl_->api, &detail);
        if (status == WindowsDpiRecoverStatus::kRestored) {
          LOG_INFO("Display DPI: restored display '{}' back to {}% (rel={}, "
                   "detail={})",
                   display_key, record.original_percent, record.original_rel,
                   detail);
        } else if (status == WindowsDpiRecoverStatus::kSkippedLocalChange) {
          LOG_INFO("Display DPI: skipping restore for '{}': {} (preserving "
                   "local user setting)",
                   display_key, detail);
        } else if (status == WindowsDpiRecoverStatus::kSkippedVirtualRemoved) {
          LOG_INFO("Display DPI: dropping recovery entry for removed virtual "
                   "display '{}' ({})",
                   display_key, detail);
        } else {
          LOG_WARN("Display DPI: deferring restore for '{}': {}", display_key,
                   detail);
        }
        return ToRecoverAction(status);
      },
      &journal_error);

  outcome.all_restored = summary.all_restored;
  outcome.restored_count = summary.restored_count;
  outcome.skipped_local_change_count = summary.skipped_local_change_count;
  outcome.skipped_virtual_removed_count = summary.skipped_virtual_removed_count;
  outcome.pending_count = summary.pending_count;
  if (!journal_error.empty()) {
    outcome.reason = journal_error;
  } else if (outcome.pending_count > 0) {
    outcome.reason = "restore_deferred";
  }
  return outcome;
#else
  outcome.all_restored = true;
  return outcome;
#endif
}

bool DisplayDpiRuntime::HasPendingRestore() const {
  std::lock_guard<std::mutex> lock(mutex_);
#ifdef _WIN32
  return impl_->journal.Initialized() && !impl_->journal.Empty();
#else
  return false;
#endif
}

void DisplayDpiRuntime::ForgetDisplay(const std::string& display_key) {
  std::lock_guard<std::mutex> lock(mutex_);
#ifdef _WIN32
  if (!impl_->journal.Healthy() || display_key.empty()) return;
  std::string err;
  if (!impl_->journal.Forget(display_key, &err)) {
    LOG_WARN("Display DPI: failed to forget '{}': {}", display_key, err);
  }
#else
  (void)display_key;
#endif
}

}  // namespace crossdesk
