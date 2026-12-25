/*
 * @Author: DI JUNKUN
 * @Date: 2026-12-22
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef CROSSDESK_PLATFORM_WINDOWS_SCREEN_CAPTURER_DISPLAY_DPI_WIN_H_
#define CROSSDESK_PLATFORM_WINDOWS_SCREEN_CAPTURER_DISPLAY_DPI_WIN_H_

#include <algorithm>
#include <array>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#if defined(_WIN32) && !defined(CROSSDESK_WINDOWS_DPI_MOCK_ONLY)
#include <Windows.h>

#include "../virtual_display/usbmmidd_virtual_display.h"
#include "../windows_thread_dpi.h"
#include "display_resolution_win.h"
#endif

namespace crossdesk {

// Standard Windows Per-Monitor DPI percentage steps indexed by
// (rec_idx + scale_rel), where rec_idx = -min_scale_rel.
inline constexpr std::array<int, 12> kWindowsDpiScales = {
    100, 125, 150, 175, 200, 225, 250, 300, 350, 400, 450, 500};

inline constexpr int kWindowsDpiMinSafePercent = 100;
inline constexpr int kWindowsDpiMaxSafePercent = 300;
inline constexpr int32_t kDisplayConfigDeviceInfoGetDpiScale = -3;
inline constexpr int32_t kDisplayConfigDeviceInfoSetDpiScale = -4;

struct WindowsDpiLuid {
  uint32_t low_part = 0;
  int32_t high_part = 0;

  bool operator==(const WindowsDpiLuid& other) const {
    return low_part == other.low_part && high_part == other.high_part;
  }
};

struct WindowsDpiSourcePath {
  WindowsDpiLuid adapter_id{};
  uint32_t source_id = 0;
  std::wstring gdi_device_name;
  bool target_available = true;
};

struct WindowsDpiRawScale {
  int32_t min_rel = 0;
  int32_t cur_rel = 0;
  int32_t max_rel = 0;
};

struct WindowsDpiScaleInfo {
  bool supported = false;
  bool is_virtual = false;
  int current_percent = 0;
  int recommended_percent = 0;
  int32_t min_scale_rel = 0;
  int32_t current_scale_rel = 0;
  int32_t max_scale_rel = 0;
  std::vector<int> supported_scales;
  std::string reason;
};

struct WindowsDpiPendingChange {
  std::string display_key;
  int32_t current_rel = 0;
  int32_t target_rel = 0;
  int current_percent = 0;
  int target_percent = 0;
  bool is_virtual = false;
};

struct WindowsDpiApplyResult {
  bool accepted = false;
  bool changed = false;
  bool journal_prepared = false;
  bool rolled_back = false;
  int applied_percent = 0;
  int32_t applied_rel = 0;
  int32_t active_rel_after_failure = 0;
  int active_percent_after_failure = 0;
  bool has_active_rel_after_failure = false;
  int32_t platform_error = 0;
  std::string display_key;
  std::string reason;
};

struct WindowsDpiRecoveryTarget {
  std::string display_key;
  int32_t original_rel = 0;
  int32_t applied_rel = 0;
  std::optional<int32_t> previous_rel;
  bool is_virtual = false;

  bool Matches(int32_t current_rel) const {
    return current_rel == applied_rel ||
           (previous_rel.has_value() && current_rel == *previous_rel);
  }
};

enum class WindowsDpiRecoverStatus {
  kRestored = 0,
  kSkippedLocalChange = 1,
  kSkippedVirtualRemoved = 2,
  kRetryLater = 3,
};

using BeforeWindowsDpiChange =
    std::function<bool(const WindowsDpiPendingChange&)>;

// Injectable CCD + GDI API boundary so the entire DPI scale engine and
// recovery state machine can be unit-tested on Linux with mock CCD fixtures.
struct WindowsDpiApi {
  std::function<bool(std::vector<WindowsDpiSourcePath>& paths)>
      query_active_paths;
  std::function<bool(WindowsDpiLuid adapter_id, uint32_t source_id,
                     WindowsDpiRawScale& out, int32_t* error_code)>
      get_dpi_scale;
  std::function<bool(WindowsDpiLuid adapter_id, uint32_t source_id,
                     int32_t scale_rel, int32_t* error_code)>
      set_dpi_scale;
  std::function<bool(const std::wstring& device_name, std::string& display_key)>
      query_device_key;
  std::function<bool(std::vector<std::wstring>& devices)>
      enumerate_attached_devices;
  // Optional: returns true when Windows legacy custom scaling (Win8DpiScaling)
  // is active.
  std::function<bool()> is_custom_dpi_override_active;
  // Optional: queries monitor effective DPI (96, 120, 144, ...); returns 0 if
  // unavailable.
  std::function<int(const std::wstring& device_name)> query_effective_dpi;
  // Optional: identifies usbmmidd / adaptive virtual displays.
  std::function<bool(const std::wstring& device_name)> is_virtual_display;
  // Optional: short wait between verification retries.
  std::function<void(int ms)> sleep_ms;
};

inline bool WideAsciiEqualsIgnoreCase(const std::wstring& a,
                                      const std::wstring& b) {
  if (a.size() != b.size()) return false;
  for (size_t i = 0; i < a.size(); ++i) {
    wchar_t ca = a[i];
    wchar_t cb = b[i];
    if (ca >= L'A' && ca <= L'Z') ca = static_cast<wchar_t>(ca - L'A' + L'a');
    if (cb >= L'A' && cb <= L'Z') cb = static_cast<wchar_t>(cb - L'A' + L'a');
    if (ca != cb) return false;
  }
  return true;
}

inline bool IsStandardWindowsEffectiveDpi(int effective_dpi) {
  if (effective_dpi <= 0) return false;
  for (int scale : kWindowsDpiScales) {
    if (scale * 96 / 100 == effective_dpi) return true;
  }
  return false;
}

inline int EffectiveDpiToApproximatePercent(int effective_dpi) {
  if (effective_dpi <= 0) return 0;
  return static_cast<int>(
      (static_cast<int64_t>(effective_dpi) * 100 + 48) / 96);
}

inline bool WindowsDpiScaleRelToPercent(int32_t min_scale_rel,
                                        int32_t scale_rel, int& out_percent) {
  out_percent = 0;
  constexpr int32_t kMaxIndex = static_cast<int32_t>(kWindowsDpiScales.size() - 1);
  if (min_scale_rel > 0 || min_scale_rel < -kMaxIndex) return false;
  const int64_t rec_idx = -static_cast<int64_t>(min_scale_rel);
  const int64_t idx = rec_idx + static_cast<int64_t>(scale_rel);
  if (idx < 0 || idx > kMaxIndex) return false;
  out_percent = kWindowsDpiScales[static_cast<size_t>(idx)];
  return true;
}

// Validates and decodes raw CCD GET_DPI_SCALE offsets into safe [100%, 300%]
// choices. Any out-of-bounds offset or non-standard custom DPI safely degrades
// to supported=false so the registry is never corrupted.
inline bool ParseWindowsDpiScale(const WindowsDpiRawScale& raw,
                                 int effective_dpi, bool custom_dpi_override,
                                 WindowsDpiScaleInfo& out) {
  out = {};
  if (custom_dpi_override) {
    out.supported = false;
    out.current_percent = EffectiveDpiToApproximatePercent(effective_dpi);
    out.reason = "custom_dpi_active";
    return false;
  }

  constexpr int32_t kMaxTableIndex =
      static_cast<int32_t>(kWindowsDpiScales.size() - 1);
  if (raw.min_rel > 0 || raw.min_rel < -kMaxTableIndex) {
    out.supported = false;
    out.current_percent = EffectiveDpiToApproximatePercent(effective_dpi);
    out.reason = "invalid_min_scale_rel";
    return false;
  }

  const int64_t rec_idx64 = -static_cast<int64_t>(raw.min_rel);
  if (raw.max_rel < raw.min_rel || raw.cur_rel < raw.min_rel ||
      raw.cur_rel > raw.max_rel) {
    out.supported = false;
    out.current_percent = EffectiveDpiToApproximatePercent(effective_dpi);
    out.reason = "scale_rel_out_of_range";
    return false;
  }

  const int64_t cur_idx64 = rec_idx64 + static_cast<int64_t>(raw.cur_rel);
  const int64_t max_idx64 = rec_idx64 + static_cast<int64_t>(raw.max_rel);
  if (cur_idx64 < 0 || cur_idx64 > kMaxTableIndex || max_idx64 < 0) {
    out.supported = false;
    out.current_percent = EffectiveDpiToApproximatePercent(effective_dpi);
    out.reason = "scale_index_out_of_bounds";
    return false;
  }

  if (effective_dpi > 0 && !IsStandardWindowsEffectiveDpi(effective_dpi)) {
    out.supported = false;
    out.current_percent = EffectiveDpiToApproximatePercent(effective_dpi);
    out.reason = "custom_dpi_active";
    return false;
  }

  const int max_idx = static_cast<int>(
      (std::min)(max_idx64, static_cast<int64_t>(kMaxTableIndex)));
  std::vector<int> scales;
  scales.reserve(static_cast<size_t>(max_idx + 1));
  for (int idx = 0; idx <= max_idx; ++idx) {
    const int pct = kWindowsDpiScales[static_cast<size_t>(idx)];
    if (pct >= kWindowsDpiMinSafePercent && pct <= kWindowsDpiMaxSafePercent) {
      scales.push_back(pct);
    }
  }
  if (scales.empty()) {
    out.supported = false;
    out.reason = "no_safe_scales";
    return false;
  }

  out.supported = true;
  out.current_percent = kWindowsDpiScales[static_cast<size_t>(cur_idx64)];
  out.recommended_percent = kWindowsDpiScales[static_cast<size_t>(rec_idx64)];
  out.min_scale_rel = raw.min_rel;
  out.current_scale_rel = raw.cur_rel;
  out.max_scale_rel = raw.max_rel;
  out.supported_scales = std::move(scales);
  out.reason.clear();
  return true;
}

inline bool WindowsDpiPercentToScaleRel(const WindowsDpiScaleInfo& info,
                                        int target_percent,
                                        int32_t& out_scale_rel) {
  out_scale_rel = 0;
  if (!info.supported || target_percent < kWindowsDpiMinSafePercent ||
      target_percent > kWindowsDpiMaxSafePercent) {
    return false;
  }
  if (std::find(info.supported_scales.begin(), info.supported_scales.end(),
                target_percent) == info.supported_scales.end()) {
    return false;
  }
  int target_idx = -1;
  for (size_t idx = 0; idx < kWindowsDpiScales.size(); ++idx) {
    if (kWindowsDpiScales[idx] == target_percent) {
      target_idx = static_cast<int>(idx);
      break;
    }
  }
  if (target_idx < 0) return false;
  const int64_t rec_idx = -static_cast<int64_t>(info.min_scale_rel);
  const int64_t rel = static_cast<int64_t>(target_idx) - rec_idx;
  if (rel < info.min_scale_rel || rel > info.max_scale_rel) return false;
  out_scale_rel = static_cast<int32_t>(rel);
  return true;
}

inline bool FindWindowsDpiSourcePath(const std::wstring& device_name,
                                     const WindowsDpiApi& api,
                                     WindowsDpiSourcePath& out_path) {
  out_path = {};
  if (device_name.empty() || !api.query_active_paths) return false;
  std::vector<WindowsDpiSourcePath> paths;
  if (!api.query_active_paths(paths)) return false;

  std::optional<WindowsDpiSourcePath> fallback;
  for (const auto& path : paths) {
    if (!WideAsciiEqualsIgnoreCase(path.gdi_device_name, device_name)) continue;
    if (path.target_available) {
      out_path = path;
      return true;
    }
    if (!fallback.has_value()) fallback = path;
  }
  if (fallback.has_value()) {
    out_path = *fallback;
    return true;
  }
  return false;
}

inline bool QueryWindowsDpiForDevice(const std::wstring& device_name,
                                     const WindowsDpiApi& api,
                                     WindowsDpiScaleInfo& out) {
  out = {};
  if (device_name.empty() || !api.query_active_paths || !api.get_dpi_scale) {
    out.reason = "dpi_api_unavailable";
    return false;
  }
  const bool is_virtual =
      api.is_virtual_display ? api.is_virtual_display(device_name) : false;

  WindowsDpiSourcePath path{};
  if (!FindWindowsDpiSourcePath(device_name, api, path)) {
    out.is_virtual = is_virtual;
    out.reason = "source_path_not_found";
    return false;
  }

  WindowsDpiRawScale raw{};
  int32_t err = 0;
  if (!api.get_dpi_scale(path.adapter_id, path.source_id, raw, &err)) {
    out.is_virtual = is_virtual;
    out.reason = "query_failed";
    return false;
  }

  const bool custom_override =
      api.is_custom_dpi_override_active ? api.is_custom_dpi_override_active()
                                        : false;
  const int effective_dpi =
      api.query_effective_dpi ? api.query_effective_dpi(device_name) : 0;

  const bool parsed =
      ParseWindowsDpiScale(raw, effective_dpi, custom_override, out);
  out.is_virtual = is_virtual;
  return parsed;
}

inline bool VerifyWindowsDpiScaleRel(const WindowsDpiApi& api,
                                     WindowsDpiLuid adapter_id,
                                     uint32_t source_id, int32_t expected_rel,
                                     WindowsDpiRawScale& last_raw,
                                     bool& read_ok) {
  read_ok = false;
  constexpr int kMaxVerifyAttempts = 3;
  for (int attempt = 0; attempt < kMaxVerifyAttempts; ++attempt) {
    if (attempt > 0 && api.sleep_ms) {
      api.sleep_ms(25);
    }
    WindowsDpiRawScale raw{};
    if (api.get_dpi_scale(adapter_id, source_id, raw, nullptr)) {
      last_raw = raw;
      read_ok = true;
      if (raw.cur_rel == expected_rel) return true;
    }
  }
  return false;
}

// Applies a remote DPI percentage change to |device_name| following:
//   identity check -> BeforeChange (journal write) -> TOCTOU recheck ->
//   SET_DPI_SCALE -> GET_DPI_SCALE verify (auto-rollback on mismatch).
inline WindowsDpiApplyResult ApplyWindowsDpiForDevice(
    const std::wstring& device_name, const std::string& expected_display_key,
    int target_percent, const WindowsDpiApi& api,
    const BeforeWindowsDpiChange& before_change = {}) {
  WindowsDpiApplyResult result{};
  if (device_name.empty() || !api.query_active_paths || !api.get_dpi_scale ||
      !api.set_dpi_scale || !api.query_device_key) {
    result.reason = "dpi_api_unavailable";
    return result;
  }

  if (target_percent < kWindowsDpiMinSafePercent ||
      target_percent > kWindowsDpiMaxSafePercent) {
    result.reason = "unsupported_scale";
    return result;
  }

  std::string live_key;
  if (!api.query_device_key(device_name, live_key) || live_key.empty()) {
    result.reason = "device_not_found";
    return result;
  }
  if (!expected_display_key.empty() && live_key != expected_display_key) {
    result.reason = "display_key_mismatch";
    return result;
  }
  result.display_key = live_key;

  WindowsDpiScaleInfo current_info{};
  if (!QueryWindowsDpiForDevice(device_name, api, current_info)) {
    result.reason =
        current_info.reason.empty() ? "query_failed" : current_info.reason;
    return result;
  }

  int32_t target_rel = 0;
  if (!WindowsDpiPercentToScaleRel(current_info, target_percent, target_rel)) {
    result.reason = "unsupported_scale";
    return result;
  }

  if (current_info.current_scale_rel == target_rel &&
      current_info.current_percent == target_percent) {
    result.accepted = true;
    result.changed = false;
    result.applied_percent = target_percent;
    result.applied_rel = target_rel;
    return result;
  }

  if (before_change) {
    WindowsDpiPendingChange pending{};
    pending.display_key = live_key;
    pending.current_rel = current_info.current_scale_rel;
    pending.target_rel = target_rel;
    pending.current_percent = current_info.current_percent;
    pending.target_percent = target_percent;
    pending.is_virtual = current_info.is_virtual;
    if (!before_change(pending)) {
      result.reason = "recovery_journal_unavailable";
      return result;
    }
    result.journal_prepared = true;
  }

  // Re-verify device identity, CCD source path, and unchanged current DPI
  // after journal persistence to prevent TOCTOU races across hotplug or local
  // Settings edits.
  std::string recheck_key;
  if (!api.query_device_key(device_name, recheck_key) ||
      recheck_key != live_key) {
    result.reason = "display_key_mismatch";
    result.has_active_rel_after_failure = true;
    result.active_rel_after_failure = current_info.current_scale_rel;
    result.active_percent_after_failure = current_info.current_percent;
    return result;
  }

  WindowsDpiSourcePath path{};
  if (!FindWindowsDpiSourcePath(device_name, api, path)) {
    result.reason = "source_path_not_found";
    result.has_active_rel_after_failure = true;
    result.active_rel_after_failure = current_info.current_scale_rel;
    result.active_percent_after_failure = current_info.current_percent;
    return result;
  }

  WindowsDpiRawScale latest_raw{};
  if (!api.get_dpi_scale(path.adapter_id, path.source_id, latest_raw,
                         &result.platform_error)) {
    result.reason = "query_failed";
    return result;
  }
  if (latest_raw.cur_rel != current_info.current_scale_rel ||
      latest_raw.min_rel != current_info.min_scale_rel) {
    result.reason = "concurrent_dpi_change";
    if (latest_raw.min_rel == current_info.min_scale_rel) {
      result.has_active_rel_after_failure = true;
      result.active_rel_after_failure = latest_raw.cur_rel;
      WindowsDpiScaleRelToPercent(latest_raw.min_rel, latest_raw.cur_rel,
                                  result.active_percent_after_failure);
    }
    return result;
  }

  if (!api.set_dpi_scale(path.adapter_id, path.source_id, target_rel,
                         &result.platform_error)) {
    result.reason = "apply_failed";
    WindowsDpiRawScale post_raw{};
    if (api.get_dpi_scale(path.adapter_id, path.source_id, post_raw, nullptr)) {
      result.has_active_rel_after_failure = true;
      result.active_rel_after_failure = post_raw.cur_rel;
      WindowsDpiScaleRelToPercent(post_raw.min_rel, post_raw.cur_rel,
                                  result.active_percent_after_failure);
    }
    return result;
  }

  WindowsDpiRawScale verified_raw{};
  bool read_ok = false;
  if (VerifyWindowsDpiScaleRel(api, path.adapter_id, path.source_id, target_rel,
                               verified_raw, read_ok)) {
    result.accepted = true;
    result.changed = true;
    result.applied_percent = target_percent;
    result.applied_rel = target_rel;
    return result;
  }

  // Verification failed: attempt immediate rollback to the previous scale.
  api.set_dpi_scale(path.adapter_id, path.source_id,
                    current_info.current_scale_rel, nullptr);
  WindowsDpiRawScale rollback_raw{};
  bool rollback_read_ok = false;
  result.rolled_back = VerifyWindowsDpiScaleRel(
      api, path.adapter_id, path.source_id, current_info.current_scale_rel,
      rollback_raw, rollback_read_ok);
  if (rollback_read_ok) {
    result.has_active_rel_after_failure = true;
    result.active_rel_after_failure = rollback_raw.cur_rel;
    WindowsDpiScaleRelToPercent(rollback_raw.min_rel, rollback_raw.cur_rel,
                                result.active_percent_after_failure);
  }
  result.reason = "verify_failed";
  return result;
}

// Recovers a single journal entry by matching display_key across attached
// displays and restoring original_rel ONLY if the current DPI still matches
// the remotely applied value (never overwriting manual local user edits).
inline WindowsDpiRecoverStatus RecoverWindowsDpiTarget(
    const WindowsDpiRecoveryTarget& target, const WindowsDpiApi& api,
    std::string* detail = nullptr) {
  if (detail) detail->clear();
  if (target.display_key.empty() || !api.enumerate_attached_devices ||
      !api.query_device_key || !api.query_active_paths || !api.get_dpi_scale ||
      !api.set_dpi_scale) {
    if (detail) *detail = "dpi_api_unavailable";
    return WindowsDpiRecoverStatus::kRetryLater;
  }

  std::vector<std::wstring> attached_devices;
  if (!api.enumerate_attached_devices(attached_devices)) {
    if (detail) *detail = "enumerate_devices_failed";
    return WindowsDpiRecoverStatus::kRetryLater;
  }

  std::wstring matched_device;
  for (const auto& device : attached_devices) {
    std::string key;
    if (api.query_device_key(device, key) && key == target.display_key) {
      matched_device = device;
      break;
    }
  }

  if (matched_device.empty()) {
    if (target.is_virtual) {
      if (detail) *detail = "virtual_display_removed";
      return WindowsDpiRecoverStatus::kSkippedVirtualRemoved;
    }
    if (detail) *detail = "display_not_attached";
    return WindowsDpiRecoverStatus::kRetryLater;
  }

  WindowsDpiSourcePath path{};
  if (!FindWindowsDpiSourcePath(matched_device, api, path)) {
    if (target.is_virtual) {
      if (detail) *detail = "virtual_display_path_removed";
      return WindowsDpiRecoverStatus::kSkippedVirtualRemoved;
    }
    if (detail) *detail = "source_path_not_found";
    return WindowsDpiRecoverStatus::kRetryLater;
  }

  WindowsDpiRawScale raw{};
  if (!api.get_dpi_scale(path.adapter_id, path.source_id, raw, nullptr)) {
    if (detail) *detail = "query_failed";
    return WindowsDpiRecoverStatus::kRetryLater;
  }

  if (raw.cur_rel == target.original_rel) {
    if (detail) *detail = "already_at_original";
    return WindowsDpiRecoverStatus::kRestored;
  }

  if (!target.Matches(raw.cur_rel)) {
    if (detail) *detail = "local_user_modified_dpi";
    return WindowsDpiRecoverStatus::kSkippedLocalChange;
  }

  constexpr int32_t kMaxTableIndex =
      static_cast<int32_t>(kWindowsDpiScales.size() - 1);
  if (raw.min_rel > 0 || raw.min_rel < -kMaxTableIndex ||
      target.original_rel < raw.min_rel || target.original_rel > raw.max_rel) {
    if (detail) *detail = "original_scale_out_of_range";
    return WindowsDpiRecoverStatus::kSkippedLocalChange;
  }

  // Re-verify identity immediately before writing back to the registry.
  std::string recheck_key;
  if (!api.query_device_key(matched_device, recheck_key) ||
      recheck_key != target.display_key) {
    if (detail) *detail = "display_key_changed";
    return WindowsDpiRecoverStatus::kRetryLater;
  }

  if (!api.set_dpi_scale(path.adapter_id, path.source_id, target.original_rel,
                         nullptr)) {
    if (detail) *detail = "set_dpi_failed";
    return WindowsDpiRecoverStatus::kRetryLater;
  }

  WindowsDpiRawScale verified{};
  bool read_ok = false;
  if (VerifyWindowsDpiScaleRel(api, path.adapter_id, path.source_id,
                               target.original_rel, verified, read_ok)) {
    if (detail) *detail = "restored";
    return WindowsDpiRecoverStatus::kRestored;
  }

  if (detail) *detail = "restore_verify_failed";
  return WindowsDpiRecoverStatus::kRetryLater;
}

#if defined(_WIN32) && !defined(CROSSDESK_WINDOWS_DPI_MOCK_ONLY)

namespace detail {

struct DisplayConfigSourceDpiScaleGet {
  DISPLAYCONFIG_DEVICE_INFO_HEADER header;
  int32_t min_scale_rel = 0;
  int32_t cur_scale_rel = 0;
  int32_t max_scale_rel = 0;
};
static_assert(sizeof(DisplayConfigSourceDpiScaleGet) ==
                  sizeof(DISPLAYCONFIG_DEVICE_INFO_HEADER) +
                      3 * sizeof(int32_t),
              "Unexpected DisplayConfigSourceDpiScaleGet layout");

struct DisplayConfigSourceDpiScaleSet {
  DISPLAYCONFIG_DEVICE_INFO_HEADER header;
  int32_t scale_rel = 0;
};
static_assert(sizeof(DisplayConfigSourceDpiScaleSet) ==
                  sizeof(DISPLAYCONFIG_DEVICE_INFO_HEADER) + sizeof(int32_t),
              "Unexpected DisplayConfigSourceDpiScaleSet layout");

struct MonitorDeviceMatch {
  const std::wstring* target_device = nullptr;
  HMONITOR monitor = nullptr;
};

inline BOOL CALLBACK MatchMonitorByDeviceProc(HMONITOR monitor, HDC, LPRECT,
                                              LPARAM lparam) {
  auto* ctx = reinterpret_cast<MonitorDeviceMatch*>(lparam);
  if (!ctx || !ctx->target_device) return FALSE;
  MONITORINFOEXW info{};
  info.cbSize = sizeof(info);
  if (GetMonitorInfoW(monitor, &info) &&
      WideAsciiEqualsIgnoreCase(info.szDevice, *ctx->target_device)) {
    ctx->monitor = monitor;
    return FALSE;
  }
  return TRUE;
}

inline bool QueryWindowsActiveDpiPaths(
    std::vector<WindowsDpiSourcePath>& paths) {
  paths.clear();
  for (int attempt = 0; attempt < 3; ++attempt) {
    UINT32 path_count = 0;
    UINT32 mode_count = 0;
    if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &path_count,
                                    &mode_count) != ERROR_SUCCESS) {
      return false;
    }
    std::vector<DISPLAYCONFIG_PATH_INFO> ccd_paths(
        (std::max)(path_count, static_cast<UINT32>(1)));
    std::vector<DISPLAYCONFIG_MODE_INFO> ccd_modes(
        (std::max)(mode_count, static_cast<UINT32>(1)));
    const LONG status = QueryDisplayConfig(
        QDC_ONLY_ACTIVE_PATHS, &path_count, ccd_paths.data(), &mode_count,
        ccd_modes.data(), nullptr);
    if (status == ERROR_INSUFFICIENT_BUFFER) continue;
    if (status != ERROR_SUCCESS) return false;

    paths.reserve(path_count);
    for (UINT32 i = 0; i < path_count; ++i) {
      const auto& p = ccd_paths[i];
      DISPLAYCONFIG_SOURCE_DEVICE_NAME src_name{};
      src_name.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
      src_name.header.size = sizeof(src_name);
      src_name.header.adapterId = p.sourceInfo.adapterId;
      src_name.header.id = p.sourceInfo.id;
      if (DisplayConfigGetDeviceInfo(&src_name.header) != ERROR_SUCCESS ||
          !src_name.viewGdiDeviceName[0]) {
        continue;
      }
      WindowsDpiSourcePath entry{};
      entry.adapter_id = {
          static_cast<uint32_t>(p.sourceInfo.adapterId.LowPart),
          static_cast<int32_t>(p.sourceInfo.adapterId.HighPart)};
      entry.source_id = p.sourceInfo.id;
      entry.gdi_device_name = src_name.viewGdiDeviceName;
      entry.target_available = p.targetInfo.targetAvailable != FALSE;
      paths.push_back(std::move(entry));
    }
    return true;
  }
  return false;
}

inline bool GetWindowsDpiScaleNative(WindowsDpiLuid adapter_id,
                                     uint32_t source_id,
                                     WindowsDpiRawScale& out,
                                     int32_t* error_code) {
  DisplayConfigSourceDpiScaleGet req{};
  req.header.type = static_cast<DISPLAYCONFIG_DEVICE_INFO_TYPE>(
      kDisplayConfigDeviceInfoGetDpiScale);
  req.header.size = sizeof(req);
  req.header.adapterId.LowPart = static_cast<DWORD>(adapter_id.low_part);
  req.header.adapterId.HighPart = static_cast<LONG>(adapter_id.high_part);
  req.header.id = source_id;
  const LONG status = DisplayConfigGetDeviceInfo(&req.header);
  if (error_code) *error_code = static_cast<int32_t>(status);
  if (status != ERROR_SUCCESS) return false;
  out.min_rel = req.min_scale_rel;
  out.cur_rel = req.cur_scale_rel;
  out.max_rel = req.max_scale_rel;
  return true;
}

inline bool SetWindowsDpiScaleNative(WindowsDpiLuid adapter_id,
                                     uint32_t source_id, int32_t scale_rel,
                                     int32_t* error_code) {
  DisplayConfigSourceDpiScaleSet req{};
  req.header.type = static_cast<DISPLAYCONFIG_DEVICE_INFO_TYPE>(
      kDisplayConfigDeviceInfoSetDpiScale);
  req.header.size = sizeof(req);
  req.header.adapterId.LowPart = static_cast<DWORD>(adapter_id.low_part);
  req.header.adapterId.HighPart = static_cast<LONG>(adapter_id.high_part);
  req.header.id = source_id;
  req.scale_rel = scale_rel;
  const LONG status = DisplayConfigSetDeviceInfo(&req.header);
  if (error_code) *error_code = static_cast<int32_t>(status);
  return status == ERROR_SUCCESS;
}

inline bool IsWindowsLegacyCustomDpiActive() {
  DWORD value = 0;
  DWORD size = sizeof(value);
  const LONG status = RegGetValueW(
      HKEY_CURRENT_USER, L"Control Panel\\Desktop", L"Win8DpiScaling",
      RRF_RT_REG_DWORD, nullptr, &value, &size);
  return status == ERROR_SUCCESS && value == 1;
}

inline int QueryWindowsMonitorEffectiveDpi(const std::wstring& device_name) {
  if (device_name.empty()) return 0;
  using GetDpiForMonitorFn = HRESULT(WINAPI*)(HMONITOR, int, UINT*, UINT*);
  static const GetDpiForMonitorFn get_dpi_for_monitor =
      []() -> GetDpiForMonitorFn {
    HMODULE shcore = LoadLibraryExW(L"Shcore.dll", nullptr,
                                    LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!shcore) return nullptr;
    return reinterpret_cast<GetDpiForMonitorFn>(
        GetProcAddress(shcore, "GetDpiForMonitor"));
  }();
  if (!get_dpi_for_monitor) return 0;

  ScopedWindowsPhysicalCoordinates physical_coords;
  MonitorDeviceMatch match{&device_name, nullptr};
  EnumDisplayMonitors(nullptr, nullptr, &MatchMonitorByDeviceProc,
                      reinterpret_cast<LPARAM>(&match));
  if (!match.monitor) return 0;
  UINT dpi_x = 0;
  UINT dpi_y = 0;
  // MDT_EFFECTIVE_DPI == 0
  if (FAILED(get_dpi_for_monitor(match.monitor, 0, &dpi_x, &dpi_y)) ||
      dpi_x == 0) {
    return 0;
  }
  return static_cast<int>(dpi_x);
}

}  // namespace detail

inline WindowsDpiApi MakeDefaultWindowsDpiApi() {
  WindowsDpiApi api{};
  api.query_active_paths = &detail::QueryWindowsActiveDpiPaths;
  api.get_dpi_scale = &detail::GetWindowsDpiScaleNative;
  api.set_dpi_scale = &detail::SetWindowsDpiScaleNative;
  api.query_device_key = [](const std::wstring& device_name, std::string& key) {
    return WindowsResolutionDeviceKey(device_name, key);
  };
  api.enumerate_attached_devices = [](std::vector<std::wstring>& devices) {
    devices = EnumerateWindowsAttachedDisplayDevices();
    return true;
  };
  api.is_custom_dpi_override_active = &detail::IsWindowsLegacyCustomDpiActive;
  api.query_effective_dpi = &detail::QueryWindowsMonitorEffectiveDpi;
  api.is_virtual_display = [](const std::wstring& device_name) {
    return IsManagedVirtualDisplayDevice(device_name);
  };
  api.sleep_ms = [](int ms) {
    if (ms > 0) ::Sleep(static_cast<DWORD>(ms));
  };
  return api;
}

#endif  // defined(_WIN32) && !defined(CROSSDESK_WINDOWS_DPI_MOCK_ONLY)

}  // namespace crossdesk

#endif  // CROSSDESK_PLATFORM_WINDOWS_SCREEN_CAPTURER_DISPLAY_DPI_WIN_H_
