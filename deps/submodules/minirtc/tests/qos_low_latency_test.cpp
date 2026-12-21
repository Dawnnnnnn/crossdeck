#include "congestion_control.h"
#include "nack_requester.h"
#include "native_video_frame.h"
#include "pacing_controller.h"
#include "pacing_policy.h"
#include "video_recovery_timing.h"

#include <cstdint>
#include <iostream>
#include <memory>
#include <vector>

namespace {

bool Expect(bool condition, const char* message) {
  if (condition) return true;
  std::cerr << "FAIL: " << message << '\n';
  return false;
}

class FakeClock final : public minirtc::webrtc::Clock {
 public:
  explicit FakeClock(int64_t start_ms) : now_ms_(start_ms) {}

  minirtc::webrtc::Timestamp CurrentTime() override {
    return minirtc::webrtc::Timestamp::Millis(now_ms_);
  }

  minirtc::webrtc::NtpTime ConvertTimestampToNtpTime(
      minirtc::webrtc::Timestamp timestamp) override {
    return minirtc::webrtc::NtpTime(
        static_cast<uint32_t>(timestamp.seconds()), 0);
  }

  void AdvanceMs(int64_t delta_ms) { now_ms_ += delta_ms; }

 private:
  int64_t now_ms_;
};

minirtc::webrtc::TransportPacketsFeedback MakeFeedback(
    int64_t feedback_time_ms, int64_t wire_rtt_ms, int count,
    int64_t packet_bytes = 1200, int64_t spacing_ms = 2,
    int64_t* next_seq = nullptr) {
  using namespace minirtc::webrtc;
  TransportPacketsFeedback report;
  report.feedback_time = Timestamp::Millis(feedback_time_ms);
  report.data_in_flight = DataSize::Bytes(2400);
  const int64_t base_send_ms =
      feedback_time_ms - wire_rtt_ms - count * spacing_ms;
  for (int i = 0; i < count; ++i) {
    PacketResult p;
    if (next_seq) {
      p.sent_packet.sequence_number = (*next_seq)++;
    }
    p.sent_packet.send_time = Timestamp::Millis(base_send_ms + i * spacing_ms);
    p.sent_packet.size = DataSize::Bytes(packet_bytes);
    p.sent_packet.audio = false;
    p.sent_packet.probe_padding = false;
    p.receive_time =
        Timestamp::Millis(base_send_ms + i * spacing_ms + wire_rtt_ms / 2);
    p.arrival_time_offset =
        Timestamp::Millis(feedback_time_ms) - p.sent_packet.send_time -
        TimeDelta::Millis(wire_rtt_ms);
    report.packet_feedbacks.push_back(p);
  }
  return report;
}

bool TestCongestionControlLowRttP2p() {
  using namespace minirtc;
  using namespace minirtc::webrtc;
  bool ok = true;

  StartingBitrates starting;
  starting.direct_bps = 6'000'000;
  starting.relay_bps = 2'000'000;
  CongestionControl cc(starting, /*disable_receiver_padding_probing=*/true);

  int64_t now_ms = 10'000;
  cc.SetRelayPath(false, Timestamp::Millis(now_ms));

  ProcessInterval tick;
  tick.at_time = Timestamp::Millis(now_ms);
  tick.data_in_flight = DataSize::Zero();
  cc.OnProcessInterval(tick);

  // Establish a clean 10 ms direct P2P baseline with lossless feedback.
  for (int i = 0; i < 6; ++i) {
    now_ms += 40;
    cc.OnSentPacket(1200, Timestamp::Millis(now_ms - 15),
                    PacedPacketInfo::kNotAProbe, /*is_video=*/true,
                    DataSize::Bytes(2400));
    cc.OnTransportPacketsFeedback(MakeFeedback(now_ms, /*wire_rtt_ms=*/10, 6));
  }

  const PacerConfig healthy_pacer = cc.GetPacingRates(Timestamp::Millis(now_ms));
  ok &= Expect(healthy_pacer.max_hold_back_window.has_value() &&
                   *healthy_pacer.max_hold_back_window == TimeDelta::Zero(),
               "healthy lossless 10ms P2P pacer config should set 0ms hold-back window");
  ok &= Expect(healthy_pacer.adaptive_burst_enabled.has_value() &&
                   *healthy_pacer.adaptive_burst_enabled,
               "healthy 10ms P2P pacer config should enable AIMD adaptive burst");
  ok &= Expect(healthy_pacer.max_burst_size.has_value() &&
                   *healthy_pacer.max_burst_size == kAimdBurstCeiling,
               "healthy 10ms P2P pacer config should allow up to 128 KB burst ceiling");
  ok &= Expect(!healthy_pacer.congestion_backoff,
               "healthy 10ms P2P must not signal congestion backoff");
  const DataRate baseline_pacing = healthy_pacer.data_rate();

  // Simulate a 1.6 s video idle gap; on a clean 10 ms P2P link, VideoResumeLimit
  // must NOT brutally choke down to 1.5 Mbps.
  const int64_t after_idle_ms = now_ms + 1600;
  tick.at_time = Timestamp::Millis(after_idle_ms);
  tick.data_in_flight = DataSize::Zero();
  cc.OnProcessInterval(tick);

  const auto resume_limit = cc.VideoResumeLimit(Timestamp::Millis(after_idle_ms));
  ok &= Expect(!resume_limit.has_value() ||
                   *resume_limit >= DataRate::BitsPerSec(starting.direct_bps),
               "healthy 10ms P2P VideoResumeLimit must not choke below starting_rate");

  // Resume active packets and inject a brief lossless 55 ms Wi-Fi RTT spike
  // within 80 ms of the last low-RTT report. Pacer must NOT drop to 1.0x
  // burst_hold on this transient spike.
  const int64_t spike_base_ms = after_idle_ms + 40;
  for (int i = 0; i < 3; ++i) {
    const int64_t t = spike_base_ms + i * 30;
    cc.OnSentPacket(1200, Timestamp::Millis(t - 10),
                    PacedPacketInfo::kNotAProbe, /*is_video=*/true,
                    DataSize::Bytes(2400));
    cc.OnTransportPacketsFeedback(MakeFeedback(t, /*wire_rtt_ms=*/10, 6));
  }
  const int64_t pre_spike_ms = spike_base_ms + 60;
  const DataRate pre_spike_pacing =
      cc.GetPacingRates(Timestamp::Millis(pre_spike_ms)).data_rate();

  const int64_t spike_ms = pre_spike_ms + 60;
  cc.OnSentPacket(1200, Timestamp::Millis(spike_ms - 20),
                  PacedPacketInfo::kNotAProbe, /*is_video=*/true,
                  DataSize::Bytes(2400));
  cc.OnTransportPacketsFeedback(MakeFeedback(spike_ms, /*wire_rtt_ms=*/55, 6));
  const DataRate during_spike_pacing =
      cc.GetPacingRates(Timestamp::Millis(spike_ms)).data_rate();
  ok &= Expect(during_spike_pacing >= pre_spike_pacing * 0.9,
               "brief lossless Wi-Fi RTT spike must not slash pacing to 1.0x");
  ok &= Expect(baseline_pacing > DataRate::Zero(),
               "baseline pacing rate must be positive");

  // Sustained queue growth (>150 ms past last low-RTT report) MUST engage
  // burst_hold and return hold-back window to 5 ms.
  const int64_t sustained_ms = pre_spike_ms + 220;
  cc.OnSentPacket(1200, Timestamp::Millis(sustained_ms - 20),
                  PacedPacketInfo::kNotAProbe, /*is_video=*/true,
                  DataSize::Bytes(2400));
  cc.OnTransportPacketsFeedback(
      MakeFeedback(sustained_ms, /*wire_rtt_ms=*/65, 6));
  const PacerConfig congested_pacer =
      cc.GetPacingRates(Timestamp::Millis(sustained_ms));
  ok &= Expect(congested_pacer.max_hold_back_window.has_value() &&
                   *congested_pacer.max_hold_back_window == TimeDelta::Millis(5),
               "sustained queue growth must revert hold-back window to 5ms");
  ok &= Expect(congested_pacer.adaptive_burst_enabled.has_value() &&
                   !*congested_pacer.adaptive_burst_enabled,
               "sustained queue growth must disable adaptive burst straight-through");
  ok &= Expect(congested_pacer.congestion_backoff,
               "sustained queue growth must trigger AIMD burst backoff");
  ok &= Expect(congested_pacer.data_rate() < pre_spike_pacing * 0.6,
               "sustained queue growth must reduce pacing headroom");

  // Switching to Relay must restore 5 ms hold-back window.
  cc.SetRelayPath(true, Timestamp::Millis(sustained_ms + 50),
                  /*route_changed=*/true);
  const PacerConfig relay_pacer =
      cc.GetPacingRates(Timestamp::Millis(sustained_ms + 50));
  ok &= Expect(relay_pacer.max_hold_back_window.has_value() &&
                   *relay_pacer.max_hold_back_window == TimeDelta::Millis(5),
               "relay path must use 5ms hold-back window");
  ok &= Expect(relay_pacer.adaptive_burst_enabled.has_value() &&
                   !*relay_pacer.adaptive_burst_enabled,
               "relay path must keep adaptive burst disabled");

  return ok;
}

bool TestNackRequesterLowRtt() {
  using namespace minirtc;
  using namespace minirtc::webrtc;
  bool ok = true;

  auto clock = std::make_shared<FakeClock>(5000);
  NackRequester nack(clock);
  nack.UpdateRtt(10);

  // Clean 10 ms P2P link with zero observed reordering: packet gap triggers
  // an immediate NACK on arrival without waiting for a timer tick.
  ok &= Expect(nack.OnReceivedPacket(100, NackRequester::PacketSource::kOriginal)
                   .empty(),
               "initial packet must not trigger NACK");
  const auto immediate =
      nack.OnReceivedPacket(102, NackRequester::PacketSource::kOriginal);
  ok &= Expect(immediate.size() == 1 && immediate[0] == 101,
               "clean 10ms P2P gap must trigger immediate NACK");
  nack.OnNackBatchSent(immediate, true);

  // Recover 101 via RTX so reordering histogram stays clean.
  clock->AdvanceMs(10);
  ok &= Expect(nack.OnReceivedPacket(101, NackRequester::PacketSource::kRtx)
                   .empty(),
               "RTX recovery must not emit new NACK");

  // Two-packet loss (103, 104 missing; 105 arrives): retry interval must use
  // RTT-bounded slack (<= 20 ms at 10 ms RTT) rather than 30 ms fixed slack.
  clock->AdvanceMs(5);
  const auto batch =
      nack.OnReceivedPacket(105, NackRequester::PacketSource::kOriginal);
  ok &= Expect(batch.size() == 2,
               "two missing packets on clean 10ms P2P must NACK immediately");
  nack.OnNackBatchSent(batch, true);
  const Timestamp next_retry = nack.NextNackTime();
  const int64_t retry_wait_ms = (next_retry - clock->CurrentTime()).ms();
  ok &= Expect(retry_wait_ms >= 10 && retry_wait_ms <= 20,
               "10ms P2P multi-packet NACK retry wait must be bounded to <= 20ms");

  // Once an original out-of-order packet arrives (reordering observed),
  // subsequent gaps must re-enable the RTT-based reorder wait.
  clock->AdvanceMs(3);
  nack.OnReceivedPacket(103, NackRequester::PacketSource::kOriginal);
  nack.ClearUpTo(105);
  clock->AdvanceMs(10);
  const auto after_reorder =
      nack.OnReceivedPacket(107, NackRequester::PacketSource::kOriginal);
  ok &= Expect(after_reorder.empty(),
               "observed reordering must defer immediate NACK to guard against false NACK");

  // After the recent reordering window clears with clean in-order arrivals,
  // 0 ms immediate NACK must automatically recover instead of staying disabled
  // for the rest of the session.
  nack.ClearUpTo(107);
  clock->AdvanceMs(3100);
  ok &= Expect(nack.OnReceivedPacket(108, NackRequester::PacketSource::kOriginal)
                   .empty(),
               "in-order packet after clean window must not trigger NACK");
  const auto recovered_immediate =
      nack.OnReceivedPacket(110, NackRequester::PacketSource::kOriginal);
  ok &= Expect(recovered_immediate.size() == 1 && recovered_immediate[0] == 109,
               "clean window after transient reorder must re-enable 0ms immediate NACK");

  return ok;
}

class RecordingPacketSender final
    : public minirtc::webrtc::PacingController::PacketSender {
 public:
  void SendPacket(std::unique_ptr<minirtc::webrtc::RtpPacketToSend> packet,
                  const minirtc::webrtc::PacedPacketInfo&) override {
    sent_types.push_back(*packet->packet_type());
    sent_bytes += static_cast<int64_t>(packet->payload_size());
  }
  std::vector<std::unique_ptr<minirtc::webrtc::RtpPacketToSend>> FetchFec()
      override {
    return {};
  }
  std::vector<std::unique_ptr<minirtc::webrtc::RtpPacketToSend>>
  GeneratePadding(minirtc::webrtc::DataSize) override {
    return {};
  }

  std::vector<minirtc::webrtc::RtpPacketMediaType> sent_types;
  int64_t sent_bytes = 0;
};

bool TestPacingControllerAimdState() {
  using namespace minirtc::webrtc;
  bool ok = true;

  FakeClock clock(1000);
  RecordingPacketSender sender;
  auto cfg = PacingController::DefaultConfiguration();
  cfg.keyframe_flushing = true;
  cfg.drain_large_queues = false;
  cfg.send_burst_interval = TimeDelta::Millis(5);
  PacingController pacer(&clock, &sender, cfg);
  pacer.SetProbingEnabled(false);

  // Disabled by default until CongestionControl reports a healthy direct path.
  pacer.SetPacingRates(DataRate::BitsPerSec(6'250'000), DataRate::Zero());
  ok &= Expect(pacer.EffectiveAdaptiveBurstSize() == DataSize::Zero(),
               "adaptive burst must stay disabled before healthy path confirmation");

  // Enabling adaptive burst exposes the 32 KB initial window at startup pacing rate.
  pacer.SetMaxBurstSize(kAimdBurstCeiling);
  pacer.SetAdaptiveBurstEnabled(true);
  ok &= Expect(pacer.AdaptiveBurstWindow() == kAimdBurstInitial,
               "PacingController AIMD window should initialize at 32 KB");
  ok &= Expect(pacer.EffectiveAdaptiveBurstSize() == kAimdBurstInitial,
               "6.25 Mbps pacing rate must permit full 32 KB initial adaptive burst");

  // On a narrow link, effective adaptive burst is safely rate-bounded.
  pacer.SetPacingRates(DataRate::BitsPerSec(800'000), DataRate::Zero());
  ok &= Expect(pacer.EffectiveAdaptiveBurstSize() == DataSize::Bytes(10'000),
               "narrow pacing rate must cap effective adaptive burst to 100ms wire debt");

  // Entering congestion shrinks AIMD window by beta=0.85 and disables immediate burst.
  pacer.SetPacingRates(DataRate::BitsPerSec(20'000'000), DataRate::Zero());
  const DataSize before_backoff = pacer.AdaptiveBurstWindow();
  pacer.SetCongested(true);
  ok &= Expect(pacer.AdaptiveBurstWindow() < before_backoff,
               "entering congestion must shrink AIMD burst window");
  ok &= Expect(pacer.EffectiveAdaptiveBurstSize() == DataSize::Zero(),
               "congested pacer must return zero effective adaptive burst");

  // Clearing congestion restores effective burst at the backed-off window,
  // while route reset restores the initial window and disables until confirmed.
  pacer.SetCongested(false);
  ok &= Expect(pacer.EffectiveAdaptiveBurstSize() == pacer.AdaptiveBurstWindow(),
               "clearing congestion must re-enable effective burst at current window");

  // Direct burst mode (<=15 ms lossless direct link) immediately unlocks full
  // frame burst ceiling (up to 128 KB, rate-bounded) without waiting for 24s
  // AIMD ramp-up, and reverts immediately when disabled or congested.
  pacer.SetPacingRates(DataRate::BitsPerSec(50'000'000), DataRate::Zero());
  pacer.SetDirectBurstEnabled(true);
  ok &= Expect(pacer.EffectiveAdaptiveBurstSize() == kAimdBurstCeiling,
               "direct burst mode on fast link must immediately unlock 128 KB burst");
  pacer.SetPacingRates(DataRate::BitsPerSec(800'000), DataRate::Zero());
  ok &= Expect(pacer.EffectiveAdaptiveBurstSize() == DataSize::Bytes(10'000),
               "direct burst mode must remain safely rate-bounded on narrow links");
  pacer.SetPacingRates(DataRate::BitsPerSec(50'000'000), DataRate::Zero());
  pacer.SetDirectBurstEnabled(false);
  ok &= Expect(pacer.EffectiveAdaptiveBurstSize() == pacer.AdaptiveBurstWindow(),
               "disabling direct burst mode must fall back cleanly to AIMD window");

  pacer.ResetAdaptiveBurst();
  ok &= Expect(pacer.AdaptiveBurstWindow() == kAimdBurstInitial &&
                   pacer.EffectiveAdaptiveBurstSize() == DataSize::Zero(),
               "route reset must restore initial AIMD window and disable until confirmed");

  return ok;
}

bool TestCongestionControlHealthyAlrAndWifiJitter() {
  using namespace minirtc;
  using namespace minirtc::webrtc;
  bool ok = true;

  StartingBitrates starting;
  starting.direct_bps = 2'500'000;
  starting.relay_bps = 1'500'000;
  CongestionControl cc(starting, /*disable_receiver_padding_probing=*/true,
                       RelayQosConfig::FromEnvironment(),
                       kMaxScreenNetworkBitrateBps);

  int64_t now_ms = 20'000;
  int64_t seq = 1;
  cc.SetRelayPath(false, Timestamp::Millis(now_ms));

  ProcessInterval tick;
  tick.at_time = Timestamp::Millis(now_ms);
  tick.data_in_flight = DataSize::Zero();
  cc.OnProcessInterval(tick);

  NetworkAvailability avail;
  avail.at_time = Timestamp::Millis(now_ms);
  avail.network_available = true;
  auto probe_clusters = cc.OnNetworkAvailability(avail).probe_cluster_configs;

  // Send an initial video packet so startup probing is armed, then deliver a
  // fast LAN probe (> 20 Mbps) so loss_based_target_rate >> starting_rate * 2
  // (reproducing the high-BWE LAN environment from real diagnostics).
  now_ms += 10;
  cc.OnSentPacket(1200, Timestamp::Millis(now_ms), PacedPacketInfo::kNotAProbe,
                  /*is_video=*/true, DataSize::Bytes(1200));
  tick.at_time = Timestamp::Millis(now_ms);
  tick.data_in_flight = DataSize::Bytes(1200);
  if (probe_clusters.empty()) {
    probe_clusters = cc.OnProcessInterval(tick).probe_cluster_configs;
  }
  ok &= Expect(!probe_clusters.empty(),
               "startup LAN network availability must arm a probe cluster");
  if (!probe_clusters.empty()) {
    const int cluster_id = probe_clusters.front().id;
    now_ms += 20;
    TransportPacketsFeedback probe_fb;
    probe_fb.feedback_time = Timestamp::Millis(now_ms);
    probe_fb.data_in_flight = DataSize::Bytes(12000);
    for (int i = 0; i < 10; ++i) {
      const int64_t send_us = (now_ms - 10) * 1000 + i * 250;
      cc.OnSentPacket(1200, Timestamp::Micros(send_us), cluster_id,
                      /*is_video=*/true, DataSize::Bytes(1200 * (i + 1)));
      PacketResult p;
      p.sent_packet.sequence_number = seq++;
      p.sent_packet.send_time = Timestamp::Micros(send_us);
      p.sent_packet.size = DataSize::Bytes(1200);
      p.sent_packet.pacing_info.probe_cluster_id = cluster_id;
      p.sent_packet.pacing_info.probe_cluster_min_probes = 5;
      p.sent_packet.pacing_info.probe_cluster_min_bytes = 2400;
      p.receive_time = Timestamp::Micros(send_us + 2500);
      p.arrival_time_offset =
          Timestamp::Millis(now_ms) - p.sent_packet.send_time -
          TimeDelta::Millis(5);
      probe_fb.packet_feedbacks.push_back(p);
    }
    cc.OnProbeCompleted(cluster_id, 10, Timestamp::Millis(now_ms - 5));
    cc.OnTransportPacketsFeedback(std::move(probe_fb));
  }

  for (int i = 0; i < 40; ++i) {
    now_ms += 40;
    cc.OnSentPacket(1200, Timestamp::Millis(now_ms - 8),
                    PacedPacketInfo::kNotAProbe, /*is_video=*/true,
                    DataSize::Bytes(2400));
    auto fb = MakeFeedback(now_ms, /*wire_rtt_ms=*/5, 4, 1200, 1, &seq);
    cc.OnTransportPacketsFeedback(std::move(fb));
    tick.at_time = Timestamp::Millis(now_ms);
    tick.data_in_flight = DataSize::Bytes(2400);
    cc.OnProcessInterval(tick);
  }

  // Healthy lossless LAN in ALR with settled_packets >= 20 must NOT keep
  // alr_pacing_limit_ finite or disable adaptive burst straight-through.
  const PacerConfig alr_healthy = cc.GetPacingRates(Timestamp::Millis(now_ms));
  ok &= Expect(alr_healthy.adaptive_burst_enabled.has_value() &&
                   *alr_healthy.adaptive_burst_enabled,
               "healthy lossless LAN in ALR must keep adaptive_burst_enabled=true");
  ok &= Expect(alr_healthy.max_hold_back_window.has_value() &&
                   *alr_healthy.max_hold_back_window == TimeDelta::Zero(),
               "healthy lossless 5ms LAN in ALR must keep 0ms hold-back window");
  ok &= Expect(alr_healthy.max_burst_size.has_value() &&
                   *alr_healthy.max_burst_size == kAimdBurstCeiling,
               "healthy lossless LAN in ALR must retain 128 KB burst ceiling");

  // Mild lossless Wi-Fi contention jitter (5 ms -> 15 ms, queue_delay = 10 ms)
  // must NOT trigger the 2.5 Mbps untested cliff or disable adaptive burst.
  const DataRate before_jitter = alr_healthy.data_rate();
  for (int i = 0; i < 3; ++i) {
    now_ms += 40;
    cc.OnSentPacket(1200, Timestamp::Millis(now_ms - 18),
                    PacedPacketInfo::kNotAProbe, /*is_video=*/true,
                    DataSize::Bytes(2400));
    auto fb = MakeFeedback(now_ms, /*wire_rtt_ms=*/15, 4, 1200, 1, &seq);
    cc.OnTransportPacketsFeedback(std::move(fb));
  }
  const PacerConfig during_wifi_jitter =
      cc.GetPacingRates(Timestamp::Millis(now_ms));
  ok &= Expect(during_wifi_jitter.adaptive_burst_enabled.has_value() &&
                   *during_wifi_jitter.adaptive_burst_enabled,
               "mild 10ms lossless Wi-Fi jitter must not disable adaptive burst");
  ok &= Expect(during_wifi_jitter.data_rate() >= before_jitter * 0.85,
               "mild 10ms lossless Wi-Fi jitter must not collapse pacing rate");
  ok &= Expect(!cc.VideoPacingLimit(Timestamp::Millis(now_ms)).has_value(),
               "mild lossless Wi-Fi jitter must not impose an ALR encoder cap");

  // Sustained queue growth (> 35 ms beyond min RTT, past the 150 ms transient
  // Wi-Fi spike window) MUST engage ALR pacing limit AND synchronize encoder
  // pushback via VideoPacingLimit / cwnd_reduce_ratio.
  const int64_t congest_t0 = now_ms + 200;
  now_ms = congest_t0;
  cc.OnSentPacket(1200, Timestamp::Millis(now_ms - 45),
                  PacedPacketInfo::kNotAProbe, /*is_video=*/true,
                  DataSize::Bytes(4800));
  auto congest_update = cc.OnTransportPacketsFeedback(
      MakeFeedback(now_ms, /*wire_rtt_ms=*/45, 4, 1200, 1, &seq));
  const PacerConfig during_congest =
      cc.GetPacingRates(Timestamp::Millis(now_ms));
  ok &= Expect(during_congest.adaptive_burst_enabled.has_value() &&
                   !*during_congest.adaptive_burst_enabled,
               "sustained ALR queue growth must disable adaptive burst");
  ok &= Expect(during_congest.max_hold_back_window.has_value() &&
                   *during_congest.max_hold_back_window == TimeDelta::Millis(5),
               "sustained ALR queue growth must revert hold-back to 5ms");
  ok &= Expect(cc.VideoPacingLimit(Timestamp::Millis(now_ms)).has_value() ||
                   (congest_update.target_rate.has_value() &&
                    congest_update.target_rate->cwnd_reduce_ratio > 0.0),
               "sustained ALR throttling must synchronize encoder pushback");

  // Recover back to clean 5 ms LAN, then inject a single packet loss:
  // must immediately step off 0ms hold-back without waiting 1s for RTCP loss.
  for (int i = 0; i < 12; ++i) {
    now_ms += 40;
    cc.OnSentPacket(1200, Timestamp::Millis(now_ms - 8),
                    PacedPacketInfo::kNotAProbe, /*is_video=*/true,
                    DataSize::Bytes(2400));
    cc.OnTransportPacketsFeedback(
        MakeFeedback(now_ms, /*wire_rtt_ms=*/5, 4, 1200, 1, &seq));
    tick.at_time = Timestamp::Millis(now_ms);
    cc.OnProcessInterval(tick);
  }
  const PacerConfig recovered = cc.GetPacingRates(Timestamp::Millis(now_ms));
  ok &= Expect(recovered.max_hold_back_window.has_value() &&
                   *recovered.max_hold_back_window == TimeDelta::Zero(),
               "clean 5ms LAN after recovery should resume 0ms hold-back");

  now_ms += 40;
  auto loss_fb = MakeFeedback(now_ms, /*wire_rtt_ms=*/6, 4, 1200, 1, &seq);
  loss_fb.packet_feedbacks[1].receive_time = Timestamp::PlusInfinity();
  cc.OnTransportPacketsFeedback(std::move(loss_fb));
  const PacerConfig after_loss = cc.GetPacingRates(Timestamp::Millis(now_ms));
  ok &= Expect(after_loss.max_hold_back_window.has_value() &&
                   *after_loss.max_hold_back_window > TimeDelta::Zero(),
               "packet loss on low-RTT direct path must immediately step off 0ms hold-back");

  return ok;
}

bool TestCudaColorMetadataContract() {
  bool ok = true;
  int dummy_owner = 0;
  int dummy_ctx = 0;

  MiniRtcNativeVideoFrame frame{};
  frame.struct_size = sizeof(frame);
  frame.type = MiniRtcNativeVideoFrameCudaNv12;
  frame.width = 1920;
  frame.height = 1080;
  frame.payload.cuda_nv12.y_device_pointer = 0x1000;
  frame.payload.cuda_nv12.uv_device_pointer = 0x200000;
  frame.payload.cuda_nv12.y_stride = 1920;
  frame.payload.cuda_nv12.uv_stride = 1920;
  frame.payload.cuda_nv12.context = &dummy_ctx;
  frame.payload.cuda_nv12.full_range = 1;
  frame.payload.cuda_nv12.bt709 = 1;
  frame.owner = &dummy_owner;
  frame.retain = [](void*) {};
  frame.release = [](void*) {};
  frame.copy_to_nv12 = [](void*, uint8_t*, size_t) { return 0; };

  const MiniRtcNativeVideoFrame* validated = minirtc::GetNativeVideoFrame(&frame);
  ok &= Expect(validated != nullptr,
               "CUDA NV12 native frame with BT.709/FullRange must validate");
  ok &= Expect(validated && validated->payload.cuda_nv12.full_range == 1 &&
                   validated->payload.cuda_nv12.bt709 == 1,
               "CUDA NV12 color metadata must round-trip intact");
  return ok;
}

}  // namespace

int main() {
  bool ok = true;
  ok &= TestCongestionControlLowRttP2p();
  ok &= TestCongestionControlHealthyAlrAndWifiJitter();
  ok &= TestNackRequesterLowRtt();
  ok &= TestPacingControllerAimdState();
  ok &= TestCudaColorMetadataContract();
  if (ok) {
    std::cout << "ALL qos_low_latency_test checks passed.\n";
  }
  return ok ? 0 : 1;
}
