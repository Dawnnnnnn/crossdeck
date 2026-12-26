/*
 * Copyright (c) 2026 by CrossDeck contributors, All Rights Reserved.
 */

#ifndef _CROSSDECK_CLI_PROBE_COMMAND_H_
#define _CROSSDECK_CLI_PROBE_COMMAND_H_

#include "secure_wipe.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <io.h>
#include <windows.h>
#else
#include <poll.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <limits>
#include <nlohmann/json.hpp>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#ifndef CROSSDESK_CLI_PROBE_CORE_ONLY
#include "terminal_io.h"
#include <controller_session.h>
#endif

namespace crossdesk::cli::probe {

inline constexpr int kExitPass = 0;
inline constexpr int kExitUsageError = 1;
inline constexpr int kExitAssertionFailed = 2;
inline constexpr int kExitAuthOrOffline = 3;
inline constexpr int kExitConnectTimeout = 4;

inline constexpr const char *kProbeHelp = R"(crossdeck-cli probe <id|ip> [options]

Headless real-device regression probe (zero GUI, zero pixel memcpy, NDJSON output).

Options:
  --duration <sec>              Probe duration in seconds after connect (default: 60, range: 1..86400)
  --interval-ms <ms>            Sampling interval in milliseconds (default: 1000, range: 100..60000)
  --codec <h264|av1|h265>       Preferred video codec (default: h264)
  --fps <1..144>                Target frame rate request (default: 30)
  --display <0..63>             Remote display index (default: 0)
  --server <host>               Signaling server host (default: api.crossdesk.cn)
  --port <1..65535>             Signaling server port (default: 9099)
  --force-relay                 Force TURN relay transport
  --proxy <url>                 HTTP/SOCKS5 proxy URL (or CROSSDECK_NETWORK_PROXY / CROSSDESK_NETWORK_PROXY)
  --timeout <1..300>            Connection handshake timeout in seconds (default: 30)
  --log-dir <dir>               Directory for transport diagnostic logs
  --password-fd <fd|->          Read remote password from dedicated fd (3..1024) or stdin (-)

Regression threshold assertions (exit code 2 on violation):
  --expect-p2p                  Require active P2P traversal (not relayed)
  --max-degrades <N>            Maximum allowed route degradation count
  --min-fps <F>                 Minimum allowed average decode FPS
  --max-rtt-ms <M>              Maximum allowed RTT p95 in milliseconds
  --max-loss <P>                Maximum allowed packet loss fraction [0.0..1.0]
  --max-first-frame-ms <M>      Maximum allowed first-frame latency in milliseconds
  --min-resolution <WxH>        Minimum required video frame resolution (e.g. 1280x720)

Exit codes:
  0  All assertions passed
  1  Invalid arguments or local error
  2  Threshold assertion failed
  3  Authentication failed or remote peer offline/unavailable
  4  Connection or handshake timed out
)";

struct ProbeThresholds {
  bool expect_p2p = false;
  std::optional<uint32_t> max_degrades;
  std::optional<double> min_fps;
  std::optional<double> max_rtt_ms;
  std::optional<double> max_loss;
  std::optional<double> max_first_frame_ms;
  std::optional<uint32_t> min_width;
  std::optional<uint32_t> min_height;
};

struct ProbeCliOptions {
  bool show_help = false;
  std::string target;
  std::string normalized_device_id;
  bool target_is_device_id = false;
  int duration_sec = 60;
  int interval_ms = 1000;
  std::string codec = "h264";
  int target_fps = 30;
  int display = 0;
  std::optional<std::string> server;
  std::optional<int> port;
  bool force_relay = false;
  std::optional<std::string> proxy;
  std::optional<int> timeout_sec;
  std::optional<std::string> log_dir;
  std::optional<int> password_fd;
  bool password_stdin = false;
  ProbeThresholds thresholds;
};

struct ProbeSample {
  uint64_t seq = 0;
  int64_t timestamp_ms = 0;
  int64_t unix_timestamp_ms = 0;
  double rtt_ms = -1.0;
  double loss_rate = 0.0;
  double rx_fps = 0.0;
  double decode_fps = 0.0;
  uint32_t frame_width = 0;
  uint32_t frame_height = 0;
  uint32_t video_bitrate_bps = 0;
  uint32_t video_rtp_packet_count = 0;
  int traversal = 2; // 0=p2p, 1=relay, 2=unknown
  std::string traversal_name = "unknown";
  std::string relay_protocol;
  std::string p2p_transport;
  std::string local_candidate_type;
  std::string remote_candidate_type;
  uint32_t route_degrade_count = 0;
  std::string route_degrade_reason;
  std::string local_nat_type;
  std::string remote_nat_type;
  std::string punch_strategy;
  std::string punch_stage;
  uint32_t punch_epoch = 0;
  uint32_t punch_elapsed_ms = 0;
  bool punch_firewall_blocked = false;
  std::string port_mapping_protocol;
  bool port_mapping_injected = false;
  uint32_t path_mtu = 0;
  uint32_t roam_rebind_count = 0;
  bool srtp_active = false;
  std::string video_decoder;
  double first_frame_ms = -1.0;
  double decode_ms = -1.0;
  uint32_t reconnect_count = 0;
};

struct ProbeRouteChange {
  int64_t timestamp_ms = 0;
  int64_t unix_timestamp_ms = 0;
  std::string from_traversal = "unknown";
  std::string to_traversal = "unknown";
  std::string local_candidate_type;
  std::string remote_candidate_type;
  std::string relay_protocol;
  std::string p2p_transport;
  std::string reason;
  uint32_t route_degrade_count = 0;
};

struct ProbeSummary {
  uint64_t sample_count = 0;
  double connected_ms = -1.0;
  double first_frame_ms = -1.0;
  double rtt_p50_ms = -1.0;
  double rtt_p95_ms = -1.0;
  double rtt_max_ms = -1.0;
  double avg_fps = 0.0;
  double min_fps = 0.0;
  double max_fps = 0.0;
  double avg_loss_rate = 0.0;
  double max_loss_rate = 0.0;
  double p2p_ratio = 0.0;
  uint64_t p2p_samples = 0;
  uint64_t relay_samples = 0;
  std::string final_traversal = "unknown";
  uint32_t total_degrades = 0;
  uint64_t route_change_count = 0;
  uint32_t max_frame_width = 0;
  uint32_t max_frame_height = 0;
  uint32_t last_frame_width = 0;
  uint32_t last_frame_height = 0;
  uint32_t reconnect_count = 0;
  bool passed = true;
  int exit_code = kExitPass;
  std::vector<std::string> failures;
};

inline bool TryNormalizeDeviceId(std::string_view input,
                                 std::string *normalized) {
  if (input.empty())
    return false;
  std::string digits;
  digits.reserve(9);
  for (char c : input) {
    if (c >= '0' && c <= '9') {
      digits.push_back(c);
    } else if (c == ' ' || c == '-') {
      continue;
    } else {
      return false;
    }
  }
  if (digits.size() != 9)
    return false;
  if (normalized)
    *normalized = std::move(digits);
  return true;
}

inline int ParseIntRange(std::string_view text, int lo, int hi,
                         const char *name) {
  if (text.empty() || text.size() > 12)
    throw std::invalid_argument(std::string(name) + " out of range");
  std::size_t idx = 0;
  bool neg = false;
  if (text[0] == '-') {
    neg = true;
    idx = 1;
  }
  if (idx >= text.size())
    throw std::invalid_argument(std::string(name) + " must be an integer");
  int64_t val = 0;
  for (; idx < text.size(); ++idx) {
    if (text[idx] < '0' || text[idx] > '9')
      throw std::invalid_argument(std::string(name) + " must be an integer");
    val = val * 10 + (text[idx] - '0');
    if (val > 2000000000LL)
      throw std::invalid_argument(std::string(name) + " out of range");
  }
  if (neg)
    val = -val;
  if (val < lo || val > hi)
    throw std::invalid_argument(std::string(name) + " out of range");
  return static_cast<int>(val);
}

inline double ParseDoubleRange(const std::string &text, double lo, double hi,
                               const char *name) {
  if (text.empty())
    throw std::invalid_argument(std::string(name) + " must be a number");
  size_t used = 0;
  double v = 0.0;
  try {
    v = std::stod(text, &used);
  } catch (const std::exception &) {
    throw std::invalid_argument(std::string(name) + " must be a number");
  }
  if (used != text.size() || !std::isfinite(v) || v < lo || v > hi)
    throw std::invalid_argument(std::string(name) + " out of range");
  return v;
}

inline void ParseResolutionSpec(std::string_view spec, uint32_t *out_w,
                                uint32_t *out_h) {
  const auto x = spec.find_first_of("xX");
  if (x == std::string_view::npos || x == 0 || x + 1 >= spec.size())
    throw std::invalid_argument("--min-resolution must be WxH (e.g. 1280x720)");
  const int w = ParseIntRange(spec.substr(0, x), 2, 16384, "--min-resolution width");
  const int h = ParseIntRange(spec.substr(x + 1), 2, 16384, "--min-resolution height");
  if (out_w)
    *out_w = static_cast<uint32_t>(w);
  if (out_h)
    *out_h = static_cast<uint32_t>(h);
}

inline int ClassifyConnectionFailureExitCode(std::string_view error,
                                             bool timed_out = false) noexcept {
  if (timed_out || error == "signaling_timeout" ||
      error == "connection_timeout") {
    return kExitConnectTimeout;
  }
  if (error == "incorrect_password" || error == "signaling_login_failed" ||
      error == "device_not_found" || error == "device_offline_or_unavailable" ||
      error == "proxy_relay_unavailable" || error == "remote_disconnected" ||
      error == "connection_failed" || error == "connection_lost") {
    return kExitAuthOrOffline;
  }
  return kExitAuthOrOffline;
}

inline ProbeCliOptions ParseProbeArgs(const std::vector<std::string> &args) {
  ProbeCliOptions opts{};
  bool positional_only = false;

  const auto next_val = [&](std::size_t &i, const char *flag) -> std::string {
    if (i + 1 >= args.size())
      throw std::invalid_argument(std::string("missing value for ") + flag);
    return args[++i];
  };

  for (std::size_t i = 0; i < args.size(); ++i) {
    const std::string &arg = args[i];
    if (!positional_only && (arg == "-h" || arg == "--help")) {
      opts.show_help = true;
      return opts;
    }
    if (!positional_only && arg == "--") {
      positional_only = true;
      continue;
    }
    if (positional_only || arg.empty() || arg[0] != '-') {
      if (!opts.target.empty())
        throw std::invalid_argument("unexpected extra positional argument: " + arg);
      opts.target = arg;
      continue;
    }

    auto parse_flag = [&](const char *name, std::string &out) -> bool {
      const std::string_view sv(name);
      if (arg == sv) {
        out = next_val(i, name);
        return true;
      }
      if (arg.size() > sv.size() + 1 && arg.compare(0, sv.size(), name) == 0 &&
          arg[sv.size()] == '=') {
        out = arg.substr(sv.size() + 1);
        return true;
      }
      return false;
    };

    std::string val;
    if (arg == "--password" || arg.rfind("--password=", 0) == 0) {
      throw std::invalid_argument(
          "plaintext --password is not allowed; use --password-fd or "
          "CROSSDECK_PASSWORD");
    } else if (arg == "--force-relay") {
      opts.force_relay = true;
    } else if (arg == "--expect-p2p") {
      opts.thresholds.expect_p2p = true;
    } else if (parse_flag("--duration", val)) {
      opts.duration_sec = ParseIntRange(val, 1, 86400, "--duration");
    } else if (parse_flag("--interval-ms", val)) {
      opts.interval_ms = ParseIntRange(val, 100, 60000, "--interval-ms");
    } else if (parse_flag("--codec", val)) {
      std::string lower;
      lower.reserve(val.size());
      for (unsigned char c : val)
        lower.push_back(static_cast<char>(std::tolower(c)));
      if (lower != "h264" && lower != "av1" && lower != "h265" &&
          lower != "hevc" && lower != "h264_only") {
        throw std::invalid_argument("--codec must be h264, av1, or h265");
      }
      opts.codec = (lower == "hevc") ? "h265" : lower;
    } else if (parse_flag("--fps", val)) {
      opts.target_fps = ParseIntRange(val, 1, 144, "--fps");
    } else if (parse_flag("--display", val)) {
      opts.display = ParseIntRange(val, 0, 63, "--display");
    } else if (parse_flag("--server", val)) {
      opts.server = val;
    } else if (parse_flag("--port", val)) {
      opts.port = ParseIntRange(val, 1, 65535, "--port");
    } else if (parse_flag("--proxy", val)) {
      opts.proxy = val;
    } else if (parse_flag("--timeout", val)) {
      opts.timeout_sec = ParseIntRange(val, 1, 300, "--timeout");
    } else if (parse_flag("--log-dir", val)) {
      opts.log_dir = val;
    } else if (parse_flag("--password-fd", val)) {
      if (val == "-") {
        opts.password_stdin = true;
        opts.password_fd.reset();
      } else {
        opts.password_fd = ParseIntRange(val, 0, 1024, "--password-fd");
        opts.password_stdin = (*opts.password_fd == 0);
      }
    } else if (parse_flag("--max-degrades", val)) {
      opts.thresholds.max_degrades =
          static_cast<uint32_t>(ParseIntRange(val, 0, 1000000, "--max-degrades"));
    } else if (parse_flag("--min-fps", val)) {
      opts.thresholds.min_fps = ParseDoubleRange(val, 0.0, 240.0, "--min-fps");
    } else if (parse_flag("--max-rtt-ms", val)) {
      opts.thresholds.max_rtt_ms =
          ParseDoubleRange(val, 0.0, 60000.0, "--max-rtt-ms");
    } else if (parse_flag("--max-loss", val)) {
      opts.thresholds.max_loss = ParseDoubleRange(val, 0.0, 1.0, "--max-loss");
    } else if (parse_flag("--max-first-frame-ms", val)) {
      opts.thresholds.max_first_frame_ms =
          ParseDoubleRange(val, 0.0, 300000.0, "--max-first-frame-ms");
    } else if (parse_flag("--min-resolution", val)) {
      uint32_t w = 0, h = 0;
      ParseResolutionSpec(val, &w, &h);
      opts.thresholds.min_width = w;
      opts.thresholds.min_height = h;
    } else {
      throw std::invalid_argument("unknown probe option: " + arg);
    }
  }

  if (opts.target.empty())
    throw std::invalid_argument("probe target (<id|ip>) is required");
  std::string norm;
  if (TryNormalizeDeviceId(opts.target, &norm)) {
    opts.target_is_device_id = true;
    opts.normalized_device_id = std::move(norm);
  }
  return opts;
}

class ProbeAggregator {
public:
  static double ComputePercentile(std::vector<double> values, double p) {
    if (values.empty())
      return -1.0;
    std::sort(values.begin(), values.end());
    if (values.size() == 1)
      return values.front();
    const double clamped = std::clamp(p, 0.0, 1.0);
    const double rank = clamped * static_cast<double>(values.size() - 1);
    const std::size_t lo = static_cast<std::size_t>(std::floor(rank));
    const std::size_t hi = static_cast<std::size_t>(std::ceil(rank));
    if (lo == hi)
      return values[lo];
    const double frac = rank - static_cast<double>(lo);
    return values[lo] + frac * (values[hi] - values[lo]);
  }

  void SetConnectedMs(double ms) {
    if (ms >= 0.0)
      connected_ms_ = ms;
  }

  void SetFirstFrameMs(double ms) {
    if (ms >= 0.0 && (first_frame_ms_ < 0.0 || ms < first_frame_ms_))
      first_frame_ms_ = ms;
  }

  void AddRouteChange(const ProbeRouteChange &ev) {
    route_changes_.push_back(ev);
    if (ev.route_degrade_count > total_degrades_)
      total_degrades_ = ev.route_degrade_count;
  }

  void AddSample(const ProbeSample &s) {
    ++sample_count_;
    if (s.rtt_ms >= 0.0 && std::isfinite(s.rtt_ms)) {
      rtt_samples_.push_back(s.rtt_ms);
      if (s.rtt_ms > rtt_max_ms_)
        rtt_max_ms_ = s.rtt_ms;
    }
    const double fps = s.decode_fps > 0.0 ? s.decode_fps : s.rx_fps;
    fps_sum_ += fps;
    if (sample_count_ == 1 || fps < min_fps_)
      min_fps_ = fps;
    if (fps > max_fps_)
      max_fps_ = fps;

    const double loss = std::isfinite(s.loss_rate) && s.loss_rate >= 0.0
                            ? s.loss_rate
                            : 0.0;
    loss_sum_ += loss;
    if (loss > max_loss_rate_)
      max_loss_rate_ = loss;

    if (s.traversal == 0 || s.traversal_name == "p2p") {
      ++p2p_samples_;
      final_traversal_ = "p2p";
    } else if (s.traversal == 1 || s.traversal_name == "relay") {
      ++relay_samples_;
      final_traversal_ = "relay";
    } else {
      final_traversal_ = s.traversal_name.empty() ? "unknown" : s.traversal_name;
    }

    if (s.route_degrade_count > total_degrades_)
      total_degrades_ = s.route_degrade_count;
    if (s.first_frame_ms >= 0.0)
      SetFirstFrameMs(s.first_frame_ms);
    if (s.frame_width > 0 && s.frame_height > 0) {
      last_frame_width_ = s.frame_width;
      last_frame_height_ = s.frame_height;
      if (static_cast<uint64_t>(s.frame_width) * s.frame_height >=
          static_cast<uint64_t>(max_frame_width_) * max_frame_height_) {
        max_frame_width_ = s.frame_width;
        max_frame_height_ = s.frame_height;
      }
    }
    if (s.reconnect_count > reconnect_count_)
      reconnect_count_ = s.reconnect_count;
  }

  ProbeSummary Summarize(const ProbeThresholds &thresholds) const {
    ProbeSummary out{};
    out.sample_count = sample_count_;
    out.connected_ms = connected_ms_;
    out.first_frame_ms = first_frame_ms_;
    out.rtt_p50_ms = ComputePercentile(rtt_samples_, 0.50);
    out.rtt_p95_ms = ComputePercentile(rtt_samples_, 0.95);
    out.rtt_max_ms = rtt_samples_.empty() ? -1.0 : rtt_max_ms_;
    if (sample_count_ > 0) {
      out.avg_fps = fps_sum_ / static_cast<double>(sample_count_);
      out.min_fps = min_fps_;
      out.max_fps = max_fps_;
      out.avg_loss_rate = loss_sum_ / static_cast<double>(sample_count_);
    }
    out.max_loss_rate = max_loss_rate_;
    out.p2p_samples = p2p_samples_;
    out.relay_samples = relay_samples_;
    const uint64_t known = p2p_samples_ + relay_samples_;
    out.p2p_ratio =
        known > 0 ? static_cast<double>(p2p_samples_) / static_cast<double>(known)
                  : 0.0;
    out.final_traversal = final_traversal_;
    out.total_degrades = total_degrades_;
    out.route_change_count = route_changes_.size();
    out.max_frame_width = max_frame_width_;
    out.max_frame_height = max_frame_height_;
    out.last_frame_width = last_frame_width_;
    out.last_frame_height = last_frame_height_;
    out.reconnect_count = reconnect_count_;

    if (thresholds.expect_p2p) {
      if (out.p2p_samples == 0 || out.final_traversal != "p2p") {
        out.failures.push_back(
            "expect_p2p: final_traversal=" + out.final_traversal +
            ", p2p_samples=" + std::to_string(out.p2p_samples) +
            ", relay_samples=" + std::to_string(out.relay_samples));
      }
    }
    if (thresholds.max_degrades.has_value() &&
        out.total_degrades > *thresholds.max_degrades) {
      out.failures.push_back(
          "max_degrades: observed=" + std::to_string(out.total_degrades) +
          " > limit=" + std::to_string(*thresholds.max_degrades));
    }
    if (thresholds.min_fps.has_value()) {
      if (out.sample_count == 0 || out.avg_fps < *thresholds.min_fps) {
        std::ostringstream oss;
        oss << "min_fps: avg_fps=" << out.avg_fps
            << " < limit=" << *thresholds.min_fps;
        out.failures.push_back(oss.str());
      }
    }
    if (thresholds.max_rtt_ms.has_value()) {
      if (out.rtt_p95_ms < 0.0 || out.rtt_p95_ms > *thresholds.max_rtt_ms) {
        std::ostringstream oss;
        oss << "max_rtt_ms: rtt_p95_ms=" << out.rtt_p95_ms
            << " > limit=" << *thresholds.max_rtt_ms;
        out.failures.push_back(oss.str());
      }
    }
    if (thresholds.max_loss.has_value() &&
        out.max_loss_rate > *thresholds.max_loss) {
      std::ostringstream oss;
      oss << "max_loss: max_loss_rate=" << out.max_loss_rate
          << " > limit=" << *thresholds.max_loss;
      out.failures.push_back(oss.str());
    }
    if (thresholds.max_first_frame_ms.has_value()) {
      if (out.first_frame_ms < 0.0 ||
          out.first_frame_ms > *thresholds.max_first_frame_ms) {
        std::ostringstream oss;
        oss << "max_first_frame_ms: first_frame_ms=" << out.first_frame_ms
            << " > limit=" << *thresholds.max_first_frame_ms;
        out.failures.push_back(oss.str());
      }
    }
    if (thresholds.min_width.has_value() && thresholds.min_height.has_value()) {
      if (out.max_frame_width < *thresholds.min_width ||
          out.max_frame_height < *thresholds.min_height) {
        out.failures.push_back(
            "min_resolution: observed=" + std::to_string(out.max_frame_width) +
            "x" + std::to_string(out.max_frame_height) + " < limit=" +
            std::to_string(*thresholds.min_width) + "x" +
            std::to_string(*thresholds.min_height));
      }
    }

    out.passed = out.failures.empty();
    out.exit_code = out.passed ? kExitPass : kExitAssertionFailed;
    return out;
  }

  static nlohmann::json SampleToJson(const ProbeSample &s) {
    using nlohmann::json;
    return {
        {"event", "sample"},
        {"seq", s.seq},
        {"timestamp_ms", s.timestamp_ms},
        {"unix_timestamp_ms", s.unix_timestamp_ms},
        {"rtt_ms", s.rtt_ms >= 0.0 ? json(s.rtt_ms) : json(nullptr)},
        {"loss_rate", s.loss_rate},
        {"rx_fps", s.rx_fps},
        {"decode_fps", s.decode_fps},
        {"frame_width", s.frame_width},
        {"frame_height", s.frame_height},
        {"video_bitrate_bps", s.video_bitrate_bps},
        {"video_rtp_packet_count", s.video_rtp_packet_count},
        {"traversal", s.traversal_name},
        {"traversal_code", s.traversal},
        {"relay_protocol", s.relay_protocol},
        {"p2p_transport", s.p2p_transport},
        {"local_candidate_type", s.local_candidate_type},
        {"remote_candidate_type", s.remote_candidate_type},
        {"route_degrade_count", s.route_degrade_count},
        {"route_degrade_reason", s.route_degrade_reason},
        {"local_nat_type", s.local_nat_type},
        {"remote_nat_type", s.remote_nat_type},
        {"punch_strategy", s.punch_strategy},
        {"punch_stage", s.punch_stage},
        {"punch_epoch", s.punch_epoch},
        {"punch_elapsed_ms", s.punch_elapsed_ms},
        {"punch_firewall_blocked", s.punch_firewall_blocked},
        {"port_mapping_protocol", s.port_mapping_protocol},
        {"port_mapping_injected", s.port_mapping_injected},
        {"path_mtu", s.path_mtu},
        {"roam_rebind_count", s.roam_rebind_count},
        {"srtp_active", s.srtp_active},
        {"video_decoder", s.video_decoder},
        {"first_frame_ms",
         s.first_frame_ms >= 0.0 ? json(s.first_frame_ms) : json(nullptr)},
        {"decode_ms", s.decode_ms >= 0.0 ? json(s.decode_ms) : json(nullptr)},
        {"reconnect_count", s.reconnect_count},
    };
  }

  static nlohmann::json RouteChangeToJson(const ProbeRouteChange &ev) {
    return {
        {"event", "route_change"},
        {"timestamp_ms", ev.timestamp_ms},
        {"unix_timestamp_ms", ev.unix_timestamp_ms},
        {"from_traversal", ev.from_traversal},
        {"to_traversal", ev.to_traversal},
        {"local_candidate_type", ev.local_candidate_type},
        {"remote_candidate_type", ev.remote_candidate_type},
        {"relay_protocol", ev.relay_protocol},
        {"p2p_transport", ev.p2p_transport},
        {"reason", ev.reason},
        {"route_degrade_count", ev.route_degrade_count},
    };
  }

  static nlohmann::json SummaryToJson(const ProbeSummary &sum) {
    using nlohmann::json;
    return {
        {"event", "summary"},
        {"passed", sum.passed},
        {"exit_code", sum.exit_code},
        {"failures", sum.failures},
        {"sample_count", sum.sample_count},
        {"connected_ms",
         sum.connected_ms >= 0.0 ? json(sum.connected_ms) : json(nullptr)},
        {"first_frame_ms",
         sum.first_frame_ms >= 0.0 ? json(sum.first_frame_ms) : json(nullptr)},
        {"rtt_p50_ms",
         sum.rtt_p50_ms >= 0.0 ? json(sum.rtt_p50_ms) : json(nullptr)},
        {"rtt_p95_ms",
         sum.rtt_p95_ms >= 0.0 ? json(sum.rtt_p95_ms) : json(nullptr)},
        {"rtt_max_ms",
         sum.rtt_max_ms >= 0.0 ? json(sum.rtt_max_ms) : json(nullptr)},
        {"avg_fps", sum.avg_fps},
        {"min_fps", sum.min_fps},
        {"max_fps", sum.max_fps},
        {"avg_loss_rate", sum.avg_loss_rate},
        {"max_loss_rate", sum.max_loss_rate},
        {"p2p_ratio", sum.p2p_ratio},
        {"p2p_samples", sum.p2p_samples},
        {"relay_samples", sum.relay_samples},
        {"final_traversal", sum.final_traversal},
        {"total_degrades", sum.total_degrades},
        {"route_change_count", sum.route_change_count},
        {"max_frame_width", sum.max_frame_width},
        {"max_frame_height", sum.max_frame_height},
        {"last_frame_width", sum.last_frame_width},
        {"last_frame_height", sum.last_frame_height},
        {"reconnect_count", sum.reconnect_count},
    };
  }

  const std::vector<ProbeRouteChange> &RouteChanges() const {
    return route_changes_;
  }

private:
  uint64_t sample_count_ = 0;
  double connected_ms_ = -1.0;
  double first_frame_ms_ = -1.0;
  std::vector<double> rtt_samples_;
  double rtt_max_ms_ = -1.0;
  double fps_sum_ = 0.0;
  double min_fps_ = 0.0;
  double max_fps_ = 0.0;
  double loss_sum_ = 0.0;
  double max_loss_rate_ = 0.0;
  uint64_t p2p_samples_ = 0;
  uint64_t relay_samples_ = 0;
  std::string final_traversal_ = "unknown";
  uint32_t total_degrades_ = 0;
  uint32_t max_frame_width_ = 0;
  uint32_t max_frame_height_ = 0;
  uint32_t last_frame_width_ = 0;
  uint32_t last_frame_height_ = 0;
  uint32_t reconnect_count_ = 0;
  std::vector<ProbeRouteChange> route_changes_;
};

#ifndef CROSSDESK_CLI_PROBE_CORE_ONLY

inline bool WriteAllFd(int fd, const char *data, std::size_t size) {
  std::size_t offset = 0;
  while (offset < size) {
    const auto n = Write(fd, data + offset, size - offset);
    if (n > 0) {
      offset += static_cast<std::size_t>(n);
    } else if (n < 0 && (errno == EINTR || errno == EAGAIN)) {
      continue;
    } else {
      return false;
    }
  }
  return true;
}

inline std::string ReadPasswordFromFd(int fd) {
  if (fd < 0 || fd > 1024)
    throw std::runtime_error("password-fd out of range");
  std::string secret;
  ScopedStringWipe wipe(secret);
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (std::chrono::steady_clock::now() < deadline && !interrupted) {
    if (!WaitReadable(fd, 20))
      continue;
    char c = 0;
    const auto n = Read(fd, &c, 1);
    if (n == 0) {
      wipe.Release();
      return secret;
    }
    if (n < 0) {
#ifdef EWOULDBLOCK
      if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)
        continue;
#else
      if (errno == EINTR || errno == EAGAIN)
        continue;
#endif
      throw std::runtime_error("credential read failed");
    }
    if (c == '\n') {
      if (!secret.empty() && secret.back() == '\r') {
        secret.back() = '\0';
        secret.pop_back();
      }
      wipe.Release();
      return secret;
    }
    if (c == '\0' || secret.size() >= 256)
      throw std::runtime_error("invalid credentials");
    secret += c;
  }
  throw std::runtime_error("credential channel timeout");
}

inline std::string ResolveProbePassword(const ProbeCliOptions &opts) {
  if (opts.password_stdin)
    return ReadPasswordFromFd(0);
  if (opts.password_fd.has_value())
    return ReadPasswordFromFd(*opts.password_fd);
  for (const char *var : {"CROSSDECK_PASSWORD", "CROSSDESK_PASSWORD"}) {
    if (const char *env_pw = std::getenv(var); env_pw && *env_pw) {
      std::string value(env_pw);
      ScopedStringWipe wipe(value);
      if (value.size() > 256 || value.find('\0') != std::string::npos) {
        throw std::runtime_error(std::string(var) +
                                 " has invalid length or encoding");
      }
      wipe.Release();
      return value;
    }
  }
  try {
    return Password();
  } catch (const std::exception &) {
    if (interrupted)
      throw std::runtime_error("password entry interrupted");
    throw std::runtime_error(
        "remote password required; provide --password-fd, CROSSDECK_PASSWORD, "
        "or an interactive terminal");
  }
}

inline int RunProbeCommand(const std::vector<std::string> &args,
                           SessionOptions options) {
  using nlohmann::json;
  using Clock = std::chrono::steady_clock;

  ProbeCliOptions opts = ParseProbeArgs(args);
  if (opts.show_help) {
    std::cout << kProbeHelp;
    return kExitPass;
  }
  if (!opts.target_is_device_id) {
    std::cerr << "crossdeck-cli: headless probe currently requires a 9-digit "
                 "device ID (use 'crossdeck-cli connect <ip> --gui' for direct "
                 "LAN IP)\n";
    return kExitUsageError;
  }

  // Isolate original stdout BEFORE MiniRTC startup so stdout is strictly NDJSON.
  struct FdGuard {
    int fd = -1;
    explicit FdGuard(int v) : fd(v) {}
    ~FdGuard() {
      if (fd >= 0)
        Close(fd);
    }
  } isolated_out(Duplicate(1));
  if (isolated_out.fd < 0)
    throw std::runtime_error("cannot preserve stdout channel");
  if (Redirect(2, 1) < 0)
    throw std::runtime_error("cannot isolate stdout channel");

  auto emit = [&](const json &evt) {
    const std::string line =
        evt.dump(-1, ' ', false, json::error_handler_t::replace) + "\n";
    WriteAllFd(isolated_out.fd, line.data(), line.size());
  };

  if (opts.server.has_value())
    options.host = *opts.server;
  if (opts.port.has_value())
    options.port = *opts.port;
  if (opts.force_relay)
    options.force_relay = true;
  if (opts.timeout_sec.has_value())
    options.timeout = std::chrono::seconds(*opts.timeout_sec);
  if (opts.log_dir.has_value())
    options.log_directory = *opts.log_dir;
  if (opts.proxy.has_value()) {
    char normalized[MiniRtcSignalingProxyCapacity]{};
    if (MiniRtcNormalizeNetworkProxy(opts.proxy->data(), opts.proxy->size(),
                                     normalized, sizeof(normalized)) != 0 ||
        !*normalized) {
      throw std::invalid_argument("invalid network proxy address");
    }
    if (!options.proxy_username.empty() || !options.proxy_password.empty()) {
      if (options.network_proxy.empty()) {
        throw std::invalid_argument(
            "proxy credentials are scoped to CROSSDECK_NETWORK_PROXY / "
            "CROSSDESK_NETWORK_PROXY");
      }
      char original[MiniRtcSignalingProxyCapacity]{};
      if (MiniRtcNormalizeNetworkProxy(
              options.network_proxy.data(), options.network_proxy.size(),
              original, sizeof(original)) != 0 ||
          std::string_view(original) != normalized) {
        throw std::invalid_argument(
            "proxy credentials are scoped to CROSSDECK_NETWORK_PROXY / "
            "CROSSDESK_NETWORK_PROXY");
      }
    }
    options.network_proxy = normalized;
  }
  if (options.log_directory.empty())
    options.log_directory = Logs();

  options.probe_mode = true;
  options.tunnel_only = false;
  options.shell_only = false;
  options.video_codec = opts.codec;
  options.target_fps = opts.target_fps;
  options.fps = opts.target_fps;
  options.display = opts.display;
  options.preview_width = 3840;
  options.preview_height = 2160;
  options.max_bitrate_bps = 12000000;

  std::string password = ResolveProbePassword(opts);
  ScopedStringWipe password_wipe(password);
  if (interrupted)
    return 130;

  ControllerSession session;
  const auto probe_start = Clock::now();
  session.Connect(options, opts.normalized_device_id, std::move(password));
  SecureWipe(password);

  const auto handshake_timeout =
      std::chrono::duration_cast<std::chrono::milliseconds>(options.timeout);
  const bool got_host_info =
      session.WaitForHostInfo(handshake_timeout, &interrupted);

  if (interrupted) {
    session.Disconnect();
    return 130;
  }
  if (session.Finished() || !got_host_info) {
    const bool timed_out = !got_host_info && !session.Finished();
    const std::string err =
        timed_out ? "connection_timeout"
                  : (session.Error().empty() ? "connection_failed"
                                             : session.Error());
    const int code = ClassifyConnectionFailureExitCode(err, timed_out);
    emit({{"event", "summary"},
          {"passed", false},
          {"exit_code", code},
          {"error", err},
          {"failures", json::array({err})}});
    session.Disconnect();
    return code;
  }

  ProbeAggregator aggregator;
  {
    const auto st = session.Status();
    if (st.contains("connected_ms") && st["connected_ms"].is_number())
      aggregator.SetConnectedMs(st["connected_ms"].get<double>());
    emit({{"event", "connect"},
          {"target", opts.normalized_device_id},
          {"client_id", st.value("client_id", "")},
          {"connected_ms", st.value("connected_ms", json(nullptr))},
          {"host_name", st.value("host_name", "")},
          {"host_platform", st.value("platform", "unknown")},
          {"host_app_version", st.value("host_app_version", "")},
          {"codec", opts.codec},
          {"target_fps", opts.target_fps},
          {"displays", st.contains("displays") ? st["displays"].size() : 0},
          {"supports_remote_shell", st.value("supports_remote_shell", false)}});
  }

  auto flush_async_events = [&]() {
    for (const auto &rc : session.TakeRouteChanges()) {
      ProbeRouteChange prc{};
      prc.timestamp_ms = rc.timestamp_ms;
      prc.unix_timestamp_ms = rc.unix_timestamp_ms;
      prc.from_traversal = rc.from_traversal_name;
      prc.to_traversal = rc.to_traversal_name;
      prc.local_candidate_type = rc.local_candidate_type;
      prc.remote_candidate_type = rc.remote_candidate_type;
      prc.relay_protocol = rc.relay_protocol;
      prc.p2p_transport = rc.p2p_transport;
      prc.reason = rc.reason;
      prc.route_degrade_count = rc.route_degrade_count;
      aggregator.AddRouteChange(prc);
      emit(ProbeAggregator::RouteChangeToJson(prc));
    }
    for (const auto &p : session.TakePrivacyEvents()) {
      emit({{"event", "privacy"},
            {"timestamp_ms", p.timestamp_ms},
            {"state", p.state},
            {"supported", p.supported},
            {"input_block_supported", p.input_block_supported},
            {"overlay_active", p.overlay_active},
            {"input_blocked", p.input_blocked},
            {"remote_paused", p.remote_paused},
            {"physical_displays_off", p.physical_displays_off},
            {"lock_screen_supported", p.lock_screen_supported},
            {"revision", p.revision},
            {"local_unlock_revision", p.local_unlock_revision},
            {"reason", p.reason}});
    }
    for (const auto &sl : session.TakeScreenLockEvents()) {
      emit({{"event", "screen_lock"},
            {"timestamp_ms", sl.timestamp_ms},
            {"locked", sl.locked},
            {"unlockable", sl.unlockable},
            {"password_supported", sl.password_supported},
            {"pin_supported", sl.pin_supported},
            {"default_mode", sl.default_mode},
            {"cooldown_remaining_ms", sl.cooldown_remaining_ms},
            {"revision", sl.revision},
            {"platform", sl.platform},
            {"reason", sl.reason}});
    }
  };

  const auto interval = std::chrono::milliseconds(opts.interval_ms);
  const auto end_at = Clock::now() + std::chrono::seconds(opts.duration_sec);
  auto next_sample = Clock::now() + interval;
  uint64_t seq = 0;

  while (!interrupted) {
    session.Tick();
    flush_async_events();
    const auto now = Clock::now();
    if (now >= next_sample || session.Finished() || now >= end_at) {
      const auto st = session.Status();
      const auto &net = st["network"];
      ProbeSample s{};
      s.seq = ++seq;
      s.timestamp_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                           now - probe_start)
                           .count();
      s.unix_timestamp_ms =
          std::chrono::duration_cast<std::chrono::milliseconds>(
              std::chrono::system_clock::now().time_since_epoch())
              .count();
      s.rtt_ms = net.value("rtt_ms", -1.0);
      s.loss_rate = net.value("loss_rate", 0.0);
      s.rx_fps = st.value("rx_fps", 0.0);
      s.decode_fps = st.value("decode_fps", 0.0);
      s.frame_width = st.value("frame_width", 0u);
      s.frame_height = st.value("frame_height", 0u);
      s.video_bitrate_bps = net.value("video_bitrate_bps", 0u);
      s.video_rtp_packet_count = net.value("video_rtp_packet_count", 0u);
      s.traversal = net.value("traversal", 2);
      s.traversal_name = net.value("traversal_name", "unknown");
      s.relay_protocol = net.value("relay_protocol", "");
      s.p2p_transport = net.value("p2p_transport", "");
      s.local_candidate_type = net.value("local_candidate_type", "");
      s.remote_candidate_type = net.value("remote_candidate_type", "");
      s.route_degrade_count = net.value("route_degrade_count", 0u);
      s.route_degrade_reason = net.value("route_degrade_reason", "");
      s.local_nat_type = net.value("local_nat_type", "");
      s.remote_nat_type = net.value("remote_nat_type", "");
      s.punch_strategy = net.value("punch_strategy", "");
      s.punch_stage = net.value("punch_stage", "");
      s.punch_epoch = net.value("punch_epoch", 0u);
      s.punch_elapsed_ms = net.value("punch_elapsed_ms", 0u);
      s.punch_firewall_blocked = net.value("punch_firewall_blocked", false);
      s.port_mapping_protocol = net.value("port_mapping_protocol", "");
      s.port_mapping_injected = net.value("port_mapping_injected", false);
      s.path_mtu = net.value("path_mtu", 0u);
      s.roam_rebind_count = net.value("roam_rebind_count", 0u);
      s.srtp_active = net.value("srtp_active", false);
      s.video_decoder = net.value("video_decoder", "");
      if (st.contains("first_frame_ms") && st["first_frame_ms"].is_number())
        s.first_frame_ms = st["first_frame_ms"].get<double>();
      if (st.contains("decode_ms") && st["decode_ms"].is_number())
        s.decode_ms = st["decode_ms"].get<double>();
      s.reconnect_count = st.value("reconnect_count", 0u);

      aggregator.AddSample(s);
      emit(ProbeAggregator::SampleToJson(s));
      next_sample = now + interval;
      if (session.Finished() || now >= end_at)
        break;
    }
    const auto remaining_sample =
        std::chrono::duration_cast<std::chrono::milliseconds>(next_sample - now);
    const auto remaining_end =
        std::chrono::duration_cast<std::chrono::milliseconds>(end_at - now);
    const auto wait_ms = std::clamp(
        std::min(remaining_sample.count(), remaining_end.count()),
        int64_t(1), int64_t(25));
    session.WaitForEvents(std::chrono::milliseconds(wait_ms));
  }

  flush_async_events();
  const auto final_status = session.Status();
  auto summary = aggregator.Summarize(opts.thresholds);
  json summary_json = ProbeAggregator::SummaryToJson(summary);
  if (final_status.contains("privacy_status"))
    summary_json["privacy_status"] = final_status["privacy_status"];
  if (final_status.contains("screen_lock_status"))
    summary_json["screen_lock_status"] = final_status["screen_lock_status"];
  if (final_status.contains("video_codec_status"))
    summary_json["video_codec_status"] = final_status["video_codec_status"];
  if (final_status.contains("service_status"))
    summary_json["service_status"] = final_status["service_status"];
  if (session.Finished() && !session.Error().empty())
    summary_json["disconnect_error"] = session.Error();
  emit(summary_json);
  session.Disconnect();
  return interrupted ? 130 : summary.exit_code;
}

#endif // CROSSDESK_CLI_PROBE_CORE_ONLY

} // namespace crossdesk::cli::probe

#endif // _CROSSDECK_CLI_PROBE_COMMAND_H_
