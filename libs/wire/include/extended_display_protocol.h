/*
 * Copyright (c) 2026 CrossDeck Contributors, All Rights Reserved.
 */

#ifndef _EXTENDED_DISPLAY_PROTOCOL_H_
#define _EXTENDED_DISPLAY_PROTOCOL_H_

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <vector>

namespace crossdesk {

inline constexpr uint8_t kMaxExtendedDisplayCount = 4;
inline constexpr uint8_t kDefaultHostExtendedDisplayMaxCount = 1;

inline constexpr int kMinExtendedDisplayWidth = 320;
inline constexpr int kMaxExtendedDisplayWidth = 4096;
inline constexpr int kMinExtendedDisplayHeight = 240;
inline constexpr int kMaxExtendedDisplayHeight = 4096;
inline constexpr int kLegacyMaxExtendedDisplayWidth = 3840;
inline constexpr int kLegacyMaxExtendedDisplayHeight = 2160;
inline constexpr int kDefaultExtendedDisplayWidth = 1920;
inline constexpr int kDefaultExtendedDisplayHeight = 1080;
inline constexpr int kDefaultExtendedDisplayRefreshRate = 60;

inline constexpr std::array<int, 4> kExtendedDisplayRefreshRates = {30, 60, 90,
                                                                    120};
inline constexpr std::array<int, 9> kExtendedDisplayDpiScales = {
    0, 100, 125, 150, 175, 200, 225, 250, 300};

inline constexpr std::size_t kMaxExtendedDisplayRequestIdBytes = 64;
inline constexpr std::size_t kMaxExtendedDisplayReasonBytes = 128;
inline constexpr int kMinExtendedDisplayCoord = -65536;
inline constexpr int kMaxExtendedDisplayCoord = 65536;
inline constexpr int kMinExtendedDisplayCustomCoord = -32768;
inline constexpr int kMaxExtendedDisplayCustomCoord = 32768;
inline constexpr int kMinExtendedDisplayDpiPercent = 100;
inline constexpr int kMaxExtendedDisplayDpiPercent = 300;

inline constexpr uint32_t kExtendedDisplayRecoveryVersion = 1;
inline constexpr std::size_t kMaxExtendedDisplayRecoveryJsonBytes = 16 * 1024;
inline constexpr std::size_t kMaxExtendedDisplayRecoveryJsonDepth = 32;

// Canonical status reason tokens shared between host runtime and controllers.
inline constexpr const char* kExtendedDisplayReasonOk = "";
inline constexpr const char* kExtendedDisplayReasonUnsupported = "unsupported";
inline constexpr const char* kExtendedDisplayReasonDriverMissing =
    "driver_missing";
inline constexpr const char* kExtendedDisplayReasonPackageMissing =
    "package_missing";
inline constexpr const char* kExtendedDisplayReasonRequiresElevation =
    "requires_elevation";
inline constexpr const char* kExtendedDisplayReasonPrivacyActive =
    "privacy_active";
inline constexpr const char* kExtendedDisplayReasonLimitReached =
    "limit_reached";
inline constexpr const char* kExtendedDisplayReasonInvalidParams =
    "invalid_params";
inline constexpr const char* kExtendedDisplayReasonTopologyFailed =
    "topology_failed";
inline constexpr const char* kExtendedDisplayReasonProvisionFailed =
    "provision_failed";
inline constexpr const char* kExtendedDisplayReasonReleaseFailed =
    "release_failed";
inline constexpr const char* kExtendedDisplayReasonSessionUnauthorized =
    "unauthorized_session";
inline constexpr const char* kExtendedDisplayReasonBusy = "busy";
inline constexpr const char* kExtendedDisplayReasonRebootRequired =
    "reboot_required";

enum class ExtendedDisplayPlacement : uint8_t {
  left = 0,
  right = 1,
  top = 2,
  bottom = 3,
};

enum class ExtendedDisplayAction : uint8_t {
  query = 0,
  start = 1,
  update_layout = 2,
  stop = 3,
  install_driver = 4,
};

enum class ExtendedDisplayState : uint8_t {
  idle = 0,
  provisioning = 1,
  active = 2,
  stopping = 3,
  driver_missing = 4,
  requires_elevation = 5,
  failed = 6,
};

inline constexpr bool ValidExtendedDisplayPlacement(int64_t value) noexcept {
  return value >= static_cast<int64_t>(ExtendedDisplayPlacement::left) &&
         value <= static_cast<int64_t>(ExtendedDisplayPlacement::bottom);
}

inline constexpr bool ValidExtendedDisplayAction(int64_t value) noexcept {
  return value >= static_cast<int64_t>(ExtendedDisplayAction::query) &&
         value <= static_cast<int64_t>(ExtendedDisplayAction::install_driver);
}

inline constexpr bool ValidExtendedDisplayState(int64_t value) noexcept {
  return value >= static_cast<int64_t>(ExtendedDisplayState::idle) &&
         value <= static_cast<int64_t>(ExtendedDisplayState::failed);
}

inline const char* ExtendedDisplayPlacementName(
    ExtendedDisplayPlacement placement) noexcept {
  switch (placement) {
    case ExtendedDisplayPlacement::left:
      return "left";
    case ExtendedDisplayPlacement::right:
      return "right";
    case ExtendedDisplayPlacement::top:
      return "top";
    case ExtendedDisplayPlacement::bottom:
      return "bottom";
  }
  return "";
}

inline bool ParseExtendedDisplayPlacement(const std::string& name,
                                          ExtendedDisplayPlacement* out) noexcept {
  if (out == nullptr) return false;
  if (name == "left") {
    *out = ExtendedDisplayPlacement::left;
    return true;
  }
  if (name == "right") {
    *out = ExtendedDisplayPlacement::right;
    return true;
  }
  if (name == "top") {
    *out = ExtendedDisplayPlacement::top;
    return true;
  }
  if (name == "bottom") {
    *out = ExtendedDisplayPlacement::bottom;
    return true;
  }
  return false;
}

inline const char* ExtendedDisplayActionName(
    ExtendedDisplayAction action) noexcept {
  switch (action) {
    case ExtendedDisplayAction::query:
      return "query";
    case ExtendedDisplayAction::start:
      return "start";
    case ExtendedDisplayAction::update_layout:
      return "update_layout";
    case ExtendedDisplayAction::stop:
      return "stop";
    case ExtendedDisplayAction::install_driver:
      return "install_driver";
  }
  return "";
}

inline bool ParseExtendedDisplayAction(const std::string& name,
                                       ExtendedDisplayAction* out) noexcept {
  if (out == nullptr) return false;
  if (name == "query") {
    *out = ExtendedDisplayAction::query;
    return true;
  }
  if (name == "start") {
    *out = ExtendedDisplayAction::start;
    return true;
  }
  if (name == "update_layout") {
    *out = ExtendedDisplayAction::update_layout;
    return true;
  }
  if (name == "stop") {
    *out = ExtendedDisplayAction::stop;
    return true;
  }
  if (name == "install_driver") {
    *out = ExtendedDisplayAction::install_driver;
    return true;
  }
  return false;
}

inline const char* ExtendedDisplayStateName(
    ExtendedDisplayState state) noexcept {
  switch (state) {
    case ExtendedDisplayState::idle:
      return "idle";
    case ExtendedDisplayState::provisioning:
      return "provisioning";
    case ExtendedDisplayState::active:
      return "active";
    case ExtendedDisplayState::stopping:
      return "stopping";
    case ExtendedDisplayState::driver_missing:
      return "driver_missing";
    case ExtendedDisplayState::requires_elevation:
      return "requires_elevation";
    case ExtendedDisplayState::failed:
      return "failed";
  }
  return "";
}

inline bool ParseExtendedDisplayState(const std::string& name,
                                      ExtendedDisplayState* out) noexcept {
  if (out == nullptr) return false;
  if (name == "idle") {
    *out = ExtendedDisplayState::idle;
    return true;
  }
  if (name == "provisioning") {
    *out = ExtendedDisplayState::provisioning;
    return true;
  }
  if (name == "active") {
    *out = ExtendedDisplayState::active;
    return true;
  }
  if (name == "stopping") {
    *out = ExtendedDisplayState::stopping;
    return true;
  }
  if (name == "driver_missing") {
    *out = ExtendedDisplayState::driver_missing;
    return true;
  }
  if (name == "requires_elevation") {
    *out = ExtendedDisplayState::requires_elevation;
    return true;
  }
  if (name == "failed") {
    *out = ExtendedDisplayState::failed;
    return true;
  }
  return false;
}

struct ExtendedDisplayCommand {
  ExtendedDisplayAction action = ExtendedDisplayAction::query;
  std::string request_id;
  ExtendedDisplayPlacement placement = ExtendedDisplayPlacement::right;
  int width = 0;
  int height = 0;
  int refresh_rate = 0;
  int dpi_percent = 0;
  bool allow_input = true;
  bool has_custom_position = false;
  int custom_left = 0;
  int custom_top = 0;
};

inline bool operator==(const ExtendedDisplayCommand& a,
                       const ExtendedDisplayCommand& b) noexcept {
  return a.action == b.action && a.request_id == b.request_id &&
         a.placement == b.placement && a.width == b.width &&
         a.height == b.height && a.refresh_rate == b.refresh_rate &&
         a.dpi_percent == b.dpi_percent && a.allow_input == b.allow_input &&
         a.has_custom_position == b.has_custom_position &&
         a.custom_left == b.custom_left && a.custom_top == b.custom_top;
}

inline bool operator!=(const ExtendedDisplayCommand& a,
                       const ExtendedDisplayCommand& b) noexcept {
  return !(a == b);
}

struct ExtendedDisplayStatus {
  ExtendedDisplayState state = ExtendedDisplayState::idle;
  std::string request_id;
  ExtendedDisplayPlacement placement = ExtendedDisplayPlacement::right;
  int applied_width = 0;
  int applied_height = 0;
  int refresh_rate = 0;
  int dpi_percent = 0;
  int left = 0;
  int top = 0;
  int right = 0;
  int bottom = 0;
  bool allow_input = false;
  std::string reason;
};

inline bool operator==(const ExtendedDisplayStatus& a,
                       const ExtendedDisplayStatus& b) noexcept {
  return a.state == b.state && a.request_id == b.request_id &&
         a.placement == b.placement && a.applied_width == b.applied_width &&
         a.applied_height == b.applied_height &&
         a.refresh_rate == b.refresh_rate && a.dpi_percent == b.dpi_percent &&
         a.left == b.left && a.top == b.top && a.right == b.right &&
         a.bottom == b.bottom && a.allow_input == b.allow_input &&
         a.reason == b.reason;
}

inline bool operator!=(const ExtendedDisplayStatus& a,
                       const ExtendedDisplayStatus& b) noexcept {
  return !(a == b);
}

inline constexpr bool ValidExtendedDisplayResolution(int width,
                                                     int height) noexcept {
  return width >= kMinExtendedDisplayWidth &&
         width <= kMaxExtendedDisplayWidth &&
         height >= kMinExtendedDisplayHeight &&
         height <= kMaxExtendedDisplayHeight && (width % 2) == 0 &&
         (height % 2) == 0;
}

inline constexpr int NormalizeExtendedDisplayDimension(int value, int min_v,
                                                       int max_v,
                                                       int fallback) noexcept {
  if (value <= 0) return fallback;
  int clamped = value;
  if (clamped < min_v) clamped = min_v;
  if (clamped > max_v) clamped = max_v;
  clamped &= ~1;
  if (clamped < min_v) clamped = min_v;
  return clamped;
}

inline void NormalizeExtendedDisplayResolution(int width, int height,
                                               int* out_width,
                                               int* out_height) noexcept {
  if (out_width != nullptr) {
    *out_width = NormalizeExtendedDisplayDimension(
        width, kMinExtendedDisplayWidth, kMaxExtendedDisplayWidth,
        kDefaultExtendedDisplayWidth);
  }
  if (out_height != nullptr) {
    *out_height = NormalizeExtendedDisplayDimension(
        height, kMinExtendedDisplayHeight, kMaxExtendedDisplayHeight,
        kDefaultExtendedDisplayHeight);
  }
}

namespace extended_display_version_detail {

inline bool IsAsciiDigit(char ch) noexcept { return ch >= '0' && ch <= '9'; }

inline bool IsAsciiAlphaNum(char ch) noexcept {
  return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'z') ||
         (ch >= 'A' && ch <= 'Z');
}

inline bool IsCompactDateToken(const char* data, std::size_t len) noexcept {
  if (len != 8) return false;
  for (std::size_t i = 0; i < 8; ++i) {
    if (!IsAsciiDigit(data[i])) return false;
  }
  int year = 0;
  int month = 0;
  int day = 0;
  const auto r1 = std::from_chars(data, data + 4, year);
  const auto r2 = std::from_chars(data + 4, data + 6, month);
  const auto r3 = std::from_chars(data + 6, data + 8, day);
  return r1.ec == std::errc{} && r2.ec == std::errc{} && r3.ec == std::errc{} &&
         year >= 2000 && year <= 2099 && month >= 1 && month <= 12 &&
         day >= 1 && day <= 31;
}

}  // namespace extended_display_version_detail

// Returns true ONLY when |host_version| parses into a valid release version
// strictly older than 1.7.13-35 (whose wire parser caps extended displays at
// 3840x2160). Empty or unparseable version strings return false.
inline bool IsLegacyExtendedDisplayResolutionHostVersion(
    const std::string& host_version) noexcept {
  const char* data = host_version.data();
  const std::size_t size = host_version.size();
  std::size_t pos = 0;
  while (pos < size && (data[pos] == ' ' || data[pos] == '\t')) ++pos;
  if (pos < size && (data[pos] == 'v' || data[pos] == 'V')) ++pos;
  if (pos >= size || !extended_display_version_detail::IsAsciiDigit(data[pos])) {
    return false;
  }

  std::array<int, 4> parts = {0, 0, 0, 0};
  std::size_t part_count = 0;
  while (pos < size) {
    if (part_count >= parts.size()) return false;
    const std::size_t seg_start = pos;
    while (pos < size &&
           extended_display_version_detail::IsAsciiDigit(data[pos])) {
      ++pos;
    }
    if (pos == seg_start) return false;
    int value = 0;
    const auto res = std::from_chars(data + seg_start, data + pos, value);
    if (res.ec != std::errc{} || res.ptr != data + pos || value < 0) {
      return false;
    }
    parts[part_count++] = value;
    if (pos < size && data[pos] == '.') {
      ++pos;
      if (pos >= size ||
          !extended_display_version_detail::IsAsciiDigit(data[pos])) {
        return false;
      }
      continue;
    }
    break;
  }
  if (part_count < 2) return false;

  int inline_patch = 0;
  bool has_patch = false;
  while (pos < size) {
    while (pos < size &&
           !extended_display_version_detail::IsAsciiAlphaNum(data[pos])) {
      ++pos;
    }
    const std::size_t tok_start = pos;
    while (pos < size &&
           extended_display_version_detail::IsAsciiAlphaNum(data[pos])) {
      ++pos;
    }
    const std::size_t tok_len = pos - tok_start;
    if (tok_len == 0) continue;
    if (extended_display_version_detail::IsCompactDateToken(data + tok_start,
                                                            tok_len)) {
      continue;
    }
    if (!has_patch && tok_len <= 4) {
      bool all_digits = true;
      for (std::size_t i = 0; i < tok_len; ++i) {
        if (!extended_display_version_detail::IsAsciiDigit(
                data[tok_start + i])) {
          all_digits = false;
          break;
        }
      }
      if (all_digits) {
        int parsed_patch = 0;
        const auto res = std::from_chars(
            data + tok_start, data + tok_start + tok_len, parsed_patch);
        if (res.ec == std::errc{} && res.ptr == data + tok_start + tok_len &&
            parsed_patch >= 0) {
          inline_patch = parsed_patch;
          has_patch = true;
        }
      }
    }
  }

  constexpr int kMinMajor = 1;
  constexpr int kMinMinor = 7;
  constexpr int kMinMicro = 13;
  constexpr int kMinPatch = 35;

  if (parts[0] != kMinMajor) return parts[0] < kMinMajor;
  if (parts[1] != kMinMinor) return parts[1] < kMinMinor;
  if (parts[2] != kMinMicro) return parts[2] < kMinMicro;
  return inline_patch < kMinPatch;
}

// Proportionally scales an extended-display resolution into the legacy host
// ceiling (3840x2160) with even-pixel alignment while preserving aspect ratio.
// Returns true when clamping actually modified the normalized dimensions.
inline bool ClampExtendedDisplayResolutionForLegacyHost(
    int width, int height, int* out_width, int* out_height) noexcept {
  int norm_w = 0;
  int norm_h = 0;
  NormalizeExtendedDisplayResolution(width, height, &norm_w, &norm_h);
  if (norm_w <= kLegacyMaxExtendedDisplayWidth &&
      norm_h <= kLegacyMaxExtendedDisplayHeight) {
    if (out_width != nullptr) *out_width = norm_w;
    if (out_height != nullptr) *out_height = norm_h;
    return false;
  }

  const double scale_w = static_cast<double>(kLegacyMaxExtendedDisplayWidth) /
                         static_cast<double>(norm_w);
  const double scale_h = static_cast<double>(kLegacyMaxExtendedDisplayHeight) /
                         static_cast<double>(norm_h);
  const double scale = scale_w < scale_h ? scale_w : scale_h;
  const int scaled_w =
      static_cast<int>(std::lround(static_cast<double>(norm_w) * scale));
  const int scaled_h =
      static_cast<int>(std::lround(static_cast<double>(norm_h) * scale));
  const int clamped_w = NormalizeExtendedDisplayDimension(
      scaled_w, kMinExtendedDisplayWidth, kLegacyMaxExtendedDisplayWidth,
      kDefaultExtendedDisplayWidth);
  const int clamped_h = NormalizeExtendedDisplayDimension(
      scaled_h, kMinExtendedDisplayHeight, kLegacyMaxExtendedDisplayHeight,
      kDefaultExtendedDisplayHeight);
  if (out_width != nullptr) *out_width = clamped_w;
  if (out_height != nullptr) *out_height = clamped_h;
  return clamped_w != norm_w || clamped_h != norm_h;
}

inline constexpr bool IsValidExtendedDisplayRefreshRate(
    int refresh_rate) noexcept {
  return refresh_rate == 30 || refresh_rate == 60 || refresh_rate == 90 ||
         refresh_rate == 120;
}

inline constexpr int NormalizeExtendedDisplayRefreshRate(
    int refresh_rate) noexcept {
  if (refresh_rate <= 0) return kDefaultExtendedDisplayRefreshRate;
  if (refresh_rate <= 45) return 30;
  if (refresh_rate <= 75) return 60;
  if (refresh_rate <= 105) return 90;
  return 120;
}

inline constexpr bool IsValidExtendedDisplayDpiPercent(
    int dpi_percent) noexcept {
  for (int scale : kExtendedDisplayDpiScales) {
    if (dpi_percent == scale) return true;
  }
  return false;
}

inline constexpr bool IsValidExtendedDisplayStatusDpiPercent(
    int dpi_percent) noexcept {
  return dpi_percent == 0 ||
         (dpi_percent >= kMinExtendedDisplayDpiPercent &&
          dpi_percent <= kMaxExtendedDisplayDpiPercent);
}

inline constexpr bool ValidExtendedDisplayCustomCoord(int coord) noexcept {
  return coord >= kMinExtendedDisplayCustomCoord &&
         coord <= kMaxExtendedDisplayCustomCoord;
}

inline constexpr int ClampExtendedDisplayCustomCoord(int coord) noexcept {
  if (coord < kMinExtendedDisplayCustomCoord) {
    return kMinExtendedDisplayCustomCoord;
  }
  if (coord > kMaxExtendedDisplayCustomCoord) {
    return kMaxExtendedDisplayCustomCoord;
  }
  return coord;
}

inline constexpr int NormalizeExtendedDisplayDpiPercent(
    int dpi_percent) noexcept {
  if (dpi_percent <= 0) return 0;
  int best = 100;
  int best_diff =
      dpi_percent >= best ? (dpi_percent - best) : (best - dpi_percent);
  for (std::size_t i = 1; i < kExtendedDisplayDpiScales.size(); ++i) {
    const int candidate = kExtendedDisplayDpiScales[i];
    const int diff = dpi_percent >= candidate ? (dpi_percent - candidate)
                                              : (candidate - dpi_percent);
    if (diff < best_diff) {
      best = candidate;
      best_diff = diff;
    }
  }
  return best;
}

inline constexpr bool IsExtendedDisplayRequestIdChar(unsigned char ch) noexcept {
  return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
         (ch >= '0' && ch <= '9') || ch == '_' || ch == '-' || ch == '.';
}

inline bool ValidExtendedDisplayRequestId(
    const std::string& request_id) noexcept {
  if (request_id.size() > kMaxExtendedDisplayRequestIdBytes) return false;
  for (unsigned char ch : request_id) {
    if (!IsExtendedDisplayRequestIdChar(ch)) return false;
  }
  return true;
}

inline std::string SanitizeExtendedDisplayRequestId(
    const std::string& request_id) {
  std::string out;
  out.reserve((std::min)(request_id.size(), kMaxExtendedDisplayRequestIdBytes));
  for (unsigned char ch : request_id) {
    if (ch == '\0') break;
    if (IsExtendedDisplayRequestIdChar(ch)) {
      out.push_back(static_cast<char>(ch));
      if (out.size() >= kMaxExtendedDisplayRequestIdBytes) break;
    }
  }
  return out;
}

inline ExtendedDisplayCommand NormalizeExtendedDisplayCommand(
    const ExtendedDisplayCommand& input) {
  ExtendedDisplayCommand out = input;
  if (!ValidExtendedDisplayAction(static_cast<int64_t>(out.action))) {
    out.action = ExtendedDisplayAction::query;
  }
  if (!ValidExtendedDisplayPlacement(static_cast<int64_t>(out.placement))) {
    out.placement = ExtendedDisplayPlacement::right;
  }
  out.request_id = SanitizeExtendedDisplayRequestId(out.request_id);
  if (out.action == ExtendedDisplayAction::start ||
      out.action == ExtendedDisplayAction::update_layout) {
    NormalizeExtendedDisplayResolution(out.width, out.height, &out.width,
                                       &out.height);
    out.refresh_rate = NormalizeExtendedDisplayRefreshRate(out.refresh_rate);
    out.dpi_percent = NormalizeExtendedDisplayDpiPercent(out.dpi_percent);
    if (out.has_custom_position) {
      out.custom_left = ClampExtendedDisplayCustomCoord(out.custom_left);
      out.custom_top = ClampExtendedDisplayCustomCoord(out.custom_top);
    } else {
      out.custom_left = 0;
      out.custom_top = 0;
    }
  } else {
    out.width = 0;
    out.height = 0;
    out.refresh_rate = 0;
    out.dpi_percent = 0;
    out.has_custom_position = false;
    out.custom_left = 0;
    out.custom_top = 0;
  }
  return out;
}

inline bool ValidExtendedDisplayCommand(
    const ExtendedDisplayCommand& cmd) noexcept {
  if (!ValidExtendedDisplayAction(static_cast<int64_t>(cmd.action)) ||
      !ValidExtendedDisplayPlacement(static_cast<int64_t>(cmd.placement)) ||
      !ValidExtendedDisplayRequestId(cmd.request_id) ||
      !IsValidExtendedDisplayDpiPercent(cmd.dpi_percent)) {
    return false;
  }
  if (cmd.has_custom_position &&
      (!ValidExtendedDisplayCustomCoord(cmd.custom_left) ||
       !ValidExtendedDisplayCustomCoord(cmd.custom_top))) {
    return false;
  }
  if (cmd.action == ExtendedDisplayAction::start ||
      cmd.action == ExtendedDisplayAction::update_layout) {
    return ValidExtendedDisplayResolution(cmd.width, cmd.height) &&
           IsValidExtendedDisplayRefreshRate(cmd.refresh_rate);
  }
  const bool valid_dims = (cmd.width == 0 && cmd.height == 0) ||
                          ValidExtendedDisplayResolution(cmd.width, cmd.height);
  const bool valid_rate =
      cmd.refresh_rate == 0 || IsValidExtendedDisplayRefreshRate(cmd.refresh_rate);
  return valid_dims && valid_rate;
}

inline bool ValidExtendedDisplayStatus(
    const ExtendedDisplayStatus& status) noexcept {
  if (!ValidExtendedDisplayState(static_cast<int64_t>(status.state)) ||
      !ValidExtendedDisplayPlacement(static_cast<int64_t>(status.placement)) ||
      !ValidExtendedDisplayRequestId(status.request_id) ||
      !IsValidExtendedDisplayStatusDpiPercent(status.dpi_percent) ||
      status.reason.find('\0') != std::string::npos) {
    return false;
  }
  if (status.left < kMinExtendedDisplayCoord ||
      status.left > kMaxExtendedDisplayCoord ||
      status.top < kMinExtendedDisplayCoord ||
      status.top > kMaxExtendedDisplayCoord ||
      status.right < kMinExtendedDisplayCoord ||
      status.right > kMaxExtendedDisplayCoord ||
      status.bottom < kMinExtendedDisplayCoord ||
      status.bottom > kMaxExtendedDisplayCoord) {
    return false;
  }
  if (status.refresh_rate != 0 &&
      !IsValidExtendedDisplayRefreshRate(status.refresh_rate)) {
    return false;
  }
  if (status.state == ExtendedDisplayState::active) {
    if (!ValidExtendedDisplayResolution(status.applied_width,
                                        status.applied_height)) {
      return false;
    }
    const int64_t rect_w =
        static_cast<int64_t>(status.right) - static_cast<int64_t>(status.left);
    const int64_t rect_h =
        static_cast<int64_t>(status.bottom) - static_cast<int64_t>(status.top);
    if (rect_w <= 0 || rect_h <= 0 ||
        rect_w > static_cast<int64_t>(kMaxExtendedDisplayWidth) ||
        rect_h > static_cast<int64_t>(kMaxExtendedDisplayHeight)) {
      return false;
    }
    return true;
  }
  const bool valid_dims =
      (status.applied_width == 0 && status.applied_height == 0) ||
      ValidExtendedDisplayResolution(status.applied_width,
                                     status.applied_height);
  return valid_dims && status.right >= status.left &&
         status.bottom >= status.top;
}

// Pure cross-platform display geometry for extended-display placement.
struct DisplayRect {
  int left = 0;
  int top = 0;
  int right = 0;
  int bottom = 0;
  bool is_primary = false;

  constexpr int Width() const noexcept { return right - left; }
  constexpr int Height() const noexcept { return bottom - top; }
  constexpr bool Valid() const noexcept { return right > left && bottom > top; }
};

inline constexpr bool operator==(const DisplayRect& a,
                                 const DisplayRect& b) noexcept {
  return a.left == b.left && a.top == b.top && a.right == b.right &&
         a.bottom == b.bottom && a.is_primary == b.is_primary;
}

inline constexpr bool operator!=(const DisplayRect& a,
                                 const DisplayRect& b) noexcept {
  return !(a == b);
}

// Strict interior overlap check: displays touching along an edge do not overlap.
inline constexpr bool DisplayRectsOverlap(const DisplayRect& a,
                                          const DisplayRect& b) noexcept {
  return static_cast<int64_t>(a.left) < static_cast<int64_t>(b.right) &&
         static_cast<int64_t>(a.right) > static_cast<int64_t>(b.left) &&
         static_cast<int64_t>(a.top) < static_cast<int64_t>(b.bottom) &&
         static_cast<int64_t>(a.bottom) > static_cast<int64_t>(b.top);
}

// Computes a non-overlapping virtual-desktop rectangle for an extended display
// of size (width x height) placed relative to existing active displays.
// Prefers attaching flush to the primary display's requested edge centered on
// the primary display; if occupied by secondary displays, slides outward along
// the requested direction until clear (falling back to the overall bounding box
// edge), naturally supporting negative left/top coordinates.
inline DisplayRect ComputeExtendedDisplayPosition(
    const std::vector<DisplayRect>& existing_displays,
    ExtendedDisplayPlacement placement, int width, int height) {
  int norm_w = width;
  int norm_h = height;
  if (norm_w <= 0 || norm_h <= 0) {
    NormalizeExtendedDisplayResolution(width, height, &norm_w, &norm_h);
  }

  std::vector<DisplayRect> valid;
  valid.reserve(existing_displays.size());
  for (const auto& d : existing_displays) {
    if (d.Valid()) valid.push_back(d);
  }
  if (valid.empty()) {
    return DisplayRect{0, 0, norm_w, norm_h, false};
  }

  const DisplayRect* primary = nullptr;
  for (const auto& d : valid) {
    if (d.is_primary) {
      primary = &d;
      break;
    }
  }
  if (primary == nullptr) {
    for (const auto& d : valid) {
      if (d.left <= 0 && d.right > 0 && d.top <= 0 && d.bottom > 0) {
        primary = &d;
        break;
      }
    }
  }
  if (primary == nullptr) {
    primary = &valid.front();
  }

  int64_t min_left = valid.front().left;
  int64_t min_top = valid.front().top;
  int64_t max_right = valid.front().right;
  int64_t max_bottom = valid.front().bottom;
  for (const auto& d : valid) {
    min_left = (std::min)(min_left, static_cast<int64_t>(d.left));
    min_top = (std::min)(min_top, static_cast<int64_t>(d.top));
    max_right = (std::max)(max_right, static_cast<int64_t>(d.right));
    max_bottom = (std::max)(max_bottom, static_cast<int64_t>(d.bottom));
  }

  const int64_t pw =
      static_cast<int64_t>(primary->right) - static_cast<int64_t>(primary->left);
  const int64_t ph =
      static_cast<int64_t>(primary->bottom) - static_cast<int64_t>(primary->top);
  const int64_t center_x =
      static_cast<int64_t>(primary->left) + (pw - static_cast<int64_t>(norm_w)) / 2;
  const int64_t center_y =
      static_cast<int64_t>(primary->top) + (ph - static_cast<int64_t>(norm_h)) / 2;

  auto make_rect = [&](int64_t x, int64_t y) -> DisplayRect {
    return DisplayRect{static_cast<int>(x), static_cast<int>(y),
                       static_cast<int>(x + static_cast<int64_t>(norm_w)),
                       static_cast<int>(y + static_cast<int64_t>(norm_h)),
                       false};
  };

  auto overlaps_any = [&](const DisplayRect& candidate) -> bool {
    for (const auto& d : valid) {
      if (DisplayRectsOverlap(candidate, d)) return true;
    }
    return false;
  };

  DisplayRect candidate{};
  switch (placement) {
    case ExtendedDisplayPlacement::left:
      candidate = make_rect(static_cast<int64_t>(primary->left) - norm_w, center_y);
      break;
    case ExtendedDisplayPlacement::right:
      candidate = make_rect(static_cast<int64_t>(primary->right), center_y);
      break;
    case ExtendedDisplayPlacement::top:
      candidate = make_rect(center_x, static_cast<int64_t>(primary->top) - norm_h);
      break;
    case ExtendedDisplayPlacement::bottom:
      candidate = make_rect(center_x, static_cast<int64_t>(primary->bottom));
      break;
  }

  // Slide outward past any blocking displays along the requested axis so the
  // new display stays flush with the outer neighbor without gaps or overlaps.
  const std::size_t max_steps = valid.size() + 1;
  for (std::size_t step = 0; step < max_steps; ++step) {
    bool hit = false;
    int64_t next_x = candidate.left;
    int64_t next_y = candidate.top;
    for (const auto& d : valid) {
      if (!DisplayRectsOverlap(candidate, d)) continue;
      hit = true;
      switch (placement) {
        case ExtendedDisplayPlacement::left:
          next_x = (std::min)(next_x, static_cast<int64_t>(d.left) - norm_w);
          break;
        case ExtendedDisplayPlacement::right:
          next_x = (std::max)(next_x, static_cast<int64_t>(d.right));
          break;
        case ExtendedDisplayPlacement::top:
          next_y = (std::min)(next_y, static_cast<int64_t>(d.top) - norm_h);
          break;
        case ExtendedDisplayPlacement::bottom:
          next_y = (std::max)(next_y, static_cast<int64_t>(d.bottom));
          break;
      }
    }
    if (!hit) return candidate;
    candidate = make_rect(next_x, next_y);
  }

  if (!overlaps_any(candidate)) return candidate;

  // Guaranteed non-overlapping fallback at the overall bounding box edge.
  switch (placement) {
    case ExtendedDisplayPlacement::left:
      return make_rect(min_left - norm_w, center_y);
    case ExtendedDisplayPlacement::right:
      return make_rect(max_right, center_y);
    case ExtendedDisplayPlacement::top:
      return make_rect(center_x, min_top - norm_h);
    case ExtendedDisplayPlacement::bottom:
      return make_rect(center_x, max_bottom);
  }
  return make_rect(max_right, center_y);
}

// True when two non-overlapping rectangles share a positive-length horizontal
// or vertical edge segment so the cursor can traverse between them.
inline constexpr bool DisplayRectsTouchEdge(const DisplayRect& a,
                                            const DisplayRect& b) noexcept {
  if (DisplayRectsOverlap(a, b)) return false;
  const bool vertical_touch =
      (static_cast<int64_t>(a.right) == static_cast<int64_t>(b.left) ||
       static_cast<int64_t>(a.left) == static_cast<int64_t>(b.right)) &&
      ((std::min)(static_cast<int64_t>(a.bottom),
                  static_cast<int64_t>(b.bottom)) >
       (std::max)(static_cast<int64_t>(a.top), static_cast<int64_t>(b.top)));
  const bool horizontal_touch =
      (static_cast<int64_t>(a.bottom) == static_cast<int64_t>(b.top) ||
       static_cast<int64_t>(a.top) == static_cast<int64_t>(b.bottom)) &&
      ((std::min)(static_cast<int64_t>(a.right),
                  static_cast<int64_t>(b.right)) >
       (std::max)(static_cast<int64_t>(a.left), static_cast<int64_t>(b.left)));
  return vertical_touch || horizontal_touch;
}

// Resolves the target virtual-desktop rectangle for an extended display.
// When |has_custom_position| is true and the requested custom (left, top) does
// not overlap any existing display:
//  - If already flush against an existing display edge, preserves the exact
//    staggered coordinates verbatim.
//  - If detached (e.g. an existing physical monitor changed resolution), snaps
//    to the nearest non-overlapping display edge while keeping the stagger
//    offset along the perpendicular axis.
// Falls back to ComputeExtendedDisplayPosition if custom coordinates are absent,
// out of bounds, overlapping, or cannot snap without overlap.
inline DisplayRect ResolveExtendedDisplayTargetPosition(
    const std::vector<DisplayRect>& existing_displays,
    ExtendedDisplayPlacement placement, int width, int height,
    bool has_custom_position, int custom_left, int custom_top) {
  int norm_w = width;
  int norm_h = height;
  if (norm_w <= 0 || norm_h <= 0) {
    NormalizeExtendedDisplayResolution(width, height, &norm_w, &norm_h);
  }

  std::vector<DisplayRect> valid;
  valid.reserve(existing_displays.size());
  for (const auto& d : existing_displays) {
    if (d.Valid()) valid.push_back(d);
  }

  if (!has_custom_position || valid.empty() ||
      !ValidExtendedDisplayCustomCoord(custom_left) ||
      !ValidExtendedDisplayCustomCoord(custom_top)) {
    return ComputeExtendedDisplayPosition(valid, placement, norm_w, norm_h);
  }

  const int64_t w64 = static_cast<int64_t>(norm_w);
  const int64_t h64 = static_cast<int64_t>(norm_h);
  const int64_t min_coord = static_cast<int64_t>(kMinExtendedDisplayCoord);
  const int64_t max_coord = static_cast<int64_t>(kMaxExtendedDisplayCoord);

  auto make_valid_rect = [&](int64_t x, int64_t y, DisplayRect* out) -> bool {
    if (x < min_coord || x + w64 > max_coord || y < min_coord ||
        y + h64 > max_coord) {
      return false;
    }
    *out = DisplayRect{static_cast<int>(x), static_cast<int>(y),
                       static_cast<int>(x + w64), static_cast<int>(y + h64),
                       false};
    return true;
  };

  auto overlaps_any = [&](const DisplayRect& rect) -> bool {
    for (const auto& d : valid) {
      if (DisplayRectsOverlap(rect, d)) return true;
    }
    return false;
  };

  auto touches_any_edge = [&](const DisplayRect& rect) -> bool {
    for (const auto& d : valid) {
      if (DisplayRectsTouchEdge(rect, d)) return true;
    }
    return false;
  };

  DisplayRect candidate{};
  if (!make_valid_rect(static_cast<int64_t>(custom_left),
                       static_cast<int64_t>(custom_top), &candidate) ||
      overlaps_any(candidate)) {
    return ComputeExtendedDisplayPosition(valid, placement, norm_w, norm_h);
  }

  if (touches_any_edge(candidate)) {
    return candidate;
  }

  // Detached custom coordinates: snap flush to the nearest display edge while
  // preserving any stagger offset along the shared edge axis.
  auto snap_axis = [](int64_t pos, int64_t size, int64_t d_start,
                      int64_t d_end) -> int64_t {
    if (pos < d_end && pos + size > d_start) {
      return pos;
    }
    const int64_t d_size = d_end - d_start;
    const int64_t min_edge = (std::min)(size, d_size);
    const int64_t overlap = (std::min)(int64_t{64}, min_edge);
    if (pos + size <= d_start) {
      return d_start - size + overlap;
    }
    return d_end - overlap;
  };

  bool found_snap = false;
  DisplayRect best_snap{};
  int64_t best_dist_sq = (std::numeric_limits<int64_t>::max)();
  const int64_t req_x = static_cast<int64_t>(custom_left);
  const int64_t req_y = static_cast<int64_t>(custom_top);

  auto try_candidate = [&](int64_t sx, int64_t sy) {
    DisplayRect snapped{};
    if (!make_valid_rect(sx, sy, &snapped)) return;
    if (overlaps_any(snapped) || !touches_any_edge(snapped)) return;
    const int64_t dx = sx - req_x;
    const int64_t dy = sy - req_y;
    const int64_t dist_sq = dx * dx + dy * dy;
    if (!found_snap || dist_sq < best_dist_sq) {
      found_snap = true;
      best_snap = snapped;
      best_dist_sq = dist_sq;
    }
  };

  for (const auto& d : valid) {
    const int64_t d_left = static_cast<int64_t>(d.left);
    const int64_t d_top = static_cast<int64_t>(d.top);
    const int64_t d_right = static_cast<int64_t>(d.right);
    const int64_t d_bottom = static_cast<int64_t>(d.bottom);

    const int64_t snapped_y = snap_axis(req_y, h64, d_top, d_bottom);
    try_candidate(d_left - w64, snapped_y);
    try_candidate(d_right, snapped_y);

    const int64_t snapped_x = snap_axis(req_x, w64, d_left, d_right);
    try_candidate(snapped_x, d_top - h64);
    try_candidate(snapped_x, d_bottom);
  }

  if (found_snap) {
    return best_snap;
  }
  return ComputeExtendedDisplayPosition(valid, placement, norm_w, norm_h);
}

// Infers the coarse side placement (left/right/top/bottom) of |virtual_rect|
// relative to the primary display in |existing_displays|.
inline ExtendedDisplayPlacement InferExtendedDisplayPlacement(
    const std::vector<DisplayRect>& existing_displays,
    const DisplayRect& virtual_rect,
    ExtendedDisplayPlacement fallback = ExtendedDisplayPlacement::right) noexcept {
  if (!virtual_rect.Valid()) return fallback;

  const DisplayRect* primary = nullptr;
  for (const auto& d : existing_displays) {
    if (d.Valid() && d.is_primary) {
      primary = &d;
      break;
    }
  }
  if (primary == nullptr) {
    for (const auto& d : existing_displays) {
      if (d.Valid() && d.left <= 0 && d.right > 0 && d.top <= 0 && d.bottom > 0) {
        primary = &d;
        break;
      }
    }
  }
  if (primary == nullptr) {
    for (const auto& d : existing_displays) {
      if (d.Valid()) {
        primary = &d;
        break;
      }
    }
  }
  if (primary == nullptr) return fallback;

  const bool strictly_left = virtual_rect.right <= primary->left;
  const bool strictly_right = virtual_rect.left >= primary->right;
  const bool strictly_top = virtual_rect.bottom <= primary->top;
  const bool strictly_bottom = virtual_rect.top >= primary->bottom;
  const int separated_sides = (strictly_left ? 1 : 0) +
                              (strictly_right ? 1 : 0) +
                              (strictly_top ? 1 : 0) +
                              (strictly_bottom ? 1 : 0);
  if (separated_sides == 1) {
    if (strictly_left) return ExtendedDisplayPlacement::left;
    if (strictly_right) return ExtendedDisplayPlacement::right;
    if (strictly_top) return ExtendedDisplayPlacement::top;
    return ExtendedDisplayPlacement::bottom;
  }

  const int64_t dx2 = (static_cast<int64_t>(virtual_rect.left) +
                       static_cast<int64_t>(virtual_rect.right)) -
                      (static_cast<int64_t>(primary->left) +
                       static_cast<int64_t>(primary->right));
  const int64_t dy2 = (static_cast<int64_t>(virtual_rect.top) +
                       static_cast<int64_t>(virtual_rect.bottom)) -
                      (static_cast<int64_t>(primary->top) +
                       static_cast<int64_t>(primary->bottom));
  const int64_t span_x = (static_cast<int64_t>(primary->right) -
                          static_cast<int64_t>(primary->left)) +
                         (static_cast<int64_t>(virtual_rect.right) -
                          static_cast<int64_t>(virtual_rect.left));
  const int64_t span_y = (static_cast<int64_t>(primary->bottom) -
                          static_cast<int64_t>(primary->top)) +
                         (static_cast<int64_t>(virtual_rect.bottom) -
                          static_cast<int64_t>(virtual_rect.top));
  const int64_t abs_dx2 = dx2 >= 0 ? dx2 : -dx2;
  const int64_t abs_dy2 = dy2 >= 0 ? dy2 : -dy2;

  if (abs_dx2 == 0 && abs_dy2 == 0) return fallback;
  if (abs_dx2 * span_y >= abs_dy2 * span_x) {
    return dx2 < 0 ? ExtendedDisplayPlacement::left
                   : ExtendedDisplayPlacement::right;
  }
  return dy2 < 0 ? ExtendedDisplayPlacement::top
                 : ExtendedDisplayPlacement::bottom;
}

// Persistent crash-recovery record written before plugging an extended virtual
// display and removed on clean release.
struct ExtendedDisplayRecoveryRecord {
  uint32_t version = kExtendedDisplayRecoveryVersion;
  uint32_t owner_pid = 0;
  int plugged_count = 0;
  int32_t target_luid_high = 0;
  uint32_t target_luid_low = 0;
  uint32_t target_id = 0;
  bool via_helper = false;

  constexpr bool HasTarget() const noexcept {
    return target_luid_high != 0 || target_luid_low != 0 || target_id != 0;
  }
};

inline constexpr bool operator==(const ExtendedDisplayRecoveryRecord& a,
                                 const ExtendedDisplayRecoveryRecord& b) noexcept {
  return a.version == b.version && a.owner_pid == b.owner_pid &&
         a.plugged_count == b.plugged_count &&
         a.target_luid_high == b.target_luid_high &&
         a.target_luid_low == b.target_luid_low &&
         a.target_id == b.target_id && a.via_helper == b.via_helper;
}

inline constexpr bool operator!=(const ExtendedDisplayRecoveryRecord& a,
                                 const ExtendedDisplayRecoveryRecord& b) noexcept {
  return !(a == b);
}

inline std::string SerializeExtendedDisplayRecoveryRecord(
    const ExtendedDisplayRecoveryRecord& record) {
  std::string out;
  out.reserve(192);
  out += "{\"version\":";
  out += std::to_string(record.version);
  out += ",\"owner_pid\":";
  out += std::to_string(record.owner_pid);
  out += ",\"plugged_count\":";
  out += std::to_string(record.plugged_count);
  out += ",\"target_luid_high\":";
  out += std::to_string(record.target_luid_high);
  out += ",\"target_luid_low\":";
  out += std::to_string(record.target_luid_low);
  out += ",\"target_id\":";
  out += std::to_string(record.target_id);
  out += ",\"via_helper\":";
  out += record.via_helper ? "true" : "false";
  out += "}";
  return out;
}

namespace extended_display_json_detail {

struct Parser {
  const char* data = nullptr;
  std::size_t size = 0;
  std::size_t pos = 0;

  void SkipWs() noexcept {
    while (pos < size) {
      const char ch = data[pos];
      if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n') {
        ++pos;
      } else {
        break;
      }
    }
  }

  bool Consume(char expected) noexcept {
    SkipWs();
    if (pos < size && data[pos] == expected) {
      ++pos;
      return true;
    }
    return false;
  }

  bool ParseString(std::string* out) {
    SkipWs();
    if (pos >= size || data[pos] != '"') return false;
    ++pos;
    if (out != nullptr) out->clear();
    while (pos < size) {
      const unsigned char ch = static_cast<unsigned char>(data[pos++]);
      if (ch == '"') return true;
      if (ch < 0x20u) return false;
      if (ch == '\\') {
        if (pos >= size) return false;
        const char esc = data[pos++];
        char decoded = '\0';
        switch (esc) {
          case '"':
            decoded = '"';
            break;
          case '\\':
            decoded = '\\';
            break;
          case '/':
            decoded = '/';
            break;
          case 'b':
            decoded = '\b';
            break;
          case 'f':
            decoded = '\f';
            break;
          case 'n':
            decoded = '\n';
            break;
          case 'r':
            decoded = '\r';
            break;
          case 't':
            decoded = '\t';
            break;
          case 'u': {
            if (pos + 4 > size) return false;
            for (int i = 0; i < 4; ++i) {
              const unsigned char h = static_cast<unsigned char>(data[pos++]);
              const bool is_hex = (h >= '0' && h <= '9') ||
                                  (h >= 'a' && h <= 'f') ||
                                  (h >= 'A' && h <= 'F');
              if (!is_hex) return false;
            }
            if (out != nullptr) out->push_back('?');
            continue;
          }
          default:
            return false;
        }
        if (out != nullptr) out->push_back(decoded);
      } else {
        if (out != nullptr) out->push_back(static_cast<char>(ch));
      }
    }
    return false;
  }

  bool ParseBool(bool* out) noexcept {
    SkipWs();
    if (pos + 4 <= size && data[pos] == 't' && data[pos + 1] == 'r' &&
        data[pos + 2] == 'u' && data[pos + 3] == 'e') {
      pos += 4;
      if (out != nullptr) *out = true;
      return true;
    }
    if (pos + 5 <= size && data[pos] == 'f' && data[pos + 1] == 'a' &&
        data[pos + 2] == 'l' && data[pos + 3] == 's' && data[pos + 4] == 'e') {
      pos += 5;
      if (out != nullptr) *out = false;
      return true;
    }
    return false;
  }

  bool ParseInt64(int64_t* out) noexcept {
    SkipWs();
    if (pos >= size) return false;
    const std::size_t start = pos;
    if (data[pos] == '-') ++pos;
    if (pos >= size || data[pos] < '0' || data[pos] > '9') return false;
    if (data[pos] == '0') {
      ++pos;
      if (pos < size && data[pos] >= '0' && data[pos] <= '9') return false;
    } else {
      while (pos < size && data[pos] >= '0' && data[pos] <= '9') ++pos;
    }
    if (pos < size &&
        (data[pos] == '.' || data[pos] == 'e' || data[pos] == 'E')) {
      return false;
    }
    int64_t parsed = 0;
    const auto res = std::from_chars(data + start, data + pos, parsed);
    if (res.ec != std::errc{} || res.ptr != data + pos) return false;
    if (out != nullptr) *out = parsed;
    return true;
  }

  bool ParseUint64(uint64_t* out) noexcept {
    SkipWs();
    if (pos >= size || data[pos] == '-') return false;
    const std::size_t start = pos;
    if (data[pos] < '0' || data[pos] > '9') return false;
    if (data[pos] == '0') {
      ++pos;
      if (pos < size && data[pos] >= '0' && data[pos] <= '9') return false;
    } else {
      while (pos < size && data[pos] >= '0' && data[pos] <= '9') ++pos;
    }
    if (pos < size &&
        (data[pos] == '.' || data[pos] == 'e' || data[pos] == 'E')) {
      return false;
    }
    uint64_t parsed = 0;
    const auto res = std::from_chars(data + start, data + pos, parsed);
    if (res.ec != std::errc{} || res.ptr != data + pos) return false;
    if (out != nullptr) *out = parsed;
    return true;
  }

  bool SkipNumber() noexcept {
    SkipWs();
    if (pos >= size) return false;
    if (data[pos] == '-') ++pos;
    if (pos >= size || data[pos] < '0' || data[pos] > '9') return false;
    if (data[pos] == '0') {
      ++pos;
      if (pos < size && data[pos] >= '0' && data[pos] <= '9') return false;
    } else {
      while (pos < size && data[pos] >= '0' && data[pos] <= '9') ++pos;
    }
    if (pos < size && data[pos] == '.') {
      ++pos;
      if (pos >= size || data[pos] < '0' || data[pos] > '9') return false;
      while (pos < size && data[pos] >= '0' && data[pos] <= '9') ++pos;
    }
    if (pos < size && (data[pos] == 'e' || data[pos] == 'E')) {
      ++pos;
      if (pos < size && (data[pos] == '+' || data[pos] == '-')) ++pos;
      if (pos >= size || data[pos] < '0' || data[pos] > '9') return false;
      while (pos < size && data[pos] >= '0' && data[pos] <= '9') ++pos;
    }
    return true;
  }

  bool SkipValue(std::size_t depth) {
    if (depth > kMaxExtendedDisplayRecoveryJsonDepth) return false;
    SkipWs();
    if (pos >= size) return false;
    const char ch = data[pos];
    if (ch == '"') return ParseString(nullptr);
    if (ch == 't' || ch == 'f') return ParseBool(nullptr);
    if (ch == 'n') {
      if (pos + 4 <= size && data[pos] == 'n' && data[pos + 1] == 'u' &&
          data[pos + 2] == 'l' && data[pos + 3] == 'l') {
        pos += 4;
        return true;
      }
      return false;
    }
    if (ch == '-' || (ch >= '0' && ch <= '9')) return SkipNumber();
    if (ch == '[') {
      if (depth + 1 > kMaxExtendedDisplayRecoveryJsonDepth) return false;
      ++pos;
      SkipWs();
      if (pos < size && data[pos] == ']') {
        ++pos;
        return true;
      }
      while (true) {
        if (!SkipValue(depth + 1)) return false;
        SkipWs();
        if (pos >= size) return false;
        if (data[pos] == ']') {
          ++pos;
          return true;
        }
        if (data[pos] != ',') return false;
        ++pos;
      }
    }
    if (ch == '{') {
      if (depth + 1 > kMaxExtendedDisplayRecoveryJsonDepth) return false;
      ++pos;
      SkipWs();
      if (pos < size && data[pos] == '}') {
        ++pos;
        return true;
      }
      while (true) {
        if (!ParseString(nullptr)) return false;
        if (!Consume(':')) return false;
        if (!SkipValue(depth + 1)) return false;
        SkipWs();
        if (pos >= size) return false;
        if (data[pos] == '}') {
          ++pos;
          return true;
        }
        if (data[pos] != ',') return false;
        ++pos;
      }
    }
    return false;
  }
};

}  // namespace extended_display_json_detail

inline bool ParseExtendedDisplayRecoveryRecord(
    const std::string& json_text, ExtendedDisplayRecoveryRecord* out) {
  if (out == nullptr || json_text.empty() ||
      json_text.size() > kMaxExtendedDisplayRecoveryJsonBytes ||
      json_text.find('\0') != std::string::npos) {
    return false;
  }

  extended_display_json_detail::Parser parser{json_text.data(),
                                              json_text.size(), 0};
  if (!parser.Consume('{')) return false;

  ExtendedDisplayRecoveryRecord parsed{};
  bool has_version = false;
  bool has_owner_pid = false;
  bool has_plugged_count = false;

  parser.SkipWs();
  if (parser.pos < parser.size && parser.data[parser.pos] == '}') {
    return false;
  }

  while (true) {
    std::string key;
    if (!parser.ParseString(&key) || !parser.Consume(':')) return false;
    if (key == "version") {
      uint64_t v = 0;
      if (!parser.ParseUint64(&v) ||
          v != static_cast<uint64_t>(kExtendedDisplayRecoveryVersion)) {
        return false;
      }
      parsed.version = static_cast<uint32_t>(v);
      has_version = true;
    } else if (key == "owner_pid") {
      uint64_t v = 0;
      if (!parser.ParseUint64(&v) ||
          v > static_cast<uint64_t>((std::numeric_limits<uint32_t>::max)())) {
        return false;
      }
      parsed.owner_pid = static_cast<uint32_t>(v);
      has_owner_pid = true;
    } else if (key == "plugged_count") {
      uint64_t v = 0;
      if (!parser.ParseUint64(&v) ||
          v > static_cast<uint64_t>(kMaxExtendedDisplayCount)) {
        return false;
      }
      parsed.plugged_count = static_cast<int>(v);
      has_plugged_count = true;
    } else if (key == "target_luid_high") {
      int64_t v = 0;
      if (!parser.ParseInt64(&v) ||
          v < static_cast<int64_t>((std::numeric_limits<int32_t>::min)()) ||
          v > static_cast<int64_t>((std::numeric_limits<int32_t>::max)())) {
        return false;
      }
      parsed.target_luid_high = static_cast<int32_t>(v);
    } else if (key == "target_luid_low") {
      uint64_t v = 0;
      if (!parser.ParseUint64(&v) ||
          v > static_cast<uint64_t>((std::numeric_limits<uint32_t>::max)())) {
        return false;
      }
      parsed.target_luid_low = static_cast<uint32_t>(v);
    } else if (key == "target_id") {
      uint64_t v = 0;
      if (!parser.ParseUint64(&v) ||
          v > static_cast<uint64_t>((std::numeric_limits<uint32_t>::max)())) {
        return false;
      }
      parsed.target_id = static_cast<uint32_t>(v);
    } else if (key == "via_helper") {
      bool v = false;
      if (!parser.ParseBool(&v)) return false;
      parsed.via_helper = v;
    } else {
      if (!parser.SkipValue(1)) return false;
    }

    parser.SkipWs();
    if (parser.pos >= parser.size) return false;
    if (parser.data[parser.pos] == '}') {
      ++parser.pos;
      break;
    }
    if (parser.data[parser.pos] != ',') return false;
    ++parser.pos;
  }

  parser.SkipWs();
  if (parser.pos != parser.size) return false;
  if (!has_version || !has_owner_pid || !has_plugged_count) return false;

  *out = parsed;
  return true;
}

}  // namespace crossdesk

#endif  // _EXTENDED_DISPLAY_PROTOCOL_H_
