/*
 * @Author: DI JUNKUN
 * @Date: 2026-12-25
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _SCK_CAPTURE_POLICY_H_
#define _SCK_CAPTURE_POLICY_H_

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace crossdesk {

// Pure C++ decision policies for macOS ScreenCaptureKit stream lifecycle,
// health monitoring, and privacy transitions (kept free of Objective-C types
// so the state machine can be unit-tested across platforms).

inline constexpr int kSckStreamQueueDepth = 6;
inline constexpr auto kSckConfigurationTimeout = std::chrono::milliseconds(4000);
inline constexpr auto kSckRealFrameTimeout = std::chrono::milliseconds(2800);
inline constexpr auto kSckSuspendedTimeout = std::chrono::milliseconds(2800);
inline constexpr auto kSckIdleRefreshInterval = std::chrono::seconds(1);
inline constexpr auto kSckIdlePromoteDelay = std::chrono::milliseconds(120);
inline constexpr auto kSckPrivacyExitWakeGrace = std::chrono::seconds(3);

// Never reuse an existing SCStream across different displays (including
// virtual <-> physical privacy transitions), display <-> window switches,
// or RemoteApp single-window (`desktopIndependentWindow`) <-> popup-family
// (`display + includingWindows`) transitions.
// macOS SCStream updateContentFilter: across SCDisplay or filter-type
// boundaries can succeed with nil error while permanently stalling frame
// delivery at 0~1fps.
inline bool ShouldRebuildSckStream(bool has_stream,
                                   uint32_t applied_display_id,
                                   uint32_t target_display_id,
                                   uint64_t applied_window_id,
                                   uint64_t target_window_id,
                                   bool applied_popup_filter_active,
                                   bool target_popup_filter_active) {
  if (!has_stream) return true;
  if (applied_popup_filter_active != target_popup_filter_active) {
    return true;
  }
  if (target_window_id != 0) {
    if (applied_window_id != target_window_id) return true;
    if (target_popup_filter_active) {
      return applied_display_id == 0 || target_display_id == 0 ||
             applied_display_id != target_display_id;
    }
    return applied_display_id != 0;
  }
  return applied_window_id != 0 || applied_display_id == 0 ||
         applied_display_id != target_display_id;
}

inline bool ShouldRebuildSckStream(bool has_stream,
                                   uint32_t applied_display_id,
                                   uint32_t target_display_id,
                                   uint64_t applied_window_id,
                                   uint64_t target_window_id) {
  return ShouldRebuildSckStream(has_stream, applied_display_id,
                                target_display_id, applied_window_id,
                                target_window_id, false, false);
}

enum class SckPopupFilterTransition : uint8_t {
  kNoChange = 0,
  kUpdateInPlace = 1,
  kRebuildStream = 2,
};

struct SckAppliedPopupSignature {
  bool applied_popup_filter_active = false;
  uint32_t applied_display_id = 0;
  uint64_t applied_window_id = 0;
  std::vector<uint64_t> applied_popup_window_ids;
  int source_left = 0;
  int source_top = 0;
  int source_width = 0;
  int source_height = 0;
  int pixel_width = 0;
  int pixel_height = 0;
};

// Evaluates whether a RemoteApp SCStream filter/configuration transition can
// be skipped, applied in-place on the same SCDisplay, or requires tearing down
// and rebuilding SCStream.
inline SckPopupFilterTransition EvaluateSckPopupFilterTransition(
    bool has_stream, const SckAppliedPopupSignature& applied,
    const SckAppliedPopupSignature& desired) {
  if (ShouldRebuildSckStream(has_stream, applied.applied_display_id,
                             desired.applied_display_id,
                             applied.applied_window_id,
                             desired.applied_window_id,
                             applied.applied_popup_filter_active,
                             desired.applied_popup_filter_active)) {
    return SckPopupFilterTransition::kRebuildStream;
  }
  const bool same_ids =
      applied.applied_popup_window_ids == desired.applied_popup_window_ids;
  const bool same_rect = applied.source_left == desired.source_left &&
                         applied.source_top == desired.source_top &&
                         applied.source_width == desired.source_width &&
                         applied.source_height == desired.source_height;
  const bool same_pixels = applied.pixel_width == desired.pixel_width &&
                           applied.pixel_height == desired.pixel_height;
  if (same_ids && same_rect && same_pixels) {
    return SckPopupFilterTransition::kNoChange;
  }
  return SckPopupFilterTransition::kUpdateInPlace;
}

enum class SckCaptureHealthAction : uint8_t {
  kNone = 0,
  kRetryRecovery = 1,
  kRecoverConfigTimeout = 2,
  kRecoverNoRealFrame = 3,
  kRecoverSuspended = 4,
  kDeliverIdleImage = 5,
};

struct SckCaptureHealthInput {
  using TimePoint = std::chrono::steady_clock::time_point;

  bool recovery_pending = false;
  bool configuration_in_flight = false;
  bool stream_running = false;
  bool received_real_frame = false;
  bool awaiting_recovery_filter = false;
  bool window_minimized = false;
  bool has_idle_image = false;
  bool filter_revision_matches = true;

  TimePoint now{};
  TimePoint next_recovery{};
  TimePoint configuration_started{};
  TimePoint capture_attempt_started{};
  TimePoint last_reconfigure_time{};
  TimePoint last_real_frame_time{};
  TimePoint last_delivery{};
  TimePoint suspended_since{};
};

// Evaluates capture stream health while strictly separating real SCK
// SCFrameStatusComplete arrivals (`last_real_frame_time`) from synthetic
// idle keepalive deliveries (`last_delivery`).
inline SckCaptureHealthAction EvaluateSckCaptureHealth(
    const SckCaptureHealthInput& in) {
  using TimePoint = SckCaptureHealthInput::TimePoint;

  if (in.recovery_pending) {
    return in.now >= in.next_recovery ? SckCaptureHealthAction::kRetryRecovery
                                      : SckCaptureHealthAction::kNone;
  }

  if (in.configuration_in_flight &&
      in.configuration_started != TimePoint{} &&
      (in.now - in.configuration_started) >= kSckConfigurationTimeout) {
    return SckCaptureHealthAction::kRecoverConfigTimeout;
  }

  if (!in.window_minimized) {
    TimePoint wait_anchor = in.capture_attempt_started;
    if (in.last_reconfigure_time > wait_anchor) {
      wait_anchor = in.last_reconfigure_time;
    }
    const bool has_fresh_real_frame =
        in.received_real_frame && in.last_real_frame_time != TimePoint{} &&
        (wait_anchor == TimePoint{} || in.last_real_frame_time >= wait_anchor);

    // Even when `has_idle_image` is true and `last_delivery` is fresh, a
    // started/reconfigured stream that delivers zero real SCFrameStatusComplete
    // frames within kSckRealFrameTimeout must be torn down and rebuilt.
    if ((!in.stream_running || !has_fresh_real_frame) &&
        wait_anchor != TimePoint{} &&
        (in.now - wait_anchor) >= kSckRealFrameTimeout) {
      return SckCaptureHealthAction::kRecoverNoRealFrame;
    }

    if (in.suspended_since != TimePoint{} &&
        (in.now - in.suspended_since) >= kSckSuspendedTimeout) {
      return SckCaptureHealthAction::kRecoverSuspended;
    }

    if (in.stream_running && !in.configuration_in_flight &&
        !in.awaiting_recovery_filter && in.has_idle_image &&
        has_fresh_real_frame && in.filter_revision_matches &&
        (in.last_delivery == TimePoint{} ||
         (in.now - in.last_delivery) >= kSckIdleRefreshInterval)) {
      return SckCaptureHealthAction::kDeliverIdleImage;
    }
  }

  return SckCaptureHealthAction::kNone;
}

struct SckPrivacyChangeEffect {
  bool interrupt_recovery_backoff = false;
  bool clear_awaiting_recovery_filter = false;
  bool stop_retiring_virtual_stream = false;
  bool enter_privacy_exit_grace = false;
};

// Decides how CrossDeskPrivacyCoversChanged updates capturer recovery state so
// privacy transitions are never swallowed by `recovery_pending_` backoff or
// blocked by a stale `awaiting_recovery_filter_`.
inline SckPrivacyChangeEffect EvaluatePrivacyCoversChanged(
    bool capture_requested, bool recovery_pending, bool awaiting_recovery_filter,
    bool capturing_privacy_display, bool has_active_covers_or_cursor,
    uint32_t display_off_target, bool applied_stream_is_privacy_virtual) {
  SckPrivacyChangeEffect effect{};
  if (!capture_requested) return effect;

  if (recovery_pending) {
    effect.interrupt_recovery_backoff = true;
  }
  if (awaiting_recovery_filter && !has_active_covers_or_cursor &&
      display_off_target == 0) {
    effect.clear_awaiting_recovery_filter = true;
  }
  if (capturing_privacy_display && display_off_target == 0) {
    effect.enter_privacy_exit_grace = true;
    if (applied_stream_is_privacy_virtual) {
      effect.stop_retiring_virtual_stream = true;
    }
  }
  return effect;
}

// Protects both built-in panels and waking external secondary monitors from
// immediately falling back to the primary display during display-off exit.
inline bool ShouldWaitForWakingDisplay(
    bool current_display_online, bool current_display_builtin,
    std::chrono::steady_clock::time_point now,
    std::chrono::steady_clock::time_point privacy_exit_grace_until) {
  if (!current_display_online) return false;
  if (current_display_builtin) return true;
  return privacy_exit_grace_until != std::chrono::steady_clock::time_point{} &&
         now < privacy_exit_grace_until;
}

// Numeric values matching macOS 15+ SCCaptureDynamicRange so compilation stays
// 100% compatible with both macOS 14 and macOS 15+ SDKs.
inline constexpr int64_t kSckDynamicRangeSdr = 0;
inline constexpr int64_t kSckDynamicRangeHdrLocalDisplay = 1;
inline constexpr int64_t kSckDynamicRangeHdrCanonicalDisplay = 2;
inline constexpr double kMacEdrHeadroomThreshold = 1.05;

struct MacDisplayHdrMetrics {
  bool is_hdr = false;
  uint16_t max_cll = 0;
  uint16_t max_fall = 0;
  uint32_t max_display_mastering_luminance = 0;
  uint32_t min_display_mastering_luminance = 0;
};

// Derives static HDR10 mastering/CLL estimates from AppKit NSScreen EDR
// headroom values cached on the main thread. Returns is_hdr=false for SDR
// panels or invalid/NaN values.
inline MacDisplayHdrMetrics ComputeMacHdrMetadataFromHeadroom(
    double current_edr_headroom, double potential_edr_headroom,
    double reference_edr_headroom = 0.0) {
  MacDisplayHdrMetrics out{};
  const auto sanitize = [](double v) -> double {
    return (std::isfinite(v) && v > 0.0) ? v : 0.0;
  };
  const double cur = sanitize(current_edr_headroom);
  const double pot = sanitize(potential_edr_headroom);
  const double ref = sanitize(reference_edr_headroom);
  const double max_headroom = std::max(cur, std::max(pot, ref));
  if (max_headroom <= kMacEdrHeadroomThreshold) {
    return out;
  }

  // Prefer live/reference headroom when available; fall back to potential
  // headroom (e.g. when XDR brightness temporarily reduces current headroom).
  const double effective =
      ref > kMacEdrHeadroomThreshold
          ? ref
          : (cur > kMacEdrHeadroomThreshold ? cur : pot);
  const long peak_raw = std::lround(effective * 100.0);
  const uint32_t peak_nits =
      static_cast<uint32_t>(std::clamp<long>(peak_raw, 400L, 1600L));
  out.is_hdr = true;
  out.max_display_mastering_luminance = peak_nits;
  out.min_display_mastering_luminance = 50u;  // 0.005 nits (10^-4 cd/m^2)
  out.max_cll = static_cast<uint16_t>(peak_nits);
  out.max_fall = static_cast<uint16_t>(
      std::min<uint32_t>(peak_nits, std::max<uint32_t>(200u, peak_nits / 2u)));
  return out;
}

struct SckHdrCaptureInput {
  bool os_supports_hdr_dynamic_range = false;
  bool display_is_hdr = false;
  bool client_requested_hdr = false;
  bool target_is_window = false;
  bool runtime_hdr_failed = false;
};

struct SckHdrCaptureDecision {
  bool use_hdr_10bit = false;
  int64_t dynamic_range = kSckDynamicRangeSdr;
  bool fallback_to_sdr = false;
};

// Decides whether ScreenCaptureKit should configure macOS 15+ HDRLocalDisplay
// with 10-bit 4:2:0 video range or fall back cleanly to 8-bit SDR.
inline SckHdrCaptureDecision EvaluateSckHdrCapturePolicy(
    const SckHdrCaptureInput& in) {
  SckHdrCaptureDecision out{};
  if (!in.client_requested_hdr) {
    return out;
  }
  if (!in.os_supports_hdr_dynamic_range || !in.display_is_hdr ||
      in.target_is_window || in.runtime_hdr_failed) {
    out.fallback_to_sdr = true;
    return out;
  }
  out.use_hdr_10bit = true;
  out.dynamic_range = kSckDynamicRangeHdrLocalDisplay;
  return out;
}

// Rebuilds SCStream cleanly whenever toggling between 8-bit SDR and 10-bit HDR
// so ScreenCaptureKit allocates a fresh IOSurface pool and color attachments.
inline bool ShouldRebuildSckStreamForDynamicRange(bool has_stream,
                                                  bool applied_hdr_10bit,
                                                  bool desired_hdr_10bit) {
  return !has_stream || (applied_hdr_10bit != desired_hdr_10bit);
}

// Returns packed row byte width for bi-planar 4:2:0 CVPixelBuffers:
// 8-bit NV12 uses 1 byte per component (Y=width, UV=width);
// 10-bit P010/'x420'/'xf20' uses 2 bytes per component (Y=width*2, UV=width*2).
inline size_t ComputeBiPlanarRowBytes(size_t width, bool is_10bit) {
  return width * (is_10bit ? size_t{2} : size_t{1});
}

}  // namespace crossdesk

#endif  // _SCK_CAPTURE_POLICY_H_
