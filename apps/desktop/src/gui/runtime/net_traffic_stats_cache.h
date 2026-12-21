/*
 * @Author: DI JUNKUN
 * @Date: 2026-09-26
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _NET_TRAFFIC_STATS_CACHE_H_
#define _NET_TRAFFIC_STATS_CACHE_H_

#include <atomic>
#include <cstring>
#include <mutex>
#include <string>

#include "minirtc.h"
#include "remote_action.h"
#include "runtime/connection_latency.h"

namespace crossdesk::gui_detail {

// Fields are independent observations and may come from different reports.
// Relaxed accesses keep scalar fields safe without publishing other state;
// codec names and the selected endpoint pair are copied under one mutex.
class NetTrafficStatsCache {
  static_assert(std::atomic<uint32_t>::is_always_lock_free &&
                    std::atomic<int32_t>::is_always_lock_free &&
                    std::atomic<MiniRtcRoutePreference>::is_always_lock_free &&
                    std::atomic<float>::is_always_lock_free &&
                    std::atomic<double>::is_always_lock_free &&
                    std::atomic<bool>::is_always_lock_free,
                "Network statistics require lock-free scalar atomics");

 public:
  using Clock = std::chrono::steady_clock;

  struct VideoCodecNames {
    std::string remote_encoder;
    std::string capture_method;
    std::string local_decoder;
    std::string hevc_timeout_stream;
  };

  void StoreRemoteVideoStatus(const VideoCodecStatus& status) {
    std::lock_guard lock(text_mutex_);
    codecs_.remote_encoder = status.encoder;
    codecs_.hevc_timeout_stream = status.hevc_timeout_stream;
    codecs_.capture_method = status.capture_method;
  }

  VideoCodecNames LoadVideoCodecs() const {
    std::lock_guard lock(text_mutex_);
    return codecs_;
  }

  void Store(const MiniRtcNetTrafficStats& stats) {
    {
      std::lock_guard lock(text_mutex_);
      AssignBounded(relay_protocol_, stats.relay_protocol);
      AssignBounded(local_endpoint_, stats.local_endpoint);
      AssignBounded(remote_endpoint_, stats.remote_endpoint);
      AssignBounded(local_encoder_, stats.video_encoder);
      AssignBounded(codecs_.local_decoder, stats.video_decoder);
      AssignBounded(local_nat_type_, stats.local_nat_type);
      AssignBounded(remote_nat_type_, stats.remote_nat_type);
      AssignBounded(punch_strategy_, stats.punch_strategy);
      AssignBounded(punch_stage_, stats.punch_stage);
      AssignBounded(port_mapping_protocol_, stats.port_mapping_protocol);
      AssignBounded(port_mapping_endpoint_, stats.port_mapping_endpoint);
      AssignBounded(route_degrade_reason_, stats.route_degrade_reason);
      AssignBounded(local_nat_filter_, stats.local_nat_filter);
      AssignBounded(tcp_nat_type_, stats.tcp_nat_type);
      AssignBounded(p2p_transport_, stats.p2p_transport);
      AssignBounded(local_candidate_type_, stats.local_candidate_type);
      AssignBounded(remote_candidate_type_, stats.remote_candidate_type);
    }
    video_inbound_stats_.Store(stats.video_inbound_stats);
    video_outbound_stats_.Store(stats.video_outbound_stats);
    audio_inbound_stats_.Store(stats.audio_inbound_stats);
    audio_outbound_stats_.Store(stats.audio_outbound_stats);
    data_inbound_stats_.Store(stats.data_inbound_stats);
    data_outbound_stats_.Store(stats.data_outbound_stats);
    total_inbound_stats_.Store(stats.total_inbound_stats);
    total_outbound_stats_.Store(stats.total_outbound_stats);
    srtp_active_.store(stats.srtp_active, std::memory_order_relaxed);
    rtt_ms_.store(stats.rtt_ms, std::memory_order_relaxed);
    local_nat_step_.store(stats.local_nat_step, std::memory_order_relaxed);
    remote_nat_step_.store(stats.remote_nat_step, std::memory_order_relaxed);
    punch_epoch_.store(stats.punch_epoch, std::memory_order_relaxed);
    punch_elapsed_ms_.store(stats.punch_elapsed_ms, std::memory_order_relaxed);
    punch_firewall_blocked_.store(stats.punch_firewall_blocked,
                                  std::memory_order_relaxed);
    route_degrade_count_.store(stats.route_degrade_count,
                               std::memory_order_relaxed);
    route_preference_.store(stats.route_preference, std::memory_order_relaxed);
    port_mapping_renew_count_.store(stats.port_mapping_renew_count,
                                    std::memory_order_relaxed);
    multi_egress_ip_count_.store(stats.multi_egress_ip_count,
                                 std::memory_order_relaxed);
    captive_portal_detected_.store(stats.captive_portal_detected,
                                   std::memory_order_relaxed);
    path_mtu_.store(stats.path_mtu, std::memory_order_relaxed);
    roam_rebind_count_.store(stats.roam_rebind_count,
                             std::memory_order_relaxed);
    port_mapping_injected_.store(stats.port_mapping_injected,
                                 std::memory_order_relaxed);
    connection_latency_.Update(stats.rtt_ms);
    last_report_ms_.store(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            Clock::now().time_since_epoch()).count(),
        std::memory_order_relaxed);
  }

  void StoreRoutePreference(MiniRtcRoutePreference preference) {
    route_preference_.store(preference, std::memory_order_relaxed);
  }

  MiniRtcNetTrafficStats Load() const {
    MiniRtcNetTrafficStats stats{};
    {
      std::lock_guard lock(text_mutex_);
      CopyBounded(relay_protocol_, stats.relay_protocol);
      CopyBounded(local_endpoint_, stats.local_endpoint);
      CopyBounded(remote_endpoint_, stats.remote_endpoint);
      CopyBounded(local_encoder_, stats.video_encoder);
      CopyBounded(codecs_.local_decoder, stats.video_decoder);
      CopyBounded(local_nat_type_, stats.local_nat_type);
      CopyBounded(remote_nat_type_, stats.remote_nat_type);
      CopyBounded(punch_strategy_, stats.punch_strategy);
      CopyBounded(punch_stage_, stats.punch_stage);
      CopyBounded(port_mapping_protocol_, stats.port_mapping_protocol);
      CopyBounded(port_mapping_endpoint_, stats.port_mapping_endpoint);
      CopyBounded(route_degrade_reason_, stats.route_degrade_reason);
      CopyBounded(local_nat_filter_, stats.local_nat_filter);
      CopyBounded(tcp_nat_type_, stats.tcp_nat_type);
      CopyBounded(p2p_transport_, stats.p2p_transport);
      CopyBounded(local_candidate_type_, stats.local_candidate_type);
      CopyBounded(remote_candidate_type_, stats.remote_candidate_type);
    }
    stats.video_inbound_stats = video_inbound_stats_.Load();
    stats.video_outbound_stats = video_outbound_stats_.Load();
    stats.audio_inbound_stats = audio_inbound_stats_.Load();
    stats.audio_outbound_stats = audio_outbound_stats_.Load();
    stats.data_inbound_stats = data_inbound_stats_.Load();
    stats.data_outbound_stats = data_outbound_stats_.Load();
    stats.total_inbound_stats = total_inbound_stats_.Load();
    stats.total_outbound_stats = total_outbound_stats_.Load();
    stats.srtp_active = srtp_active_.load(std::memory_order_relaxed);
    stats.rtt_ms = rtt_ms_.load(std::memory_order_relaxed);
    stats.local_nat_step = local_nat_step_.load(std::memory_order_relaxed);
    stats.remote_nat_step = remote_nat_step_.load(std::memory_order_relaxed);
    stats.punch_epoch = punch_epoch_.load(std::memory_order_relaxed);
    stats.punch_elapsed_ms = punch_elapsed_ms_.load(std::memory_order_relaxed);
    stats.punch_firewall_blocked =
        punch_firewall_blocked_.load(std::memory_order_relaxed);
    stats.route_degrade_count =
        route_degrade_count_.load(std::memory_order_relaxed);
    stats.route_preference = route_preference_.load(std::memory_order_relaxed);
    stats.port_mapping_renew_count =
        port_mapping_renew_count_.load(std::memory_order_relaxed);
    stats.multi_egress_ip_count =
        multi_egress_ip_count_.load(std::memory_order_relaxed);
    stats.captive_portal_detected =
        captive_portal_detected_.load(std::memory_order_relaxed);
    stats.path_mtu = path_mtu_.load(std::memory_order_relaxed);
    stats.roam_rebind_count =
        roam_rebind_count_.load(std::memory_order_relaxed);
    stats.port_mapping_injected =
        port_mapping_injected_.load(std::memory_order_relaxed);
    return stats;
  }

  uint32_t DataOutboundBitrate() const {
    return data_outbound_stats_.bitrate.load(std::memory_order_relaxed);
  }

  std::optional<double> SmoothedRttMs(
      ConnectionLatencyStats::Clock::time_point now =
          ConnectionLatencyStats::Clock::now()) const {
    return connection_latency_.Get(now);
  }

  void ResetLatency() { connection_latency_.Reset(); }

  bool HasRecentReport(Clock::time_point now = Clock::now()) const {
    const auto last_report = last_report_ms_.load(std::memory_order_relaxed);
    const auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                            now.time_since_epoch()).count();
    return last_report > 0 && now_ms - last_report < 3000;
  }

  void Reset() {
    Store(MiniRtcEmptyNetTrafficStats());
    {
      std::lock_guard lock(text_mutex_);
      codecs_ = {};
    }
    ResetLatency();
    last_report_ms_.store(0, std::memory_order_relaxed);
  }

 private:
  template <size_t N>
  static void AssignBounded(std::string& dst, const char (&src)[N]) {
    dst.assign(src, strnlen(src, N));
  }

  template <size_t N>
  static void CopyBounded(const std::string& src, char (&dst)[N]) {
    static_assert(N > 0, "Fixed-size string buffer must have positive capacity");
    const size_t len = src.copy(dst, N - 1);
    dst[len] = '\0';
  }

  struct InboundStats {
    void Store(const MiniRtcInboundStats& stats) {
      bitrate.store(stats.bitrate, std::memory_order_relaxed);
      rtp_packet_count.store(stats.rtp_packet_count, std::memory_order_relaxed);
      loss_rate.store(stats.loss_rate, std::memory_order_relaxed);
    }

    MiniRtcInboundStats Load() const {
      return {bitrate.load(std::memory_order_relaxed),
              rtp_packet_count.load(std::memory_order_relaxed),
              loss_rate.load(std::memory_order_relaxed)};
    }

    std::atomic<uint32_t> bitrate{0};
    std::atomic<uint32_t> rtp_packet_count{0};
    std::atomic<float> loss_rate{0};
  };

  struct OutboundStats {
    void Store(const MiniRtcOutboundStats& stats) {
      bitrate.store(stats.bitrate, std::memory_order_relaxed);
      rtp_packet_count.store(stats.rtp_packet_count, std::memory_order_relaxed);
    }

    MiniRtcOutboundStats Load() const {
      return {bitrate.load(std::memory_order_relaxed),
              rtp_packet_count.load(std::memory_order_relaxed)};
    }

    std::atomic<uint32_t> bitrate{0};
    std::atomic<uint32_t> rtp_packet_count{0};
  };

  InboundStats video_inbound_stats_;
  OutboundStats video_outbound_stats_;
  InboundStats audio_inbound_stats_;
  OutboundStats audio_outbound_stats_;
  InboundStats data_inbound_stats_;
  OutboundStats data_outbound_stats_;
  InboundStats total_inbound_stats_;
  OutboundStats total_outbound_stats_;
  std::atomic<bool> srtp_active_{false};
  std::atomic<double> rtt_ms_{-1};
  std::atomic<int32_t> local_nat_step_{0};
  std::atomic<int32_t> remote_nat_step_{0};
  std::atomic<uint32_t> punch_epoch_{0};
  std::atomic<uint32_t> punch_elapsed_ms_{0};
  std::atomic<bool> punch_firewall_blocked_{false};
  std::atomic<uint32_t> route_degrade_count_{0};
  std::atomic<MiniRtcRoutePreference> route_preference_{MiniRtcRouteAuto};
  std::atomic<uint32_t> port_mapping_renew_count_{0};
  std::atomic<uint32_t> multi_egress_ip_count_{0};
  std::atomic<bool> captive_portal_detected_{false};
  std::atomic<uint32_t> path_mtu_{0};
  std::atomic<uint32_t> roam_rebind_count_{0};
  std::atomic<bool> port_mapping_injected_{false};
  std::atomic<int64_t> last_report_ms_{0};
  ConnectionLatencyStats connection_latency_;
  mutable std::mutex text_mutex_;
  std::string local_encoder_;
  std::string local_endpoint_;
  std::string relay_protocol_;
  std::string remote_endpoint_;
  std::string local_nat_type_;
  std::string remote_nat_type_;
  std::string punch_strategy_;
  std::string punch_stage_;
  std::string port_mapping_protocol_;
  std::string port_mapping_endpoint_;
  std::string route_degrade_reason_;
  std::string local_nat_filter_;
  std::string tcp_nat_type_;
  std::string p2p_transport_;
  std::string local_candidate_type_;
  std::string remote_candidate_type_;
  VideoCodecNames codecs_;
};

}  // namespace crossdesk::gui_detail

#endif
