/*
 * Copyright (c) 2026 CrossDeck. All Rights Reserved.
 */

#ifndef _PRIVACY_UIACCESS_POLICY_H_
#define _PRIVACY_UIACCESS_POLICY_H_

#include <algorithm>
#include <cstdint>
#include <cwctype>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace crossdesk {

// Win10/11 Z-band IDs used by Windows privacy overlay tiers.
inline constexpr uint32_t kPrivacyBandDesktop = 1;        // ZBID_DESKTOP
inline constexpr uint32_t kPrivacyBandUiAccess = 2;       // ZBID_UIACCESS
inline constexpr uint32_t kPrivacyBandImmersiveIhm = 3;   // ZBID_IMMERSIVE_IHM
inline constexpr uint32_t kPrivacyBandAboveLockUx = 18;   // ZBID_ABOVELOCK_UX

enum class PrivacyOverlayTier : uint32_t {
  none = 0,
  uiaccess_zbid2 = 1,
  local_topmost = 2,
};

inline const char* PrivacyOverlayTierName(PrivacyOverlayTier tier) {
  switch (tier) {
    case PrivacyOverlayTier::uiaccess_zbid2:
      return "uiaccess_zbid2";
    case PrivacyOverlayTier::local_topmost:
      return "local_topmost";
    case PrivacyOverlayTier::none:
    default:
      return "none";
  }
}

inline uint32_t ExpectedWindowBandForTier(PrivacyOverlayTier tier) {
  switch (tier) {
    case PrivacyOverlayTier::uiaccess_zbid2:
      return kPrivacyBandUiAccess;
    case PrivacyOverlayTier::local_topmost:
      return kPrivacyBandDesktop;
    case PrivacyOverlayTier::none:
    default:
      return 0;
  }
}

struct PrivacyTierCapabilities {
  bool uiaccess_available = false;
  std::string uiaccess_reason;
  bool local_topmost_available = false;
  std::string local_topmost_reason;
};

struct PrivacyTierSelection {
  PrivacyOverlayTier tier = PrivacyOverlayTier::none;
  bool supported = false;
  std::string reason;
};

// Software overlay priority (strictly injection-free):
//   1. Service-launched TokenUIAccess=1 overlay (ZBID_UIACCESS=2)
//   2. Clean in-process topmost WDA_EXCLUDEFROMCAPTURE overlay (portable /
//      no-service fallback; never copies or injects external processes)
// Never reports supported when both tiers are unavailable.
inline PrivacyTierSelection SelectPrivacyOverlayTier(
    const PrivacyTierCapabilities& caps) {
  if (caps.uiaccess_available) {
    return {PrivacyOverlayTier::uiaccess_zbid2, true,
            "UIAccess privacy screen available (ZBID_UIACCESS)"};
  }
  if (caps.local_topmost_available) {
    return {PrivacyOverlayTier::local_topmost, true,
            "Local topmost privacy screen available (injection-free fallback)"};
  }
  std::string combined = "Privacy overlay unavailable";
  if (!caps.uiaccess_reason.empty()) {
    combined += " (UIAccess: " + caps.uiaccess_reason + ")";
  }
  if (!caps.local_topmost_reason.empty()) {
    combined += " (local fallback: " + caps.local_topmost_reason + ")";
  }
  combined += "; install CrossDeck Service or use display-off privacy mode";
  return {PrivacyOverlayTier::none, false, combined};
}

// Runtime activation state machine for software overlay tiers.
struct PrivacyTierActivationOutcome {
  PrivacyOverlayTier active_tier = PrivacyOverlayTier::none;
  bool fell_back = false;
  std::string uiaccess_error;
  std::string final_error;
};

template <typename TryUiAccessFn, typename TryLocalTopmostFn>
inline PrivacyTierActivationOutcome ActivatePrivacyOverlayWithFallback(
    TryUiAccessFn&& try_uiaccess, TryLocalTopmostFn&& try_local_topmost) {
  PrivacyTierActivationOutcome outcome;
  if (try_uiaccess(outcome.uiaccess_error)) {
    outcome.active_tier = PrivacyOverlayTier::uiaccess_zbid2;
    return outcome;
  }
  std::string fallback_error;
  if (try_local_topmost(fallback_error)) {
    outcome.active_tier = PrivacyOverlayTier::local_topmost;
    outcome.fell_back = true;
    return outcome;
  }
  outcome.active_tier = PrivacyOverlayTier::none;
  if (!outcome.uiaccess_error.empty() && !fallback_error.empty()) {
    outcome.final_error = "UIAccess overlay failed (" + outcome.uiaccess_error +
                          "); local topmost fallback failed (" +
                          fallback_error + ")";
  } else if (!fallback_error.empty()) {
    outcome.final_error = fallback_error;
  } else if (!outcome.uiaccess_error.empty()) {
    outcome.final_error = outcome.uiaccess_error;
  } else {
    outcome.final_error = "Unable to activate software privacy overlay";
  }
  return outcome;
}

// Lightweight rectangle for platform-neutral overlap & suppression decisions.
struct PrivacyRect {
  int32_t left = 0;
  int32_t top = 0;
  int32_t right = 0;
  int32_t bottom = 0;

  bool Empty() const { return right <= left || bottom <= top; }
};

inline bool RectsIntersect(const PrivacyRect& a, const PrivacyRect& b) {
  if (a.Empty() || b.Empty()) return false;
  return a.left < b.right && a.right > b.left && a.top < b.bottom &&
         a.bottom > b.top;
}

struct WindowOverlayCandidate {
  bool is_own_window = false;
  bool is_visible = false;
  bool is_cloaked = false;
  bool is_topmost = false;
  // 0 means GetWindowBand was unavailable or failed for this HWND.
  uint32_t window_band = 0;
  uint32_t cover_band = kPrivacyBandUiAccess;
  PrivacyRect window_rect{};
};

struct OverlaySuppressionDecision {
  bool should_suppress = false;
  // Indices into cover_rects that overlap the foreign window.
  std::vector<size_t> affected_cover_indices;
  // True if placing the foreign window behind our cover with SWP_ASYNCWINDOWPOS
  // is permitted as secondary reinforcement when raising our cover alone leaves
  // it obscured. Never hides, closes, moves, or activates the foreign window.
  bool allow_async_demote_behind_cover = false;
};

// Generic, vendor-neutral same-band/topmost overlap suppression decision.
// Lower bands (e.g. ZBID_DESKTOP(1), ZBID_IMMERSIVE_IHM(3), ZBID_ABOVELOCK_UX(18))
// are already strictly beneath ZBID_UIACCESS(2) in DWM composition and need no
// Z-order churn. Same-band UIAccess windows (e.g. third-party IME candidate
// boxes / accessibility popups) or unknown-band WS_EX_TOPMOST windows that
// overlap any cover trigger a throttled cover raise (and optional async demote).
inline OverlaySuppressionDecision EvaluateOverlaySuppression(
    const WindowOverlayCandidate& candidate,
    const std::vector<PrivacyRect>& cover_rects) {
  OverlaySuppressionDecision decision;
  if (candidate.is_own_window || !candidate.is_visible ||
      candidate.is_cloaked || candidate.window_rect.Empty() ||
      cover_rects.empty()) {
    return decision;
  }

  const bool same_band_threat =
      candidate.window_band != 0 &&
      candidate.window_band == candidate.cover_band;
  const bool unknown_band_topmost_threat =
      candidate.window_band == 0 && candidate.is_topmost;
  if (!same_band_threat && !unknown_band_topmost_threat) {
    return decision;
  }

  for (size_t i = 0; i < cover_rects.size(); ++i) {
    if (RectsIntersect(candidate.window_rect, cover_rects[i])) {
      decision.affected_cover_indices.push_back(i);
    }
  }
  if (decision.affected_cover_indices.empty()) {
    return decision;
  }

  decision.should_suppress = true;
  decision.allow_async_demote_behind_cover =
      same_band_threat || candidate.is_topmost;
  return decision;
}

// Coalescing 8-16 ms throttle for WinEventHook-driven Z-order restoration so
// rapid caret/candidate movement cannot cause CPU spin while preserving <1-frame
// suppression latency and never dropping the trailing event.
class UiAccessZOrderThrottle {
 public:
  static constexpr uint64_t kDefaultMinIntervalMs = 12;

  explicit UiAccessZOrderThrottle(
      uint64_t min_interval_ms = kDefaultMinIntervalMs)
      : min_interval_ms_((std::max)(uint64_t{1}, min_interval_ms)) {}

  struct RequestResult {
    bool run_now = false;
    bool arm_timer = false;
    uint32_t timer_delay_ms = 0;
  };

  RequestResult OnSuppressionEvent(uint64_t now_ms, uint64_t cover_mask) {
    if (cover_mask == 0) return {};
    pending_mask_ |= cover_mask;
    if (!has_raised_ || now_ms < last_raise_ms_ ||
        now_ms - last_raise_ms_ >= min_interval_ms_) {
      last_raise_ms_ = now_ms;
      has_raised_ = true;
      timer_armed_ = false;
      return {true, false, 0};
    }
    const uint64_t elapsed = now_ms - last_raise_ms_;
    const uint64_t remaining =
        elapsed < min_interval_ms_ ? (min_interval_ms_ - elapsed) : 1;
    if (!timer_armed_) {
      timer_armed_ = true;
      return {false, true, static_cast<uint32_t>(remaining)};
    }
    return {false, false, 0};
  }

  bool OnTimerFired(uint64_t now_ms) {
    timer_armed_ = false;
    if (pending_mask_ == 0) return false;
    last_raise_ms_ = now_ms;
    has_raised_ = true;
    return true;
  }

  uint64_t ConsumePendingMask() {
    const uint64_t mask = pending_mask_;
    pending_mask_ = 0;
    return mask;
  }

  void Reset() {
    has_raised_ = false;
    timer_armed_ = false;
    last_raise_ms_ = 0;
    pending_mask_ = 0;
  }

  bool timer_armed() const { return timer_armed_; }
  uint64_t pending_mask() const { return pending_mask_; }

 private:
  uint64_t min_interval_ms_ = kDefaultMinIntervalMs;
  bool has_raised_ = false;
  bool timer_armed_ = false;
  uint64_t last_raise_ms_ = 0;
  uint64_t pending_mask_ = 0;
};

// Helper binary path anti-hijack validation (same canonical directory as service).
struct HelperPathValidationResult {
  bool ok = false;
  std::string error;
  std::wstring resolved_path;
};

namespace privacy_path_detail {

inline bool WideEqualsIgnoreCase(std::wstring_view a, std::wstring_view b) {
  if (a.size() != b.size()) return false;
  for (size_t i = 0; i < a.size(); ++i) {
    if (std::towlower(a[i]) != std::towlower(b[i])) return false;
  }
  return true;
}

inline bool WidePathEquals(std::wstring_view a, std::wstring_view b) {
#ifdef _WIN32
  return WideEqualsIgnoreCase(a, b);
#else
  return a == b;
#endif
}

inline bool IsUncOrNetworkPath(std::wstring_view raw) {
  if (raw.size() < 2) return false;
  const bool starts_double_sep =
      (raw[0] == L'\\' && raw[1] == L'\\') ||
      (raw[0] == L'/' && raw[1] == L'/');
  if (!starts_double_sep) return false;
  // Allow Win32 extended-length local drive paths: \\?\C:\...
  if (raw.size() >= 7 && raw[0] == L'\\' && raw[1] == L'\\' &&
      raw[2] == L'?' && raw[3] == L'\\' && std::iswalpha(raw[4]) &&
      raw[5] == L':' && raw[6] == L'\\') {
    return false;
  }
  return true;
}

inline bool HasParentTraversalComponent(const std::filesystem::path& path) {
  for (const auto& part : path) {
    if (part == L"..") return true;
  }
  return false;
}

}  // namespace privacy_path_detail

inline HelperPathValidationResult ValidateSiblingHelperPath(
    const std::filesystem::path& service_executable_path,
    std::wstring_view expected_helper_filename =
        L"crossdeck_session_helper.exe") {
  using namespace privacy_path_detail;
  HelperPathValidationResult result;

  if (service_executable_path.empty()) {
    result.error = "service_executable_path_empty";
    return result;
  }
  const std::wstring raw_service = service_executable_path.wstring();
  if (IsUncOrNetworkPath(raw_service)) {
    result.error = "service_path_unc_rejected";
    return result;
  }
  if (!service_executable_path.is_absolute()) {
    result.error = "service_path_not_absolute";
    return result;
  }
  if (HasParentTraversalComponent(service_executable_path)) {
    result.error = "service_path_traversal_rejected";
    return result;
  }
  if (expected_helper_filename.empty() ||
      expected_helper_filename.find(L'\\') != std::wstring_view::npos ||
      expected_helper_filename.find(L'/') != std::wstring_view::npos ||
      expected_helper_filename == L"." || expected_helper_filename == L"..") {
    result.error = "helper_filename_invalid";
    return result;
  }

  std::error_code ec;
  const std::filesystem::path service_parent =
      service_executable_path.parent_path();
  const std::filesystem::path canonical_service_dir =
      std::filesystem::canonical(service_parent, ec);
  if (ec || canonical_service_dir.empty() ||
      !std::filesystem::is_directory(canonical_service_dir, ec) || ec) {
    result.error = "service_directory_unavailable";
    return result;
  }

  const std::filesystem::path candidate =
      canonical_service_dir / std::filesystem::path(expected_helper_filename);
  const auto sym_status = std::filesystem::symlink_status(candidate, ec);
  if (ec || !std::filesystem::exists(sym_status)) {
    result.error = "helper_binary_missing";
    return result;
  }
  if (std::filesystem::is_symlink(sym_status)) {
    result.error = "helper_binary_symlink_rejected";
    return result;
  }
  if (!std::filesystem::is_regular_file(sym_status)) {
    result.error = "helper_binary_not_regular_file";
    return result;
  }

  const std::filesystem::path canonical_helper =
      std::filesystem::canonical(candidate, ec);
  if (ec || canonical_helper.empty() ||
      !std::filesystem::is_regular_file(canonical_helper, ec) || ec) {
    result.error = "helper_binary_canonicalize_failed";
    return result;
  }

  if (!WidePathEquals(canonical_helper.filename().wstring(),
                      expected_helper_filename)) {
    result.error = "helper_binary_filename_mismatch";
    return result;
  }
  if (!WidePathEquals(canonical_helper.parent_path().wstring(),
                      canonical_service_dir.wstring())) {
    result.error = "helper_binary_directory_escape";
    return result;
  }

  result.ok = true;
  result.resolved_path = canonical_helper.wstring();
  return result;
}

// Session event & liveness teardown policy (pure, testable on all platforms).
inline constexpr uint32_t kPrivacyWtsConsoleConnect = 0x1;
inline constexpr uint32_t kPrivacyWtsConsoleDisconnect = 0x2;
inline constexpr uint32_t kPrivacyWtsSessionLogoff = 0x6;
inline constexpr uint32_t kPrivacyWtsSessionLock = 0x7;

inline bool ValidateTargetConsoleSession(uint32_t client_session_id,
                                         uint32_t active_console_session_id,
                                         bool session_active,
                                         bool session_locked,
                                         std::string* reason_out = nullptr) {
  const auto fail = [&](const char* reason) {
    if (reason_out != nullptr) *reason_out = reason;
    return false;
  };
  if (active_console_session_id == 0xFFFFFFFFu ||
      active_console_session_id == 0u) {
    return fail("no_active_console_session");
  }
  if (client_session_id == 0xFFFFFFFFu ||
      client_session_id != active_console_session_id) {
    return fail("session_mismatch");
  }
  if (!session_active) {
    return fail("console_session_not_active");
  }
  if (session_locked) {
    return fail("console_session_locked");
  }
  if (reason_out != nullptr) reason_out->clear();
  return true;
}

inline bool ShouldTeardownOverlayOnSessionEvent(uint32_t event_type,
                                                uint32_t event_session_id,
                                                uint32_t active_overlay_session,
                                                uint32_t current_console_session) {
  if (active_overlay_session == 0xFFFFFFFFu) return false;
  if (current_console_session != active_overlay_session) return true;
  if (event_type == kPrivacyWtsConsoleDisconnect) return true;
  if (event_type == kPrivacyWtsConsoleConnect &&
      event_session_id != active_overlay_session) {
    return true;
  }
  if (event_session_id == active_overlay_session &&
      (event_type == kPrivacyWtsSessionLock ||
       event_type == kPrivacyWtsSessionLogoff)) {
    return true;
  }
  return false;
}

inline bool IsOverlayHeartbeatHealthy(bool active, uint64_t now_ms,
                                      uint64_t last_heartbeat_ms,
                                      uint64_t max_age_ms = 1500) {
  if (!active || last_heartbeat_ms == 0) return false;
  const uint64_t age_ms =
      now_ms >= last_heartbeat_ms ? (now_ms - last_heartbeat_ms) : 0;
  return age_ms <= max_age_ms;
}

}  // namespace crossdesk

#endif  // _PRIVACY_UIACCESS_POLICY_H_
