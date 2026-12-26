#include "controller_session.h"
#include <algorithm>
#include <bounded_json.h>
#include <climits>
#include <cstring>

namespace crossdesk {
namespace {
constexpr std::size_t kMaxWindowSamples = 1024;
constexpr auto kFpsWindowDuration = std::chrono::seconds(1);

void PruneWindow(std::deque<std::chrono::steady_clock::time_point> &window,
                 std::chrono::steady_clock::time_point now) {
  while (!window.empty() && (now - window.front()) > kFpsWindowDuration) {
    window.pop_front();
  }
}

double ComputeWindowFps(
    const std::deque<std::chrono::steady_clock::time_point> &window,
    const std::optional<std::chrono::steady_clock::time_point> &first_frame_at,
    std::chrono::steady_clock::time_point now) {
  if (window.empty() || !first_frame_at.has_value())
    return 0.0;
  std::size_t count = 0;
  for (auto it = window.rbegin(); it != window.rend(); ++it) {
    if (now >= *it && (now - *it) <= kFpsWindowDuration) {
      ++count;
    } else if (*it < now && (now - *it) > kFpsWindowDuration) {
      break;
    }
  }
  if (count == 0)
    return 0.0;
  const double elapsed =
      std::chrono::duration<double>(now - *first_frame_at).count();
  if (elapsed >= 1.0)
    return static_cast<double>(count);
  // Early startup (< 1s): avoid dividing by tiny durations that inflate FPS.
  const double denom = std::max(0.25, elapsed);
  return static_cast<double>(count) / denom;
}
} // namespace

void LatestFrame::SetProbeMode(bool enabled) {
  std::lock_guard lock(mutex_);
  probe_mode_ = enabled;
  if (enabled) {
    pending_.reset();
    spare_.clear();
  }
}

bool LatestFrame::ProbeMode() const {
  std::lock_guard lock(mutex_);
  return probe_mode_;
}

void LatestFrame::MarkSessionStart(
    std::chrono::steady_clock::time_point started) {
  std::lock_guard lock(mutex_);
  session_started_ = started;
  first_frame_at_.reset();
  first_frame_ms_ = -1.0;
  last_width_ = 0;
  last_height_ = 0;
  last_decode_ms_ = -1.0;
  decode_ms_sum_ = 0.0;
  decode_ms_count_ = 0;
  received_ = 0;
  dropped_ = 0;
  invalid_ = 0;
  rx_window_.clear();
  decode_window_.clear();
}

bool LatestFrame::Submit(const MiniRtcVideoFrame &f, uint64_t generation) {
  return SubmitAt(f, generation, std::chrono::steady_clock::now());
}

bool LatestFrame::SubmitAt(const MiniRtcVideoFrame &f, uint64_t generation,
                           std::chrono::steady_clock::time_point now) {
  std::lock_guard lock(mutex_);
  if (generation != generation_)
    return false;
  const size_t w = f.width, h = f.height;
  if (!w || !h || (w & 1) || (h & 1) || w > 8192 || h > 8192 ||
      w * h > 16777216) {
    ++invalid_;
    return false;
  }

  auto record_telemetry = [&]() {
    last_width_ = f.width;
    last_height_ = f.height;
    if (!first_frame_at_.has_value()) {
      first_frame_at_ = now;
      if (session_started_.has_value()) {
        const double ms =
            std::chrono::duration<double, std::milli>(now - *session_started_)
                .count();
        first_frame_ms_ = ms >= 0.0 ? ms : 0.0;
      }
    }
    rx_window_.push_back(now);
    PruneWindow(rx_window_, now);
    if (rx_window_.size() > kMaxWindowSamples)
      rx_window_.pop_front();
    decode_window_.push_back(now);
    PruneWindow(decode_window_, now);
    if (decode_window_.size() > kMaxWindowSamples)
      decode_window_.pop_front();
    if (f.decoded_timestamp > 0 && f.received_timestamp > 0 &&
        f.decoded_timestamp >= f.received_timestamp) {
      const uint64_t diff_us = f.decoded_timestamp - f.received_timestamp;
      if (diff_us < 60ULL * 1000000ULL) {
        const double decode_ms = static_cast<double>(diff_us) / 1000.0;
        last_decode_ms_ = decode_ms;
        decode_ms_sum_ += decode_ms;
        ++decode_ms_count_;
      }
    }
  };

  if (probe_mode_) {
    // Probe mode: zero-copy telemetry only. Never touch NV12 pixel buffers or
    // invoke native copy_to_nv12, avoiding 3MB+ memcpy per frame.
    ++received_;
    record_telemetry();
    return true;
  }

  const size_t size = w * h * 3 / 2;
  const auto *n = f.native_frame;
  const bool native = n && n->struct_size >= sizeof(*n) && n->width == w &&
                      n->height == h && n->owner;
  if (native && n->type == MiniRtcNativeVideoFrameCpuNv12) {
    const auto &p = n->payload.cpu_nv12;
    if (!p.y_plane || !p.uv_plane || p.y_stride < w || p.uv_stride < w ||
        p.y_stride > INT_MAX || p.uv_stride > INT_MAX) {
      ++invalid_;
      return false;
    }
    spare_.resize(size);
    for (size_t y = 0; y < h; ++y)
      std::memcpy(spare_.data() + y * w, p.y_plane + y * p.y_stride, w);
    for (size_t y = 0; y < h / 2; ++y)
      std::memcpy(spare_.data() + w * h + y * w, p.uv_plane + y * p.uv_stride,
                  w);
  } else if (f.data && f.size >= size) {
    spare_.resize(size);
    std::memcpy(spare_.data(), f.data, size);
  } else if (native && n->copy_to_nv12) {
    spare_.resize(size);
    if (n->copy_to_nv12(n->owner, spare_.data(), size) != 0) {
      ++invalid_;
      return false;
    }
  } else {
    ++invalid_;
    return false;
  }
  record_telemetry();
  DecodedFrame frame{f.width,
                     f.height,
                     generation,
                     ++received_,
                     now,
                     std::move(spare_)};
  // Keep a valid pending frame until the replacement has been copied.
  if (pending_) {
    spare_.swap(pending_->nv12);
    ++dropped_;
  }
  pending_ = std::move(frame);
  return true;
}

std::optional<DecodedFrame> LatestFrame::Take(DecodedFrame *recycle) {
  std::lock_guard lock(mutex_);
  if (!pending_)
    return {};
  auto result = std::move(pending_);
  pending_.reset();
  if (recycle && recycle->nv12.capacity() > spare_.capacity())
    spare_.swap(recycle->nv12);
  return result;
}

void LatestFrame::Reset(uint64_t generation) {
  std::lock_guard lock(mutex_);
  generation_ = generation;
  pending_.reset();
  spare_.clear();
  rx_window_.clear();
  decode_window_.clear();
}

FrameTelemetry LatestFrame::TelemetryLocked(
    std::chrono::steady_clock::time_point now) const {
  FrameTelemetry t{};
  t.received = received_;
  t.replaced = dropped_;
  t.invalid = invalid_;
  t.width = last_width_;
  t.height = last_height_;
  t.first_frame_ms = first_frame_ms_;
  t.decode_ms = last_decode_ms_;
  t.avg_decode_ms =
      decode_ms_count_ > 0 ? (decode_ms_sum_ / decode_ms_count_) : -1.0;
  t.probe_mode = probe_mode_;
  t.rx_fps = ComputeWindowFps(rx_window_, first_frame_at_, now);
  t.decode_fps = ComputeWindowFps(decode_window_, first_frame_at_, now);
  if (received_ > 0 && first_frame_at_.has_value()) {
    const double elapsed =
        std::chrono::duration<double>(now - *first_frame_at_).count();
    t.avg_fps = elapsed > 0.001 ? static_cast<double>(received_) / elapsed
                                : t.rx_fps;
  }
  return t;
}

FrameTelemetry LatestFrame::Telemetry() const {
  return TelemetryAt(std::chrono::steady_clock::now());
}

FrameTelemetry LatestFrame::TelemetryAt(
    std::chrono::steady_clock::time_point now) const {
  std::lock_guard lock(mutex_);
  return TelemetryLocked(now);
}

nlohmann::json LatestFrame::Stats() const {
  std::lock_guard lock(mutex_);
  const auto t = TelemetryLocked(std::chrono::steady_clock::now());
  return {{"received", received_},
          {"replaced", dropped_},
          {"invalid", invalid_},
          {"pending", pending_ ? 1 : 0},
          {"probe_mode", probe_mode_},
          {"width", t.width},
          {"height", t.height},
          {"rx_fps", t.rx_fps},
          {"decode_fps", t.decode_fps},
          {"avg_fps", t.avg_fps},
          {"first_frame_ms",
           t.first_frame_ms >= 0.0 ? nlohmann::json(t.first_frame_ms)
                                   : nlohmann::json(nullptr)},
          {"decode_ms",
           t.decode_ms >= 0.0 ? nlohmann::json(t.decode_ms)
                              : nlohmann::json(nullptr)},
          {"avg_decode_ms",
           t.avg_decode_ms >= 0.0 ? nlohmann::json(t.avg_decode_ms)
                                  : nlohmann::json(nullptr)}};
}

nlohmann::json ParseBoundedJson(const std::string &text) {
  return crossdesk::ParseBoundedJson(std::string_view(text), 65536);
}

std::string SafeText(const std::string &text, size_t limit) {
  // ASCII metadata avoids escape injection, C1 controls and bidi spoofing.
  std::string out;
  for (unsigned char c : text) {
    if (out.size() == limit)
      break;
    out += c >= 32 && c < 127 ? char(c) : '?';
  }
  return out;
}
} // namespace crossdesk
