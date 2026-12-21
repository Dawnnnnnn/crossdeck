/*
 * @Author: DI JUNKUN
 * @Date: 2026-09-26
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _VIDEO_LATENCY_H_
#define _VIDEO_LATENCY_H_

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace crossdesk {

class VideoLatencyStats;

enum class VideoFrameStage : uint8_t {
  received,
  accepted,
  replaced,
  busy,
  committed,
  gpu_completed,
  presented,
  count,
};

// Travels with the exact queued pixels, including native frames. Its clock is
// translated once at the receive callback; rendering needs no live MiniRtcPeerPtr.
struct VideoLatencyFrame {
  using Clock = std::chrono::steady_clock;
  std::shared_ptr<VideoLatencyStats> stats;
  uint64_t id = 0;
  Clock::time_point capture_time{};
  bool capture_valid = true;
  Clock::time_point received_time{};
  void MarkPresented(Clock::time_point now = Clock::now()) const;
  // GPU completion/submission are estimates: neither confirms screen display.
  void MarkEstimated(Clock::time_point now = Clock::now()) const;
  // Fallback for renderers which expose submission but no presentation time.
  void MarkSubmitted(Clock::time_point now = Clock::now()) const;
  void MarkStage(VideoFrameStage stage, Clock::time_point now = Clock::now(),
                 double drawable_wait_ms = 0) const;
  // Translate a host-clock event, excluding any callback scheduling delay.
  static std::optional<Clock::time_point> FromHostTime(
      double event_time_s, double host_now_s,
      Clock::time_point now = Clock::now()) {
    const double age = host_now_s - event_time_s;
    if (event_time_s <= 0 || !std::isfinite(age) || age < 0 || age > 5)
      return std::nullopt;
    return now - std::chrono::duration_cast<Clock::duration>(
                     std::chrono::duration<double>(age));
  }
};

class VideoLatencyStats
    : public std::enable_shared_from_this<VideoLatencyStats> {
 public:
  using Clock = VideoLatencyFrame::Clock;
  struct Snapshot {
    double average_ms = 0;
    size_t samples = 0;
    bool estimated = false;
    // Rolling-window breakdown aligned with the same endpoint set as average_ms:
    // - processing_average_ms: capture -> receive (total e2e minus presentation)
    // - recv_to_present_average_ms: receive -> present/estimated
    // - commit_to_present_average_ms: render commit -> present/estimated
    double processing_average_ms = 0;
    double recv_to_present_average_ms = 0;
    double commit_to_present_average_ms = 0;
    size_t recv_to_present_samples = 0;
    size_t commit_to_present_samples = 0;
    // Rolling-window exact medians (P50) resilient to single-frame network spikes.
    double median_ms = 0;
    double processing_median_ms = 0;
    double recv_to_present_median_ms = 0;

    double TotalE2eMs() const { return average_ms; }
    double ProcessingMs() const { return processing_average_ms; }
    double PresentMs() const { return recv_to_present_average_ms; }
    double CommitToPresentMs() const { return commit_to_present_average_ms; }
    double MedianE2eMs() const { return median_ms; }
    double ProcessingMedianMs() const { return processing_median_ms; }
    double PresentMedianMs() const { return recv_to_present_median_ms; }
    bool HasPresentBreakdown() const { return recv_to_present_samples > 0; }
    bool HasCommitToPresentBreakdown() const {
      return commit_to_present_samples > 0;
    }
  };

  // Intervals between observed distinct render endpoints, not an assertion
  // that pixels should have changed. Static/source-idle video can also have
  // gaps. Only explicit visibility/session boundaries stop the measurement.
  static constexpr double kFrameGapThresholdMs = 200;
  struct FrameGapSnapshot {
    size_t intervals = 0;
    double interval_total_ms = 0;
    double interval_max_ms = 0;
    size_t gap_count = 0;
    double gap_total_ms = 0;
    double gap_max_ms = 0;
    double ongoing_gap_ms = 0;
  };

  // Non-cumulative buckets: <=2, (2,8], (8,16], (16,33], >33 ms.
  // Keep distributions bounded; a mean alone conceals paired arrivals.
  struct CadenceTiming {
    std::array<uint64_t, 5> buckets{};
    uint64_t samples = 0;
    double total_ms = 0;
    double max_ms = 0;

    void Add(double ms) {
      if (!std::isfinite(ms) || ms < 0) return;
      constexpr std::array<double, 4> upper_ms{2, 8, 16, 33};
      size_t bucket = 0;
      while (bucket < upper_ms.size() && ms > upper_ms[bucket]) ++bucket;
      ++buckets[bucket];
      ++samples;
      total_ms += ms;
      max_ms = std::max(max_ms, ms);
    }
    double Average() const { return samples ? total_ms / samples : 0; }
  };

  struct PipelineSnapshot {
    std::array<uint64_t, static_cast<size_t>(VideoFrameStage::count)> frames{};
    uint64_t render_ticks = 0;
    uint64_t timer_late_samples = 0;
    double timer_late_total_ms = 0;
    double timer_late_max_ms = 0;
    uint64_t commit_timing_samples = 0;
    double receive_to_commit_total_ms = 0;
    double receive_to_commit_max_ms = 0;
    double drawable_wait_total_ms = 0;
    double drawable_wait_max_ms = 0;
    CadenceTiming arrival_intervals;
    CadenceTiming receive_to_accept;
    CadenceTiming pending_at_replace;
    CadenceTiming pending_at_commit;
    uint64_t arrival_out_of_order = 0;
    uint64_t scheduler_ticks = 0;
    uint64_t scheduler_skipped_deadlines = 0;
    double scheduler_late_total_ms = 0;
    double scheduler_late_max_ms = 0;
    uint64_t arrival_wakeups = 0;
    double wake_queue_total_ms = 0;
    double wake_queue_max_ms = 0;
  };

  struct LatencyWindow {
    size_t samples = 0;
    double min_ms = 0;
    double max_ms = 0;
    double total_ms = 0;
    size_t spikes_ge_80ms = 0;
    size_t processing_samples = 0;
    double processing_total_ms = 0;
    double processing_max_ms = 0;
    size_t recv_to_present_samples = 0;
    double recv_to_present_total_ms = 0;
    double recv_to_present_max_ms = 0;
    size_t commit_to_present_samples = 0;
    double commit_to_present_total_ms = 0;
    double commit_to_present_max_ms = 0;
    bool estimated = false;

    void Add(double e2e_ms, std::optional<double> recv_to_present_ms,
             std::optional<double> commit_to_present_ms = std::nullopt) {
      if (!std::isfinite(e2e_ms) || e2e_ms < 0) return;
      min_ms = samples == 0 ? e2e_ms : std::min(min_ms, e2e_ms);
      max_ms = std::max(max_ms, e2e_ms);
      total_ms += e2e_ms;
      ++samples;
      if (e2e_ms >= 80.0) ++spikes_ge_80ms;
      if (recv_to_present_ms && std::isfinite(*recv_to_present_ms) &&
          *recv_to_present_ms >= 0) {
        ++recv_to_present_samples;
        recv_to_present_total_ms += *recv_to_present_ms;
        recv_to_present_max_ms =
            std::max(recv_to_present_max_ms, *recv_to_present_ms);
        const double processing_ms = std::max(0.0, e2e_ms - *recv_to_present_ms);
        ++processing_samples;
        processing_total_ms += processing_ms;
        processing_max_ms = std::max(processing_max_ms, processing_ms);
      }
      if (commit_to_present_ms && std::isfinite(*commit_to_present_ms) &&
          *commit_to_present_ms >= 0) {
        ++commit_to_present_samples;
        commit_to_present_total_ms += *commit_to_present_ms;
        commit_to_present_max_ms =
            std::max(commit_to_present_max_ms, *commit_to_present_ms);
      }
    }

    double Average() const { return samples ? total_ms / samples : 0; }
    double Spread() const { return samples ? (max_ms - min_ms) : 0; }
    double ProcessingAverage() const {
      return processing_samples ? processing_total_ms / processing_samples : 0;
    }
    double RecvToPresentAverage() const {
      return recv_to_present_samples
                 ? recv_to_present_total_ms / recv_to_present_samples
                 : 0;
    }
    double CommitToPresentAverage() const {
      return commit_to_present_samples
                 ? commit_to_present_total_ms / commit_to_present_samples
                 : 0;
    }
  };

  static bool ShouldReportLatencyJitter(const LatencyWindow& latency) {
    return latency.samples >= 3 &&
           ((latency.Spread() >= 50.0 && latency.max_ms >= 80.0) ||
            latency.max_ms >= 120.0);
  }

  struct DiagnosticsSnapshot {
    std::array<FrameGapSnapshot, 2> gaps{};
    PipelineSnapshot pipeline;
    LatencyWindow latency;
    bool jitter_log_due = false;
    double window_ms = 0;
    int stream_index = 0;
    bool final = false;
  };

  std::optional<DiagnosticsSnapshot> SetFrameGapTrackingEnabled(
      bool enabled, int stream_index = 0, Clock::time_point now = Clock::now()) {
    std::lock_guard lock(mutex_);
    if (gap_tracking_enabled_ == enabled && gap_stream_index_ == stream_index)
      return std::nullopt;
    auto tail = TakeDiagnosticsLocked(now, true);
    gap_tracking_enabled_ = enabled;
    gap_stream_index_ = stream_index;
    gap_min_frame_id_ = issued_id_;
    gap_states_ = {};
    latency_windows_ = {};
    latency_window_last_id_ = {};
    last_jitter_info_log_ = {};
    pipeline_ = {};
    last_received_time_.reset();
    diagnostic_window_started_ = now;
    return tail;
  }

  std::optional<DiagnosticsSnapshot> TakeDiagnostics(
      Clock::time_point now = Clock::now()) {
    std::lock_guard lock(mutex_);
    return TakeDiagnosticsLocked(now, false);
  }

  void RecordRenderTick(std::optional<double> timer_lateness_ms) {
    std::lock_guard lock(mutex_);
    if (!gap_tracking_enabled_) return;
    ++pipeline_.render_ticks;
    if (!timer_lateness_ms || !std::isfinite(*timer_lateness_ms)) return;
    const double late_ms = std::max(0.0, *timer_lateness_ms);
    ++pipeline_.timer_late_samples;
    pipeline_.timer_late_total_ms += late_ms;
    pipeline_.timer_late_max_ms = std::max(pipeline_.timer_late_max_ms, late_ms);
  }

  // Count every due scheduler tick, including ticks with no dirty frame. The
  // existing render_ticks count only presentation attempts and are not Hz.
  void RecordSchedulerTick(double late_ms, uint64_t skipped_deadlines) {
    std::lock_guard lock(mutex_);
    if (!gap_tracking_enabled_ || !std::isfinite(late_ms)) return;
    late_ms = std::max(0.0, late_ms);
    ++pipeline_.scheduler_ticks;
    pipeline_.scheduler_skipped_deadlines += skipped_deadlines;
    pipeline_.scheduler_late_total_ms += late_ms;
    pipeline_.scheduler_late_max_ms =
        std::max(pipeline_.scheduler_late_max_ms, late_ms);
  }

  void RecordFrameWake(double queued_ms) {
    std::lock_guard lock(mutex_);
    if (!gap_tracking_enabled_ || !std::isfinite(queued_ms)) return;
    queued_ms = std::max(0.0, queued_ms);
    ++pipeline_.arrival_wakeups;
    pipeline_.wake_queue_total_ms += queued_ms;
    pipeline_.wake_queue_max_ms = std::max(pipeline_.wake_queue_max_ms, queued_ms);
  }

  void RecordStage(const VideoLatencyFrame& frame, VideoFrameStage stage,
                   Clock::time_point now, double drawable_wait_ms = 0) {
    std::lock_guard lock(mutex_);
    RecordStageLocked(frame, stage, now, drawable_wait_ms);
  }

  // Index 0 uses actual presentation times; index 1 uses GPU/submission
  // estimates. Never combine the two or count an estimate upgrade twice.
  std::array<FrameGapSnapshot, 2> TakeFrameGapStats(
      Clock::time_point now = Clock::now()) {
    std::lock_guard lock(mutex_);
    std::array<FrameGapSnapshot, 2> result{};
    if (!gap_tracking_enabled_) return result;
    for (size_t i = 0; i < gap_states_.size(); ++i) {
      auto& state = gap_states_[i];
      result[i] = state.interval;
      if (state.last_id != 0) {
        const double age_ms =
            std::chrono::duration<double, std::milli>(now - state.last_time)
                .count();
        if (age_ms > kFrameGapThresholdMs)
          result[i].ongoing_gap_ms = age_ms;
      }
      state.interval = {};
    }
    return result;
  }

  VideoLatencyFrame Frame(uint64_t captured_us, int64_t local_now_us,
                          Clock::time_point now = Clock::now()) {
    const bool valid_capture = captured_us != 0 && local_now_us > 0 &&
        captured_us <= uint64_t(local_now_us) &&
        uint64_t(local_now_us) - captured_us <= 5'000'000;
    std::lock_guard lock(mutex_);
    // Presentation cadence needs only the local endpoint clock. Keep issuing
    // frame identities when cross-machine capture-time mapping is unavailable.
    VideoLatencyFrame frame{shared_from_this(), ++issued_id_,
            valid_capture
                ? now - std::chrono::microseconds(local_now_us - captured_us)
                : now,
            valid_capture, now};
    RecordStageLocked(frame, VideoFrameStage::received, now, 0);
    return frame;
  }

  void Record(const VideoLatencyFrame& frame, Clock::time_point now,
              bool estimated = false) {
    const double ms =
        std::chrono::duration<double, std::milli>(now - frame.capture_time)
            .count();
    std::lock_guard lock(mutex_);
    if (!estimated) {
      RecordStageLocked(frame, VideoFrameStage::presented, now, 0);
    }
    if (gap_tracking_enabled_ && frame.id > gap_min_frame_id_) {
      auto& gap = gap_states_[estimated ? 1 : 0];
      // Redraws, estimate upgrades, and out-of-order callback delivery must
      // not add another interval or move the latest endpoint backwards.
      if (frame.id > gap.last_id &&
          (gap.last_id == 0 || now > gap.last_time)) {
        if (gap.last_id != 0) {
          const double interval_ms =
              std::chrono::duration<double, std::milli>(now - gap.last_time)
                  .count();
          auto& value = gap.interval;
          ++value.intervals;
          value.interval_total_ms += interval_ms;
          value.interval_max_ms = std::max(value.interval_max_ms, interval_ms);
          if (interval_ms > kFrameGapThresholdMs) {
            ++value.gap_count;
            value.gap_total_ms += interval_ms;
            value.gap_max_ms = std::max(value.gap_max_ms, interval_ms);
          }
        }
        gap.last_id = frame.id;
        gap.last_time = now;
      }
    }
    if (!frame.capture_valid || ms < 0 || ms > 5000) return;
    std::optional<double> recv_to_present_ms;
    if (frame.received_time != Clock::time_point{} &&
        now >= frame.received_time) {
      recv_to_present_ms =
          std::chrono::duration<double, std::milli>(now - frame.received_time)
              .count();
    }
    std::optional<double> commit_to_present_ms;
    if (const auto committed_at = FindCommittedTimeLocked(frame.id);
        committed_at && now >= *committed_at) {
      commit_to_present_ms =
          std::chrono::duration<double, std::milli>(now - *committed_at)
              .count();
    }
    const std::optional<double> processing_ms =
        recv_to_present_ms
            ? std::optional<double>(std::max(0.0, ms - *recv_to_present_ms))
            : std::nullopt;
    if (gap_tracking_enabled_ && frame.id > gap_min_frame_id_) {
      const size_t bucket = estimated ? 1 : 0;
      if (frame.id > latency_window_last_id_[bucket]) {
        latency_windows_[bucket].Add(ms, recv_to_present_ms,
                                     commit_to_present_ms);
        latency_window_last_id_[bucket] = frame.id;
      }
    }
    if (frame.id <= last_id_) {
      // A presentation callback can arrive after GPU completion, including
      // callbacks for later frames. Upgrade its estimate without adding a
      // second sample. Never revive a pruned/reset frame or overwrite a real
      // presentation with a redraw or an estimate.
      if (estimated) return;
      auto sample = std::find_if(
          samples_.begin(), samples_.end(),
          [&](const Sample& value) { return value.id == frame.id; });
      if (sample == samples_.end() || !sample->estimated) return;
      *sample = {frame.id, now, ms, false, processing_ms, recv_to_present_ms,
                 commit_to_present_ms};
    } else {
      last_id_ = frame.id;
      samples_.push_back({frame.id, now, ms, estimated, processing_ms,
                          recv_to_present_ms, commit_to_present_ms});
    }
    Prune(now);
  }

  std::optional<Snapshot> Get(Clock::time_point now = Clock::now()) {
    std::lock_guard lock(mutex_);
    Prune(now);
    if (samples_.empty()) return std::nullopt;
    const auto compute_median = [](std::vector<double>& values) -> double {
      if (values.empty()) return 0;
      std::sort(values.begin(), values.end());
      const size_t n = values.size();
      const size_t mid = n / 2;
      if (n % 2 == 1) return values[mid];
      return 0.5 * (values[mid - 1] + values[mid]);
    };
    struct Aggregate {
      double e2e_sum = 0;
      size_t count = 0;
      double processing_sum = 0;
      double recv_to_present_sum = 0;
      size_t recv_to_present_count = 0;
      double commit_to_present_sum = 0;
      size_t commit_to_present_count = 0;
      std::vector<double> e2e_values;
      std::vector<double> processing_values;
      std::vector<double> recv_to_present_values;
      void Add(const Sample& sample) {
        e2e_sum += sample.ms;
        e2e_values.push_back(sample.ms);
        ++count;
        if (sample.recv_to_present_ms) {
          const double r2p = *sample.recv_to_present_ms;
          const double proc = sample.processing_ms.value_or(
              std::max(0.0, sample.ms - r2p));
          recv_to_present_sum += r2p;
          processing_sum += proc;
          recv_to_present_values.push_back(r2p);
          processing_values.push_back(proc);
          ++recv_to_present_count;
        }
        if (sample.commit_to_present_ms) {
          commit_to_present_sum += *sample.commit_to_present_ms;
          ++commit_to_present_count;
        }
      }
      Snapshot Build(bool estimated_flag,
                     const decltype(compute_median)& median_fn) {
        Snapshot snap{};
        snap.average_ms = count ? e2e_sum / count : 0;
        snap.samples = count;
        snap.estimated = estimated_flag;
        snap.processing_average_ms =
            recv_to_present_count ? processing_sum / recv_to_present_count : 0;
        snap.recv_to_present_average_ms =
            recv_to_present_count ? recv_to_present_sum / recv_to_present_count
                                  : 0;
        snap.commit_to_present_average_ms =
            commit_to_present_count
                ? commit_to_present_sum / commit_to_present_count
                : 0;
        snap.recv_to_present_samples = recv_to_present_count;
        snap.commit_to_present_samples = commit_to_present_count;
        snap.median_ms = median_fn(e2e_values);
        snap.processing_median_ms = median_fn(processing_values);
        snap.recv_to_present_median_ms = median_fn(recv_to_present_values);
        return snap;
      }
    };
    Aggregate presented;
    Aggregate estimated;
    for (const auto& sample : samples_) {
      if (sample.estimated) {
        estimated.Add(sample);
      } else {
        presented.Add(sample);
      }
    }
    // Prefer actual presentations in the rolling window. Do not mix GPU and
    // screen endpoints, or let the newest not-yet-presented frame force an
    // otherwise precise measurement to be labelled approximate.
    if (presented.count != 0) return presented.Build(false, compute_median);
    return estimated.Build(true, compute_median);
  }

  std::optional<DiagnosticsSnapshot> Reset(Clock::time_point now = Clock::now()) {
    std::lock_guard lock(mutex_);
    auto tail = TakeDiagnosticsLocked(now, true);
    samples_.clear();
    last_id_ = issued_id_;  // Invalidate frames still held by a renderer.
    gap_min_frame_id_ = issued_id_;
    gap_tracking_enabled_ = false;
    gap_states_ = {};
    latency_windows_ = {};
    latency_window_last_id_ = {};
    last_jitter_info_log_ = {};
    pipeline_ = {};
    committed_times_ = {};
    last_received_time_.reset();
    return tail;
  }

 private:
  std::optional<DiagnosticsSnapshot> TakeDiagnosticsLocked(
      Clock::time_point now, bool final) {
    if (!gap_tracking_enabled_) return std::nullopt;
    DiagnosticsSnapshot result;
    result.pipeline = pipeline_;
    result.stream_index = gap_stream_index_;
    result.final = final;
    result.window_ms = std::max(0.0, std::chrono::duration<double, std::milli>(
        now - diagnostic_window_started_).count());
    for (size_t i = 0; i < gap_states_.size(); ++i) {
      auto& state = gap_states_[i];
      result.gaps[i] = state.interval;
      if (state.last_id != 0) {
        const double age_ms = std::chrono::duration<double, std::milli>(
            now - state.last_time).count();
        if (age_ms > kFrameGapThresholdMs) result.gaps[i].ongoing_gap_ms = age_ms;
      }
      state.interval = {};
    }
    if (latency_windows_[0].samples > 0) {
      result.latency = latency_windows_[0];
      result.latency.estimated = false;
    } else if (latency_windows_[1].samples > 0) {
      result.latency = latency_windows_[1];
      result.latency.estimated = true;
    }
    latency_windows_ = {};
    if (ShouldReportLatencyJitter(result.latency) &&
        (last_jitter_info_log_ == Clock::time_point{} ||
         now < last_jitter_info_log_ ||
         now - last_jitter_info_log_ >= std::chrono::seconds(10))) {
      result.jitter_log_due = true;
      last_jitter_info_log_ = now;
    }
    pipeline_ = {};
    diagnostic_window_started_ = now;
    return result;
  }

  void RecordCommittedTimeLocked(uint64_t frame_id, Clock::time_point now) {
    if (frame_id == 0 || frame_id > issued_id_) return;
    auto& slot = committed_times_[frame_id % committed_times_.size()];
    if (slot.id > frame_id || slot.id == frame_id) return;
    slot = {frame_id, now};
  }

  std::optional<Clock::time_point> FindCommittedTimeLocked(
      uint64_t frame_id) const {
    if (frame_id == 0) return std::nullopt;
    const auto& slot = committed_times_[frame_id % committed_times_.size()];
    if (slot.id != frame_id) return std::nullopt;
    return slot.committed_at;
  }

  void RecordStageLocked(const VideoLatencyFrame& frame, VideoFrameStage stage,
                         Clock::time_point now, double drawable_wait_ms) {
    if (stage == VideoFrameStage::committed) {
      RecordCommittedTimeLocked(frame.id, now);
    }
    if (!gap_tracking_enabled_ || frame.id <= gap_min_frame_id_ ||
        frame.id > issued_id_) return;
    const auto index = static_cast<size_t>(stage);
    if (index >= pipeline_.frames.size()) return;
    // Bounded identities allow completion callbacks to arrive out of order,
    // while cached-frame redraws never count as fresh video. Stale callbacks
    // cannot replace a newer identity occupying the same slot.
    auto& seen = pipeline_seen_[frame.id % pipeline_seen_.size()];
    if (seen.id > frame.id) return;
    if (seen.id != frame.id) seen = {frame.id, 0, std::nullopt};
    const uint32_t bit = uint32_t{1} << index;
    if (seen.stages & bit) return;
    seen.stages |= bit;
    ++pipeline_.frames[index];
    if (stage == VideoFrameStage::received) {
      if (last_received_time_ && now < *last_received_time_) {
        // Callback timestamps can be delivered out of order after preview
        // conversion. Do not interpret a negative interval as a burst.
        ++pipeline_.arrival_out_of_order;
      } else {
        if (last_received_time_) {
          pipeline_.arrival_intervals.Add(
              std::chrono::duration<double, std::milli>(
                  now - *last_received_time_).count());
        }
        last_received_time_ = now;
      }
    } else if (stage == VideoFrameStage::accepted) {
      seen.accepted_at = now;
      if (frame.received_time != Clock::time_point{}) {
        pipeline_.receive_to_accept.Add(
            std::chrono::duration<double, std::milli>(
                now - frame.received_time).count());
      }
    } else if (seen.accepted_at &&
               (stage == VideoFrameStage::replaced ||
                stage == VideoFrameStage::committed)) {
      auto& pending = stage == VideoFrameStage::replaced
                          ? pipeline_.pending_at_replace
                          : pipeline_.pending_at_commit;
      pending.Add(std::chrono::duration<double, std::milli>(
          now - *seen.accepted_at).count());
    }
    if (stage == VideoFrameStage::committed) {
      if (frame.received_time != Clock::time_point{} &&
          now >= frame.received_time) {
        const double delay_ms = std::chrono::duration<double, std::milli>(
            now - frame.received_time).count();
        ++pipeline_.commit_timing_samples;
        pipeline_.receive_to_commit_total_ms += delay_ms;
        pipeline_.receive_to_commit_max_ms =
            std::max(pipeline_.receive_to_commit_max_ms, delay_ms);
      }
      if (std::isfinite(drawable_wait_ms) && drawable_wait_ms >= 0) {
        pipeline_.drawable_wait_total_ms += drawable_wait_ms;
        pipeline_.drawable_wait_max_ms =
            std::max(pipeline_.drawable_wait_max_ms, drawable_wait_ms);
      }
    }
  }

  void Prune(Clock::time_point now) {
    // Upgrades can change timestamps out of order.
    samples_.erase(std::remove_if(samples_.begin(), samples_.end(),
                                  [&](const Sample& sample) {
                                    return now - sample.time >
                                           std::chrono::seconds(1);
                                  }),
                   samples_.end());
    while (samples_.size() > 240) samples_.pop_front();
  }
  struct Sample {
    uint64_t id;
    Clock::time_point time;
    double ms;
    bool estimated;
    std::optional<double> processing_ms;
    std::optional<double> recv_to_present_ms;
    std::optional<double> commit_to_present_ms;
  };
  struct CommittedTimeSlot {
    uint64_t id = 0;
    Clock::time_point committed_at{};
  };
  struct FrameGapState {
    uint64_t last_id = 0;
    Clock::time_point last_time{};
    FrameGapSnapshot interval;
  };
  std::mutex mutex_;
  uint64_t issued_id_ = 0;
  uint64_t last_id_ = 0;
  std::deque<Sample> samples_;
  bool gap_tracking_enabled_ = false;
  int gap_stream_index_ = 0;
  uint64_t gap_min_frame_id_ = 0;
  std::array<FrameGapState, 2> gap_states_{};
  std::array<LatencyWindow, 2> latency_windows_{};
  std::array<uint64_t, 2> latency_window_last_id_{};
  Clock::time_point last_jitter_info_log_{};
  PipelineSnapshot pipeline_;
  std::optional<Clock::time_point> last_received_time_;
  struct PipelineIdentity {
    uint64_t id = 0;
    uint32_t stages = 0;
    std::optional<Clock::time_point> accepted_at;
  };
  std::array<PipelineIdentity, 1024> pipeline_seen_{};
  std::array<CommittedTimeSlot, 1024> committed_times_{};
  Clock::time_point diagnostic_window_started_{};
};

inline void VideoLatencyFrame::MarkSubmitted(Clock::time_point now) const {
  MarkEstimated(now);
}

inline void VideoLatencyFrame::MarkEstimated(Clock::time_point now) const {
  if (stats) stats->Record(*this, now, true);
}

inline void VideoLatencyFrame::MarkPresented(Clock::time_point now) const {
  if (stats) stats->Record(*this, now);
}

inline void VideoLatencyFrame::MarkStage(VideoFrameStage stage,
                                       Clock::time_point now,
                                       double drawable_wait_ms) const {
  if (stats) stats->RecordStage(*this, stage, now, drawable_wait_ms);
}

inline std::string FormatVideoLatencyText(
    const VideoLatencyStats::Snapshot& snapshot,
    bool direct_scanout_active = false) {
  const auto round_non_negative = [](double value) -> int {
    if (!std::isfinite(value) || value <= 0.0) return 0;
    return static_cast<int>(std::lround(value));
  };
  const int p50_ms = round_non_negative(snapshot.MedianE2eMs());
  if (snapshot.HasPresentBreakdown()) {
    const int proc_ms = round_non_negative(snapshot.ProcessingMedianMs());
    const int present_ms = round_non_negative(snapshot.PresentMedianMs());
    std::string text = std::to_string(p50_ms) + " ms (" +
                       std::to_string(proc_ms) + "+" +
                       std::to_string(present_ms);
    if (direct_scanout_active) {
      text += " · Direct";
    }
    text += ")";
    return text;
  }
  std::string text = std::to_string(p50_ms) + " ms";
  if (direct_scanout_active) {
    text += " · Direct";
  }
  return text;
}
}  // namespace crossdesk

#endif
