/*
 * @Author: DI JUNKUN
 * @Date: 2026-12-22
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef CROSSDESK_ADAPTIVE_DISPLAY_MATCHER_H_
#define CROSSDESK_ADAPTIVE_DISPLAY_MATCHER_H_

#include <algorithm>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace crossdesk {

enum class AdaptiveMatchMode {
  kInactive = 0,
  kPhysicalSwitched = 1,
  kVirtualDisplay = 2,
};

enum class AdaptiveMatchStatus {
  kAlreadyMatched = 0,
  kMatchedPhysical = 1,
  kMatchedVirtual = 2,
  kInvalidRequest = 3,
  kBlockedByPrivacy = 4,
  kDesktopUnavailable = 5,
  kPhysicalUnsupported = 6,
  kRequiresElevation = 7,
  kDriverUnavailable = 8,
  kPhysicalSwitchFailed = 9,
  kVirtualProvisionFailed = 10,
};

inline const char* AdaptiveMatchStatusName(AdaptiveMatchStatus status) {
  switch (status) {
    case AdaptiveMatchStatus::kAlreadyMatched:
      return "already_matched";
    case AdaptiveMatchStatus::kMatchedPhysical:
      return "matched_physical";
    case AdaptiveMatchStatus::kMatchedVirtual:
      return "matched_virtual";
    case AdaptiveMatchStatus::kInvalidRequest:
      return "invalid_request";
    case AdaptiveMatchStatus::kBlockedByPrivacy:
      return "blocked_by_privacy";
    case AdaptiveMatchStatus::kDesktopUnavailable:
      return "desktop_unavailable";
    case AdaptiveMatchStatus::kPhysicalUnsupported:
      return "physical_unsupported";
    case AdaptiveMatchStatus::kRequiresElevation:
      return "requires_elevation";
    case AdaptiveMatchStatus::kDriverUnavailable:
      return "driver_unavailable";
    case AdaptiveMatchStatus::kPhysicalSwitchFailed:
      return "physical_switch_failed";
    case AdaptiveMatchStatus::kVirtualProvisionFailed:
      return "virtual_provision_failed";
  }
  return "unknown";
}

struct AdaptiveMatchRequest {
  int target_width = 0;
  int target_height = 0;
  int display_slot = 0;
  std::string target_display_key;
  bool allow_virtual_display = true;
  bool allow_driver_install = false;
};

struct AdaptiveMatchResult {
  AdaptiveMatchStatus status = AdaptiveMatchStatus::kInvalidRequest;
  AdaptiveMatchMode active_mode = AdaptiveMatchMode::kInactive;
  int applied_width = 0;
  int applied_height = 0;
  std::string virtual_display_label;
  std::string reason;

  bool Succeeded() const {
    return status == AdaptiveMatchStatus::kAlreadyMatched ||
           status == AdaptiveMatchStatus::kMatchedPhysical ||
           status == AdaptiveMatchStatus::kMatchedVirtual;
  }
};

struct AdaptiveRestoreResult {
  bool restored = true;
  bool deferred = false;
  std::string reason;
};

struct AdaptivePhysicalTarget {
  std::string device_name;
  std::string display_key;
  int current_width = 0;
  int current_height = 0;
  std::vector<std::pair<int, int>> supported_modes;
  // Captures the original mode credentials and restores dynamically on call.
  std::function<bool()> capture_restore_fn;
  // True when the resolved display is the active privacy-isolated virtual
  // monitor (e.g. usbmmidd DISPLAY25 owned by privacy_display_off) so Step 1
  // can dynamically switch supported modes while RestoreLocked() stays safe
  // after privacy ends and the isolated monitor is unplugged.
  bool is_privacy_isolated = false;
};

struct AdaptiveVirtualDriverStatus {
  bool has_admin_privileges = false;
  bool package_available = false;
  bool driver_installed = false;
  int plugged_monitors = 0;
};

struct AdaptiveVirtualProvisionOutput {
  std::string display_label;
  std::string device_name;
  int applied_width = 0;
  int applied_height = 0;
  std::shared_ptr<void> ownership_token;
};

struct AdaptiveDisplayBackend {
  std::function<bool()> is_user_desktop_active;
  std::function<bool()> is_privacy_display_active;
  // Optional: distinguishes privacy output transitioning (plugging/restoring)
  // from steady-state isolated mode so callers can defer and re-run as soon as
  // isolation settles.
  std::function<bool()> is_privacy_display_transitioning;
  std::function<bool(int display_slot, const std::string& display_key,
                     AdaptivePhysicalTarget* out)>
      resolve_physical_target;
  std::function<bool(const std::string& device_name,
                     const std::string& display_key, int width, int height,
                     std::string* error)>
      apply_physical_mode;
  std::function<AdaptiveVirtualDriverStatus()> query_virtual_driver_status;
  std::function<bool(int width, int height, bool allow_driver_install,
                     AdaptiveVirtualProvisionOutput* out, std::string* error)>
      provision_virtual_display;
  std::function<bool(const std::string& device_name, int width, int height,
                     int* applied_width, int* applied_height,
                     std::string* error)>
      resize_virtual_display;
  // Optional zero-unplug driver mode-table hot-update (e.g. CrossDeckVda
  // IOCTL_UPDATE_VIRTUAL_DISPLAY_MODES via IddCxMonitorUpdateModes2) invoked
  // before falling back to unplug+replug when resize_virtual_display cannot
  // find a brand-new custom mode in the active mode table.
  std::function<bool(const std::shared_ptr<void>& ownership_token,
                     const std::string& device_name, int width, int height,
                     int refresh_hz, int* applied_width, int* applied_height,
                     std::string* error)>
      update_virtual_display_modes;
  // Releases only the virtual display identified by |ownership_token|. Sets
  // *deferred = true if another owner (e.g. privacy) sits above it in LIFO
  // stack order and must be unplugged first.
  std::function<bool(const std::shared_ptr<void>& ownership_token,
                     bool* deferred, std::string* error)>
      release_virtual_display;
  // Optional capture-binding hooks for switching primary capture output onto
  // the provisioned virtual display and cleanly unbinding before unplug.
  std::function<bool(const std::string& display_label, int display_slot)>
      bind_virtual_capture;
  std::function<void()> unbind_virtual_capture;
};

// Safe, reversible, idempotent coordinator for matching a remote controller's
// resolution on Windows:
//   1. Prefers dynamic (non-persistent) mode switching on the target physical
//      display if the requested mode is natively supported.
//   2. Falls back to an independently owned usbmmidd virtual display when the
//      physical display does not support the mode and virtual fallback is
//      allowed, cleanly tracking ownership separately from headless/privacy
//      virtual displays.
//   3. Guarantees idempotent restoration on Restore() and destruction, and
//      gracefully degrades with structured status/reason on missing privileges,
//      missing driver, active privacy isolation, or mode failure.
class AdaptiveDisplayMatcher {
 public:
  static constexpr int kMinDimension = 320;
  static constexpr int kMaxDimension = 16384;

  explicit AdaptiveDisplayMatcher(AdaptiveDisplayBackend backend = {})
      : backend_(std::move(backend)) {}

  ~AdaptiveDisplayMatcher() {
    try {
      Restore();
    } catch (...) {
    }
  }

  AdaptiveDisplayMatcher(const AdaptiveDisplayMatcher&) = delete;
  AdaptiveDisplayMatcher& operator=(const AdaptiveDisplayMatcher&) = delete;

  void SetCaptureHooks(
      std::function<bool(const std::string& display_label, int display_slot)>
          bind_virtual_capture,
      std::function<void()> unbind_virtual_capture) {
    std::lock_guard<std::mutex> lock(mutex_);
    backend_.bind_virtual_capture = std::move(bind_virtual_capture);
    backend_.unbind_virtual_capture = std::move(unbind_virtual_capture);
  }

  AdaptiveMatchMode Mode() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return mode_;
  }

  bool HasPendingRestore() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return mode_ != AdaptiveMatchMode::kInactive ||
           pending_virtual_release_ != nullptr;
  }

  std::string ActiveVirtualDisplayLabel() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return mode_ == AdaptiveMatchMode::kVirtualDisplay ? virtual_display_label_
                                                       : std::string{};
  }

  AdaptiveMatchResult Match(const AdaptiveMatchRequest& request) {
    std::lock_guard<std::mutex> lock(mutex_);
    AdaptiveMatchResult result;
    result.active_mode = mode_;
    if (mode_ == AdaptiveMatchMode::kVirtualDisplay) {
      result.virtual_display_label = virtual_display_label_;
    }

    if (request.target_width < kMinDimension ||
        request.target_height < kMinDimension ||
        request.target_width > kMaxDimension ||
        request.target_height > kMaxDimension || request.display_slot < 0) {
      result.status = AdaptiveMatchStatus::kInvalidRequest;
      result.reason = "invalid_target_resolution";
      return result;
    }

    if (backend_.is_user_desktop_active &&
        !backend_.is_user_desktop_active()) {
      result.status = AdaptiveMatchStatus::kDesktopUnavailable;
      result.reason = "user_desktop_inactive";
      return result;
    }

    const bool privacy_transitioning =
        backend_.is_privacy_display_transitioning &&
        backend_.is_privacy_display_transitioning();
    if (privacy_transitioning) {
      result.status = AdaptiveMatchStatus::kBlockedByPrivacy;
      result.active_mode = mode_;
      result.reason = "privacy_display_transitioning";
      return result;
    }

    const bool privacy_active =
        backend_.is_privacy_display_active &&
        backend_.is_privacy_display_active();

    // Drain any deferred release from an earlier privacy overlap before making
    // new topology changes when privacy is no longer active. While privacy is
    // active we still allow Step 1 dynamic mode matching on the isolated
    // display without touching the usbmmidd plug/unplug stack.
    if (pending_virtual_release_ && !privacy_active) {
      auto drained = DrainPendingVirtualReleaseLocked();
      if (!drained.restored) {
        result.status = drained.deferred
                            ? AdaptiveMatchStatus::kBlockedByPrivacy
                            : AdaptiveMatchStatus::kVirtualProvisionFailed;
        result.reason = drained.reason.empty() ? "pending_virtual_release"
                                               : drained.reason;
        return result;
      }
    }

    // Fast path: active virtual display already satisfies this request.
    if (!privacy_active && mode_ == AdaptiveMatchMode::kVirtualDisplay &&
        virtual_display_slot_ == request.display_slot &&
        virtual_applied_width_ == request.target_width &&
        virtual_applied_height_ == request.target_height) {
      result.status = AdaptiveMatchStatus::kAlreadyMatched;
      result.active_mode = AdaptiveMatchMode::kVirtualDisplay;
      result.applied_width = virtual_applied_width_;
      result.applied_height = virtual_applied_height_;
      result.virtual_display_label = virtual_display_label_;
      return result;
    }

    // If we previously switched a display and the controller now requests its
    // original native resolution, restore cleanly to inactive. Avoid trying to
    // restore a physical monitor that is hidden while privacy isolation is on.
    if (mode_ == AdaptiveMatchMode::kPhysicalSwitched &&
        (!privacy_active || saved_physical_was_privacy_isolated_) &&
        saved_original_width_ == request.target_width &&
        saved_original_height_ == request.target_height &&
        (request.target_display_key.empty() ||
         request.target_display_key == saved_physical_key_)) {
      auto restored = RestoreLocked();
      if (restored.restored) {
        result.status = AdaptiveMatchStatus::kAlreadyMatched;
        result.active_mode = AdaptiveMatchMode::kInactive;
        result.applied_width = request.target_width;
        result.applied_height = request.target_height;
        result.virtual_display_label.clear();
        return result;
      }
    }

    // Step 1: Probe target physical display and try native dynamic mode switch.
    AdaptivePhysicalTarget physical;
    const bool has_physical =
        backend_.resolve_physical_target &&
        backend_.resolve_physical_target(request.display_slot,
                                         request.target_display_key, &physical) &&
        !physical.device_name.empty() && !physical.display_key.empty();

    if (has_physical) {
      const bool physical_already_at_target =
          physical.current_width == request.target_width &&
          physical.current_height == request.target_height;
      const bool physical_supports_target =
          physical_already_at_target ||
          std::any_of(physical.supported_modes.begin(),
                      physical.supported_modes.end(),
                      [&](const std::pair<int, int>& m) {
                        return m.first == request.target_width &&
                               m.second == request.target_height;
                      });

      if (physical_supports_target) {
        if (mode_ == AdaptiveMatchMode::kVirtualDisplay) {
          auto restored = RestoreLocked();
          if (!restored.restored) {
            result.status = restored.deferred
                                ? AdaptiveMatchStatus::kBlockedByPrivacy
                                : AdaptiveMatchStatus::kVirtualProvisionFailed;
            result.active_mode = mode_;
            result.virtual_display_label = virtual_display_label_;
            result.reason = restored.reason.empty() ? "virtual_restore_failed"
                                                    : restored.reason;
            return result;
          }
        }

        if (physical_already_at_target &&
            mode_ != AdaptiveMatchMode::kPhysicalSwitched) {
          result.status = AdaptiveMatchStatus::kAlreadyMatched;
          result.active_mode = AdaptiveMatchMode::kInactive;
          result.applied_width = physical.current_width;
          result.applied_height = physical.current_height;
          result.virtual_display_label.clear();
          return result;
        }

        if (physical_already_at_target &&
            mode_ == AdaptiveMatchMode::kPhysicalSwitched &&
            saved_physical_key_ == physical.display_key) {
          result.status = AdaptiveMatchStatus::kAlreadyMatched;
          result.active_mode = AdaptiveMatchMode::kPhysicalSwitched;
          result.applied_width = physical.current_width;
          result.applied_height = physical.current_height;
          result.virtual_display_label.clear();
          return result;
        }

        // Switching a different physical display? Restore the first one first
        // so we never abandon an un-restored baseline.
        if (mode_ == AdaptiveMatchMode::kPhysicalSwitched &&
            saved_physical_key_ != physical.display_key) {
          auto restored = RestoreLocked();
          if (!restored.restored) {
            result.status = AdaptiveMatchStatus::kPhysicalSwitchFailed;
            result.active_mode = mode_;
            result.reason = restored.reason.empty()
                                ? "previous_physical_restore_failed"
                                : restored.reason;
            return result;
          }
        }

        const bool preserving_existing_baseline =
            mode_ == AdaptiveMatchMode::kPhysicalSwitched &&
            saved_physical_key_ == physical.display_key &&
            static_cast<bool>(saved_physical_restore_);

        std::function<bool()> captured_restore;
        if (!preserving_existing_baseline) {
          captured_restore = physical.capture_restore_fn;
          if (!captured_restore) {
            result.status = AdaptiveMatchStatus::kPhysicalSwitchFailed;
            result.active_mode = mode_;
            result.reason = "physical_restore_capture_failed";
            return result;
          }
        }

        std::string apply_error;
        const bool switched =
            backend_.apply_physical_mode &&
            backend_.apply_physical_mode(physical.device_name,
                                         physical.display_key,
                                         request.target_width,
                                         request.target_height, &apply_error);
        if (switched) {
          if (!preserving_existing_baseline) {
            saved_physical_key_ = physical.display_key;
            saved_original_width_ = physical.current_width;
            saved_original_height_ = physical.current_height;
            saved_physical_was_privacy_isolated_ =
                privacy_active || physical.is_privacy_isolated;
            saved_physical_restore_ = std::move(captured_restore);
          }
          mode_ = AdaptiveMatchMode::kPhysicalSwitched;
          result.status = AdaptiveMatchStatus::kMatchedPhysical;
          result.active_mode = AdaptiveMatchMode::kPhysicalSwitched;
          result.applied_width = request.target_width;
          result.applied_height = request.target_height;
          result.virtual_display_label.clear();
          return result;
        }

        if (!request.allow_virtual_display) {
          result.status = AdaptiveMatchStatus::kPhysicalSwitchFailed;
          result.active_mode = mode_;
          result.reason =
              apply_error.empty() ? "physical_mode_switch_failed" : apply_error;
          return result;
        }
        // Physical switch failed; fall through to optional virtual display.
      } else if (!request.allow_virtual_display) {
        result.status = AdaptiveMatchStatus::kPhysicalUnsupported;
        result.active_mode = mode_;
        result.applied_width = physical.current_width;
        result.applied_height = physical.current_height;
        result.reason = "physical_mode_unsupported";
        return result;
      }
    } else if (!request.allow_virtual_display) {
      if (privacy_active) {
        result.status = AdaptiveMatchStatus::kBlockedByPrivacy;
        result.active_mode = mode_;
        result.reason = "privacy_display_active";
        return result;
      }
      result.status = AdaptiveMatchStatus::kInvalidRequest;
      result.active_mode = mode_;
      result.reason = "target_display_unavailable";
      return result;
    }

    // Step 2: On-demand usbmmidd virtual display with independent ownership.
    // Never plug or unplug another usbmmidd monitor while privacy isolation
    // owns the single isolated display and LIFO driver stack.
    if (privacy_active) {
      result.status = AdaptiveMatchStatus::kBlockedByPrivacy;
      result.active_mode = mode_;
      result.reason = "privacy_display_active";
      return result;
    }
    const int virtual_w = request.target_width & ~1;
    const int virtual_h = request.target_height & ~1;
    if (virtual_w < kMinDimension || virtual_h < kMinDimension) {
      result.status = AdaptiveMatchStatus::kInvalidRequest;
      result.active_mode = mode_;
      result.reason = "invalid_virtual_resolution";
      return result;
    }

    // Try resizing our existing owned virtual display in place first:
    //   1. Fast path: apply directly when mode already exists in active table.
    //   2. Zero-unplug hot-update: refresh driver mode table via
    //      IOCTL_UPDATE_VIRTUAL_DISPLAY_MODES (IddCxMonitorUpdateModes2) and
    //      apply without flickering or desktop window reshuffling.
    if (mode_ == AdaptiveMatchMode::kVirtualDisplay &&
        virtual_display_slot_ == request.display_slot &&
        !virtual_device_name_.empty() &&
        (backend_.resize_virtual_display ||
         backend_.update_virtual_display_modes)) {
      int resized_w = 0;
      int resized_h = 0;
      std::string resize_err;
      if (backend_.resize_virtual_display &&
          backend_.resize_virtual_display(virtual_device_name_, virtual_w,
                                          virtual_h, &resized_w, &resized_h,
                                          &resize_err) &&
          resized_w == virtual_w && resized_h == virtual_h) {
        virtual_applied_width_ = resized_w;
        virtual_applied_height_ = resized_h;
        result.status = AdaptiveMatchStatus::kMatchedVirtual;
        result.active_mode = AdaptiveMatchMode::kVirtualDisplay;
        result.applied_width = resized_w;
        result.applied_height = resized_h;
        result.virtual_display_label = virtual_display_label_;
        return result;
      }
      if (backend_.update_virtual_display_modes && virtual_ownership_) {
        std::string update_err;
        if (backend_.update_virtual_display_modes(
                virtual_ownership_, virtual_device_name_, virtual_w, virtual_h,
                60, &resized_w, &resized_h, &update_err) &&
            resized_w == virtual_w && resized_h == virtual_h) {
          virtual_applied_width_ = resized_w;
          virtual_applied_height_ = resized_h;
          result.status = AdaptiveMatchStatus::kMatchedVirtual;
          result.active_mode = AdaptiveMatchMode::kVirtualDisplay;
          result.applied_width = resized_w;
          result.applied_height = resized_h;
          result.virtual_display_label = virtual_display_label_;
          return result;
        }
      }
      // Existing virtual connector could not expose the new custom mode in
      // place; release cleanly before provisioning a fresh connector.
      auto restored = RestoreLocked();
      if (!restored.restored) {
        result.status = restored.deferred
                            ? AdaptiveMatchStatus::kBlockedByPrivacy
                            : AdaptiveMatchStatus::kVirtualProvisionFailed;
        result.active_mode = mode_;
        result.virtual_display_label = virtual_display_label_;
        result.reason = restored.reason.empty() ? "virtual_restore_failed"
                                                : restored.reason;
        return result;
      }
    }

    // Any active virtual display that did not short-circuit via in-place resize
    // (for example switching to a different display slot or missing a resize
    // callback) must be released cleanly before provisioning a new virtual
    // display; otherwise overwriting virtual_ownership_ destroys a reused VDA
    // lease immediately or leaks a ghost usbmmidd connector.
    if (mode_ == AdaptiveMatchMode::kVirtualDisplay) {
      auto restored = RestoreLocked();
      if (!restored.restored) {
        result.status = restored.deferred
                            ? AdaptiveMatchStatus::kBlockedByPrivacy
                            : AdaptiveMatchStatus::kVirtualProvisionFailed;
        result.active_mode = mode_;
        result.virtual_display_label = virtual_display_label_;
        result.reason = restored.reason.empty() ? "virtual_restore_failed"
                                                : restored.reason;
        return result;
      }
    }

    // If a physical mode switch was active, restore physical first so the
    // physical screen returns to native resolution while virtual takes over.
    if (mode_ == AdaptiveMatchMode::kPhysicalSwitched) {
      auto restored = RestoreLocked();
      if (!restored.restored) {
        result.status = AdaptiveMatchStatus::kPhysicalSwitchFailed;
        result.active_mode = mode_;
        result.reason = restored.reason.empty()
                            ? "previous_physical_restore_failed"
                            : restored.reason;
        return result;
      }
    }

    if (!backend_.query_virtual_driver_status ||
        !backend_.provision_virtual_display ||
        !backend_.release_virtual_display) {
      result.status = AdaptiveMatchStatus::kDriverUnavailable;
      result.active_mode = mode_;
      result.reason = "virtual_display_backend_unavailable";
      return result;
    }

    const auto driver = backend_.query_virtual_driver_status();
    if (!driver.has_admin_privileges) {
      result.status = AdaptiveMatchStatus::kRequiresElevation;
      result.active_mode = mode_;
      result.reason = "elevation_required";
      return result;
    }
    if (!driver.package_available) {
      result.status = AdaptiveMatchStatus::kDriverUnavailable;
      result.active_mode = mode_;
      result.reason = "usbmmidd_package_missing";
      return result;
    }
    if (!driver.driver_installed && !request.allow_driver_install) {
      result.status = AdaptiveMatchStatus::kDriverUnavailable;
      result.active_mode = mode_;
      result.reason = "usbmmidd_driver_not_installed";
      return result;
    }

    AdaptiveVirtualProvisionOutput provisioned;
    std::string provision_error;
    if (!backend_.provision_virtual_display(
            virtual_w, virtual_h, request.allow_driver_install, &provisioned,
            &provision_error) ||
        provisioned.display_label.empty() || !provisioned.ownership_token) {
      result.status = AdaptiveMatchStatus::kVirtualProvisionFailed;
      result.active_mode = mode_;
      result.reason = provision_error.empty() ? "virtual_provision_failed"
                                              : provision_error;
      return result;
    }

    if (backend_.bind_virtual_capture &&
        !backend_.bind_virtual_capture(provisioned.display_label,
                                       request.display_slot)) {
      bool deferred = false;
      std::string release_err;
      if (!backend_.release_virtual_display(provisioned.ownership_token,
                                            &deferred, &release_err)) {
        pending_virtual_release_ = std::move(provisioned.ownership_token);
      }
      result.status = AdaptiveMatchStatus::kVirtualProvisionFailed;
      result.active_mode = mode_;
      result.reason = "capture_bind_failed";
      return result;
    }

    mode_ = AdaptiveMatchMode::kVirtualDisplay;
    virtual_display_label_ = std::move(provisioned.display_label);
    virtual_device_name_ = std::move(provisioned.device_name);
    virtual_applied_width_ = provisioned.applied_width;
    virtual_applied_height_ = provisioned.applied_height;
    virtual_display_slot_ = request.display_slot;
    virtual_ownership_ = std::move(provisioned.ownership_token);
    virtual_capture_unbound_ = false;

    result.status = AdaptiveMatchStatus::kMatchedVirtual;
    result.active_mode = AdaptiveMatchMode::kVirtualDisplay;
    result.applied_width = virtual_applied_width_;
    result.applied_height = virtual_applied_height_;
    result.virtual_display_label = virtual_display_label_;
    return result;
  }

  AdaptiveRestoreResult Restore() {
    std::lock_guard<std::mutex> lock(mutex_);
    return RestoreLocked();
  }

 private:
  AdaptiveRestoreResult DrainPendingVirtualReleaseLocked() {
    if (!pending_virtual_release_) return {true, false, ""};
    if (backend_.is_privacy_display_transitioning &&
        backend_.is_privacy_display_transitioning()) {
      return {false, true, "privacy_display_transitioning"};
    }
    if (backend_.is_privacy_display_active &&
        backend_.is_privacy_display_active()) {
      return {false, true, "privacy_display_active"};
    }
    if (!backend_.release_virtual_display) {
      pending_virtual_release_.reset();
      return {true, false, ""};
    }
    bool deferred = false;
    std::string error;
    if (backend_.release_virtual_display(pending_virtual_release_, &deferred,
                                         &error)) {
      pending_virtual_release_.reset();
      return {true, false, ""};
    }
    return {false, deferred,
            error.empty() ? "virtual_display_release_failed" : error};
  }

  AdaptiveRestoreResult RestoreLocked() {
    if (mode_ == AdaptiveMatchMode::kInactive) {
      return DrainPendingVirtualReleaseLocked();
    }

    if (mode_ == AdaptiveMatchMode::kPhysicalSwitched) {
      if (saved_physical_was_privacy_isolated_ &&
          backend_.is_privacy_display_active &&
          !backend_.is_privacy_display_active()) {
        // Privacy isolation has already ended and unplugged the isolated
        // virtual display while restoring physical topology. No user desktop
        // Win32 call is needed, so clear stale state even while locked.
        saved_physical_restore_ = nullptr;
        saved_physical_key_.clear();
        saved_original_width_ = 0;
        saved_original_height_ = 0;
        saved_physical_was_privacy_isolated_ = false;
        mode_ = AdaptiveMatchMode::kInactive;
        return DrainPendingVirtualReleaseLocked();
      }
      if (saved_physical_was_privacy_isolated_ &&
          backend_.is_privacy_display_transitioning &&
          backend_.is_privacy_display_transitioning()) {
        // Privacy isolation is currently tearing down or switching display
        // topology; defer instead of racing display mode calls with unplug.
        return {false, true, "privacy_display_transitioning"};
      }
      if (backend_.is_user_desktop_active &&
          !backend_.is_user_desktop_active()) {
        return {false, true, "user_desktop_inactive"};
      }
      bool ok = !saved_physical_restore_ || saved_physical_restore_();
      if (!ok && saved_physical_was_privacy_isolated_ &&
          backend_.is_privacy_display_active &&
          !backend_.is_privacy_display_active()) {
        // Privacy mode ended concurrently with the restore attempt.
        ok = true;
      }
      if (!ok) {
        return {false, false, "physical_restore_failed"};
      }
      saved_physical_restore_ = nullptr;
      saved_physical_key_.clear();
      saved_original_width_ = 0;
      saved_original_height_ = 0;
      saved_physical_was_privacy_isolated_ = false;
      mode_ = AdaptiveMatchMode::kInactive;
      return DrainPendingVirtualReleaseLocked();
    }

    // mode_ == AdaptiveMatchMode::kVirtualDisplay
    if (backend_.is_privacy_display_transitioning &&
        backend_.is_privacy_display_transitioning()) {
      return {false, true, "privacy_display_transitioning"};
    }
    if (backend_.is_privacy_display_active &&
        backend_.is_privacy_display_active()) {
      return {false, true, "privacy_display_active"};
    }

    // Unbind capture before unplugging so DXGI/WGC cleanly returns to physical.
    if (!virtual_capture_unbound_ && backend_.unbind_virtual_capture) {
      backend_.unbind_virtual_capture();
      virtual_capture_unbound_ = true;
    }

    bool deferred = false;
    std::string error;
    bool released = true;
    if (virtual_ownership_ && backend_.release_virtual_display) {
      released = backend_.release_virtual_display(virtual_ownership_, &deferred,
                                                  &error);
    }

    if (released) {
      virtual_ownership_.reset();
      virtual_display_label_.clear();
      virtual_device_name_.clear();
      virtual_applied_width_ = 0;
      virtual_applied_height_ = 0;
      virtual_display_slot_ = -1;
      virtual_capture_unbound_ = false;
      mode_ = AdaptiveMatchMode::kInactive;
      return DrainPendingVirtualReleaseLocked();
    }

    // Release was deferred (e.g. another owner plugged on top of ours) or
    // failed transiently. Retain the ownership token without touching other
    // displays so the next Restore() retries safely.
    pending_virtual_release_ = std::move(virtual_ownership_);
    virtual_display_label_.clear();
    virtual_device_name_.clear();
    virtual_applied_width_ = 0;
    virtual_applied_height_ = 0;
    virtual_display_slot_ = -1;
    virtual_capture_unbound_ = false;
    mode_ = AdaptiveMatchMode::kInactive;
    return {false, deferred,
            error.empty() ? "virtual_display_release_failed" : error};
  }

  mutable std::mutex mutex_;
  AdaptiveDisplayBackend backend_;
  AdaptiveMatchMode mode_ = AdaptiveMatchMode::kInactive;

  // Physical restoration state (non-persistent baseline).
  std::string saved_physical_key_;
  int saved_original_width_ = 0;
  int saved_original_height_ = 0;
  bool saved_physical_was_privacy_isolated_ = false;
  std::function<bool()> saved_physical_restore_;

  // Virtual display ownership state (strictly isolated from headless/privacy).
  std::string virtual_display_label_;
  std::string virtual_device_name_;
  int virtual_applied_width_ = 0;
  int virtual_applied_height_ = 0;
  int virtual_display_slot_ = -1;
  std::shared_ptr<void> virtual_ownership_;
  bool virtual_capture_unbound_ = false;
  std::shared_ptr<void> pending_virtual_release_;
};

#ifdef _WIN32
class ScreenCapturer;
// Creates the production Windows backend backed by display_resolution_win.h,
// usbmmidd_virtual_display.h, and privacy_display_off.h.
// |capturer_provider| optionally supplies the active ScreenCapturer* so
// virtual displays bind/unbind capture automatically without dangling pointers.
AdaptiveDisplayBackend MakeWindowsAdaptiveDisplayBackend(
    std::function<ScreenCapturer*()> capturer_provider = {});
#endif

}  // namespace crossdesk

#endif  // CROSSDESK_ADAPTIVE_DISPLAY_MATCHER_H_
