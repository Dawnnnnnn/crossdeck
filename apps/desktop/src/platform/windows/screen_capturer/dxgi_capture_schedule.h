/*
 * @Author: DI JUNKUN
 * @Date: 2026-12-05
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _DXGI_CAPTURE_SCHEDULE_H_
#define _DXGI_CAPTURE_SCHEDULE_H_

#include <algorithm>
#include <chrono>
#include <cstdint>

namespace crossdesk {

enum class DxgiAcquireOutcome {
  kNone,         // Initial iteration, after pause, or after duplication rebuild.
  kPresented,    // Desktop present acquired.
  kTimeout,      // DXGI_ERROR_WAIT_TIMEOUT (desktop unchanged).
  kCursorFrame,  // Cached pixels published for a cursor change.
  kCursorOnly,   // Pointer-only update that did not publish a new frame.
  kError,        // Acquire failure or backend recovery.
};

enum class DxgiPaceMode {
  kNone,         // Enter AcquireNextFrame immediately (event-driven wake).
  kMinInterval,  // Wait until last_sample + min_interval, then block in acquire.
  kFullFrame,    // Rate-limit via full CaptureFramePacer::Wait(last_sample, fps).
};

struct DxgiPacePlan {
  DxgiPaceMode mode = DxgiPaceMode::kNone;
  std::chrono::nanoseconds min_interval{0};
};

struct DxgiAcquireTimeoutInput {
  using Clock = std::chrono::steady_clock;

  DxgiAcquireOutcome last_outcome = DxgiAcquireOutcome::kNone;
  bool has_pending_readback = false;
  bool cached_frame_valid = false;
  bool final_refresh_pending = false;

  Clock::time_point now{};
  Clock::time_point next_topology_check{};
  Clock::time_point last_delivery{};
  std::chrono::milliseconds final_refresh_delay{67};
  std::chrono::milliseconds idle_refresh_interval{1000};
};

struct DxgiReadbackWaitInput {
  using Clock = std::chrono::steady_clock;

  bool has_pending_readback = false;
  Clock::time_point now{};
  Clock::time_point last_sample{};
  DxgiPacePlan pace_plan{};
};

namespace detail {

inline uint32_t CeilDurationToMs(std::chrono::nanoseconds remaining) {
  if (remaining <= std::chrono::nanoseconds::zero()) return 0;
  const int64_t ms = (remaining.count() + 999999LL) / 1000000LL;
  return static_cast<uint32_t>((std::min)(ms, int64_t{UINT32_MAX}));
}

}  // namespace detail

// Check control requests, software cursor changes and demand between waits.
inline constexpr uint32_t kDxgiMaxAcquireTimeoutMs = 16;
inline constexpr uint32_t kDxgiPendingReadbackRetryMs = 1;
// Small post-VSync settle margin used only when anchoring to a real
// LastPresentTime across multi-refresh steps (e.g. 119.88Hz@60fps) so slight
// timer earliness or fractional refresh rates do not grab the previous VSync.
inline constexpr std::chrono::microseconds kDxgiMultiRefreshSettleMargin{500};

inline int ComputeDxgiRefreshStep(int target_fps, int display_refresh_hz) {
  const int clamped_fps = (std::clamp)(target_fps > 0 ? target_fps : 30, 1, 1000);
  if (display_refresh_hz <= 0 || clamped_fps >= display_refresh_hz) return 1;
  // Add a +2 Hz tolerance so Windows' truncated integer refresh reports
  // (e.g. 119 Hz for 119.88 Hz, 239 Hz for 239.76 Hz) map to their exact
  // integer VSync divisor instead of falling back to 1x refresh.
  return (std::max)(1, (display_refresh_hz + 2) / clamped_fps);
}

inline DxgiPacePlan ComputeDxgiPacePlan(DxgiAcquireOutcome last_outcome,
                                        int target_fps,
                                        int display_refresh_hz) {
  const int clamped_fps = (std::clamp)(target_fps > 0 ? target_fps : 30, 1, 1000);
  const auto frame_interval =
      std::chrono::nanoseconds(1000000000LL / clamped_fps);

  switch (last_outcome) {
    case DxgiAcquireOutcome::kNone:
    case DxgiAcquireOutcome::kTimeout:
    case DxgiAcquireOutcome::kError:
      return {DxgiPaceMode::kNone, std::chrono::nanoseconds::zero()};

    case DxgiAcquireOutcome::kCursorFrame:
      // Pointer updates can arrive more frequently than display presents.
      return {DxgiPaceMode::kFullFrame, frame_interval};

    case DxgiAcquireOutcome::kCursorOnly: {
      // Avoid spinning on high-polling-rate mice while keeping subsequent
      // desktop-change wakeups low-latency.
      const auto cursor_floor = (std::min)(
          frame_interval / 2,
          std::chrono::duration_cast<std::chrono::nanoseconds>(
              std::chrono::milliseconds(4)));
      return {DxgiPaceMode::kMinInterval, cursor_floor};
    }

    case DxgiAcquireOutcome::kPresented:
      if (display_refresh_hz > 0) {
        // When streaming at or above the output's native refresh rate (e.g.
        // 60 Hz @ 60 fps or 144 Hz @ 144 fps), let DWM VSync pace frames via
        // blocking AcquireNextFrame while keeping an 85% min-interval guard
        // against misbehaving virtual display drivers.
        if (clamped_fps >= display_refresh_hz) {
          return {DxgiPaceMode::kMinInterval, frame_interval * 85 / 100};
        }
        // On higher-refresh outputs (e.g. 75/120/144/240 Hz at 60 fps), stay
        // phase-aligned to native display refreshes via kMinInterval instead
        // of sleeping a free-running full frame interval (which drifts against
        // VSync and stalls frames by 0..1/refresh_hz).
        const auto refresh_interval =
            std::chrono::nanoseconds(1000000000LL / display_refresh_hz);
        const int refresh_step =
            ComputeDxgiRefreshStep(clamped_fps, display_refresh_hz);
        if (refresh_step <= 1) {
          // Nearby refresh rate (e.g. 75 Hz @ 60 fps, 144 Hz @ 120 fps):
          // enter blocking AcquireNextFrame just before the next native VSync.
          return {DxgiPaceMode::kMinInterval, refresh_interval * 85 / 100};
        }
        // Multi-refresh divisor (e.g. 120/144/240 Hz @ 60 fps): wake on an
        // integer multiple of the display's native refresh cadence.
        return {DxgiPaceMode::kMinInterval, refresh_interval * refresh_step};
      }
      // When the output refresh rate is unknown, fall back to full-frame
      // pacing so DXGI coalesces intermediate updates cleanly.
      return {DxgiPaceMode::kFullFrame, frame_interval};
  }
  return {DxgiPaceMode::kNone, std::chrono::nanoseconds::zero()};
}

// Anchors the pacing timestamp to DXGI's real DWM present QPC timestamp when
// valid, eliminating phase drift between the capture loop and display VSync.
inline std::chrono::steady_clock::time_point ComputeDxgiPresentAnchor(
    std::chrono::steady_clock::time_point acquire_time, int64_t present_qpc,
    int64_t now_qpc, int64_t qpc_freq, int target_fps,
    bool* anchored = nullptr) {
  if (anchored) *anchored = false;
  if (present_qpc <= 0 || qpc_freq <= 0 || now_qpc < present_qpc) {
    return acquire_time;
  }
  const int64_t delta_ticks = now_qpc - present_qpc;
  const int64_t whole_sec = delta_ticks / qpc_freq;
  if (whole_sec > 1) return acquire_time;
  const int64_t rem_ticks = delta_ticks % qpc_freq;
  const int64_t age_ns =
      whole_sec * 1000000000LL + (rem_ticks * 1000000000LL) / qpc_freq;
  const int clamped_fps = (std::clamp)(target_fps > 0 ? target_fps : 30, 1, 1000);
  const int64_t max_valid_age_ns = 1000000000LL / clamped_fps;
  if (age_ns < 0 || age_ns > max_valid_age_ns) return acquire_time;
  if (anchored) *anchored = true;
  return acquire_time - std::chrono::nanoseconds(age_ns);
}

// Computes the wake deadline for kMinInterval pacing. When anchored to a real
// VSync timestamp across a multi-refresh divisor, add a tiny settle margin so
// the target VSync has already landed and coalesced any intermediate present.
inline std::chrono::steady_clock::time_point ComputeDxgiMinIntervalDeadline(
    std::chrono::steady_clock::time_point last_sample, bool sample_anchored,
    const DxgiPacePlan& pace_plan, int target_fps, int display_refresh_hz) {
  auto deadline = last_sample + pace_plan.min_interval;
  if (sample_anchored && display_refresh_hz > 0 &&
      ComputeDxgiRefreshStep(target_fps, display_refresh_hz) >= 2) {
    const auto refresh_interval =
        std::chrono::nanoseconds(1000000000LL / display_refresh_hz);
    const auto settle = (std::min)(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            kDxgiMultiRefreshSettleMargin),
        refresh_interval / 4);
    deadline += settle;
  }
  return deadline;
}

// Returns the short wait before retrying a non-blocking staging Map while
// staying within the current frame's pacing window. Returns zero once nothing
// is pending or the pacing deadline has elapsed so AcquireNextFrame can run.
inline std::chrono::nanoseconds ComputeDxgiPendingReadbackWait(
    const DxgiReadbackWaitInput& in) {
  if (!in.has_pending_readback) return std::chrono::nanoseconds::zero();
  const auto retry = std::chrono::duration_cast<std::chrono::nanoseconds>(
      std::chrono::milliseconds(kDxgiPendingReadbackRetryMs));
  if (in.last_sample == DxgiReadbackWaitInput::Clock::time_point{} ||
      in.pace_plan.mode == DxgiPaceMode::kNone ||
      in.pace_plan.min_interval <= std::chrono::nanoseconds::zero()) {
    return retry;
  }
  const auto pace_deadline = in.last_sample + in.pace_plan.min_interval;
  if (in.now >= pace_deadline) return std::chrono::nanoseconds::zero();
  return (std::min)(retry, pace_deadline - in.now);
}

inline uint32_t ComputeDxgiAcquireTimeoutMs(const DxgiAcquireTimeoutInput& in) {
  // A cursor redraw has already waited a full period. Poll its current state
  // now, then resume blocking if neither the desktop nor the cursor changed.
  if (in.last_outcome == DxgiAcquireOutcome::kCursorFrame) return 0;

  if (in.has_pending_readback) {
    if (in.last_outcome == DxgiAcquireOutcome::kPresented) {
      // Pacing already ran before this acquire; drain the queued readback now.
      return 0;
    }
    // Previous drain hit DXGI_ERROR_WAS_STILL_DRAWING; retry briefly without
    // spinning the capture thread.
    return kDxgiPendingReadbackRetryMs;
  }

  uint32_t timeout_ms = kDxgiMaxAcquireTimeoutMs;

  if (in.next_topology_check != DxgiAcquireTimeoutInput::Clock::time_point{}) {
    if (in.next_topology_check <= in.now) {
      timeout_ms = (std::min)(timeout_ms, uint32_t{1});
    } else {
      timeout_ms = (std::min)(
          timeout_ms,
          detail::CeilDurationToMs(in.next_topology_check - in.now));
    }
  }

  if (in.cached_frame_valid &&
      in.last_delivery != DxgiAcquireTimeoutInput::Clock::time_point{}) {
    const auto refresh_interval =
        in.final_refresh_pending ? in.final_refresh_delay
                                 : in.idle_refresh_interval;
    const auto next_refresh = in.last_delivery + refresh_interval;
    if (next_refresh <= in.now) {
      // Bound to at least 1 ms so a transient ConvertFrame failure cannot spin.
      timeout_ms = (std::min)(timeout_ms, uint32_t{1});
    } else {
      timeout_ms =
          (std::min)(timeout_ms, detail::CeilDurationToMs(next_refresh - in.now));
    }
  }

  return (std::max)(timeout_ms, uint32_t{1});
}

}  // namespace crossdesk

#endif
