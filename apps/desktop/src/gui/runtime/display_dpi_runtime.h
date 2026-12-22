/*
 * @Author: DI JUNKUN
 * @Date: 2026-12-22
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef CROSSDESK_GUI_RUNTIME_DISPLAY_DPI_RUNTIME_H_
#define CROSSDESK_GUI_RUNTIME_DISPLAY_DPI_RUNTIME_H_

#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "common/display_info.h"

namespace crossdesk {

inline constexpr int kMinRemoteDpiPercent = 100;
inline constexpr int kMaxRemoteDpiPercent = 300;
inline constexpr char kDisplayDpiRecoveryFilename[] =
    "display_dpi_recovery.json";

struct DisplayDpiInfo {
  int display_id = 0;
  std::string display_key;
  bool supported = false;
  bool read_only = true;
  bool is_hidpi = false;
  bool is_virtual = false;
  int current_percent = 0;
  int recommended_percent = 0;
  std::vector<int> supported_scales;
  std::string reason;

  bool IsAdjustable() const {
    return supported && !read_only && supported_scales.size() > 1;
  }

  bool operator==(const DisplayDpiInfo& other) const {
    return display_id == other.display_id && display_key == other.display_key &&
           supported == other.supported && read_only == other.read_only &&
           is_hidpi == other.is_hidpi && is_virtual == other.is_virtual &&
           current_percent == other.current_percent &&
           recommended_percent == other.recommended_percent &&
           supported_scales == other.supported_scales && reason == other.reason;
  }
};

struct DisplayDpiChangeRequest {
  int display_id = 0;
  std::string display_key;
  int target_dpi_percent = 0;
  uint32_t request_id = 0;
};

struct DisplayDpiApplyOutcome {
  bool accepted = false;
  bool changed = false;
  int applied_percent = 0;
  DisplayDpiInfo display_info;
  std::string reason;
};

struct DisplayDpiRestoreOutcome {
  bool all_restored = true;
  int restored_count = 0;
  int skipped_local_change_count = 0;
  int skipped_virtual_removed_count = 0;
  int pending_count = 0;
  std::string reason;
};

// Cross-platform runtime facade for remote display DPI scaling and persistent
// crash/disconnect recovery. Thread-safe across UI and transport threads.
//
// Platform behavior:
//   - Windows: full CCD Per-Monitor DPI query/apply (100%-300%) backed by
//              display_dpi_recovery.json transactional crash recovery.
//   - macOS:   read-only HiDPI scale reporting (scaling maps to HiDPI logical
//              resolutions); PlatformSupportsRemoteDpi() returns false.
//   - Linux:   honestly reports supported=false.
class DisplayDpiRuntime {
 public:
  DisplayDpiRuntime();
  ~DisplayDpiRuntime();

  DisplayDpiRuntime(const DisplayDpiRuntime&) = delete;
  DisplayDpiRuntime& operator=(const DisplayDpiRuntime&) = delete;

  static bool PlatformSupportsRemoteDpi();

  // Initializes the crash-recovery journal at
  // <cache_dir>/display_dpi_recovery.json. Idempotent after first init.
  bool Initialize(const std::filesystem::path& cache_dir);
  bool IsInitialized() const;

  // Attempts startup crash recovery from display_dpi_recovery.json.
  // Safe to retry periodically while waiting for desktop unlock.
  DisplayDpiRestoreOutcome RecoverOnStartup();

  // Queries DPI scale capabilities for all displays (display_id == index).
  std::vector<DisplayDpiInfo> QueryAll(
      const std::vector<DisplayInfo>& displays) const;

  // Queries DPI scale capabilities for a single display slot.
  DisplayDpiInfo QueryDisplay(const std::vector<DisplayInfo>& displays,
                              int display_id) const;

  // Applies a remote DPI percentage change under full journal protection:
  // BeforeChange -> Write Journal -> Apply -> Verify -> Commit.
  // Callers must enforce controller authorization and non-view-only gating.
  DisplayDpiApplyOutcome Apply(const std::vector<DisplayInfo>& displays,
                               const DisplayDpiChangeRequest& request);

  // Restores all remotely changed displays to their pre-session baseline.
  // Never overwrites manual local user DPI changes; idempotent when empty.
  DisplayDpiRestoreOutcome RestoreAll();

  bool HasPendingRestore() const;

  // Drops the recovery entry for a display known to have been destroyed
  // (for example, when an adaptive virtual display is unplugged).
  void ForgetDisplay(const std::string& display_key);

 private:
  struct Impl;
  mutable std::mutex mutex_;
  std::unique_ptr<Impl> impl_;
};

}  // namespace crossdesk

#endif  // CROSSDESK_GUI_RUNTIME_DISPLAY_DPI_RUNTIME_H_
