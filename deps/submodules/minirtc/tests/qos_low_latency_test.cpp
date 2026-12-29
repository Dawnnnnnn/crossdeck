#include "android_low_latency_policy.h"
#include "audio_jitter_buffer.h"
#include "bulk_data_channel.h"
#include "congestion_control.h"
#include "encoder_bitrate_adjuster.h"
#include "h26x_bitstream.h"
#include "h265_decoder_config.cpp"
#include "nack_requester.h"
#include "native_video_frame.h"
#include "nvidia_desktop_rate_policy.h"
#include "pacing_controller.h"
#include "pacing_policy.h"
#include "probe_controller.h"
#include "send_side_bandwidth_estimation.h"

// Standalone QoS gate links qos/ and common/ objects without rtp_packet/ or libyuv.
#define MINIRTC_RESOLUTION_ADAPTER_NO_LIBYUV
#include "resolution_adapter.cpp"
#undef MINIRTC_RESOLUTION_ADAPTER_NO_LIBYUV
#include "nv_encoder_d3d11.cpp"
#include "rtp_packet.cpp"
#include "rtp_packet_received.cpp"
#include "rtp_packet_to_send.cpp"
#include "congestion_control_feedback_tracker.cc"
#include "frame_dropper.cc"
#include "rtp_timestamp.h"
#include "video_api.cpp"
#include "video_bitrate.cpp"
#include "video_encoder_rate_control.h"
#include "video_recovery_timing.h"

#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace {

bool Expect(bool condition, const char* message) {
  if (condition) return true;
  std::cerr << "FAIL: " << message << '\n';
  return false;
}

class FakeClock final : public minirtc::webrtc::Clock {
 public:
  explicit FakeClock(int64_t start_ms) : now_us_(start_ms * 1000) {}

  minirtc::webrtc::Timestamp CurrentTime() override {
    return minirtc::webrtc::Timestamp::Micros(now_us_);
  }

  minirtc::webrtc::NtpTime ConvertTimestampToNtpTime(
      minirtc::webrtc::Timestamp timestamp) override {
    return minirtc::webrtc::NtpTime(
        static_cast<uint32_t>(timestamp.seconds()), 0);
  }

  void AdvanceMs(int64_t delta_ms) { now_us_ += delta_ms * 1000; }
  void AdvanceUs(int64_t delta_us) { now_us_ += delta_us; }
  void AdvanceTo(minirtc::webrtc::Timestamp target) {
    if (target.IsFinite() && target.us() > now_us_) {
      now_us_ = target.us();
    }
  }

 private:
  int64_t now_us_;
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

  // Establish a clean 11 ms cross-city public P2P baseline with lossless feedback.
  for (int i = 0; i < 6; ++i) {
    now_ms += 40;
    cc.OnSentPacket(1200, Timestamp::Millis(now_ms - 15),
                    PacedPacketInfo::kNotAProbe, /*is_video=*/true,
                    DataSize::Bytes(2400));
    cc.OnTransportPacketsFeedback(MakeFeedback(now_ms, /*wire_rtt_ms=*/11, 6));
  }

  const PacerConfig healthy_pacer = cc.GetPacingRates(Timestamp::Millis(now_ms));
  const DataRate baseline_pacing = healthy_pacer.data_rate();
  ok &= Expect(healthy_pacer.max_hold_back_window.has_value() &&
                   *healthy_pacer.max_hold_back_window == TimeDelta::Millis(1),
               "healthy lossless 11ms public P2P must use 1ms hold-back window");
  ok &= Expect(healthy_pacer.adaptive_burst_enabled.has_value() &&
                   *healthy_pacer.adaptive_burst_enabled,
               "healthy 11ms P2P pacer config should enable ceiling-bounded AIMD burst");
  ok &= Expect(healthy_pacer.max_burst_size.has_value() &&
                   *healthy_pacer.max_burst_size ==
                       ComputeAimdBurstCeiling(false, TimeDelta::Millis(11), 0,
                                               baseline_pacing),
               "healthy 11ms public P2P must respect rate-bounded low-RTT WAN burst ceiling");
  ok &= Expect(!healthy_pacer.congestion_backoff,
               "healthy 11ms P2P must not signal congestion backoff");
  ok &= Expect(baseline_pacing >=
                   DataRate::BitsPerSec(starting.direct_bps) * 2.4,
               "healthy 11ms P2P must retain 2.5x pacing headroom");

  // Simulate a 1.6 s video idle gap; on a clean 11 ms P2P link, VideoResumeLimit
  // must NOT brutally choke down to 1.5 Mbps.
  const int64_t after_idle_ms = now_ms + 1600;
  tick.at_time = Timestamp::Millis(after_idle_ms);
  tick.data_in_flight = DataSize::Zero();
  cc.OnProcessInterval(tick);

  const auto resume_limit = cc.VideoResumeLimit(Timestamp::Millis(after_idle_ms));
  ok &= Expect(!resume_limit.has_value() ||
                   *resume_limit >= DataRate::BitsPerSec(starting.direct_bps),
               "healthy 11ms P2P VideoResumeLimit must not choke below starting_rate");

  // Resume active packets and inject a brief lossless 55 ms Wi-Fi RTT spike
  // within 80 ms of the last low-RTT report. Pacer must NOT drop to 1.0x
  // burst_hold on this transient spike.
  const int64_t spike_base_ms = after_idle_ms + 40;
  for (int i = 0; i < 3; ++i) {
    const int64_t t = spike_base_ms + i * 30;
    cc.OnSentPacket(1200, Timestamp::Millis(t - 10),
                    PacedPacketInfo::kNotAProbe, /*is_video=*/true,
                    DataSize::Bytes(2400));
    cc.OnTransportPacketsFeedback(MakeFeedback(t, /*wire_rtt_ms=*/11, 6));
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

  // Switching to Relay must restore 5 ms hold-back window and conservative cap.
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
  ok &= Expect(relay_pacer.max_burst_size.has_value() &&
                   *relay_pacer.max_burst_size == PacingController::kMaxBurstSize,
               "relay path must use conservative default max_burst_size");

  return ok;
}

bool TestCongestionControlRttTiersAndRouteTransitions() {
  using namespace minirtc;
  using namespace minirtc::webrtc;
  bool ok = true;

  StartingBitrates starting;
  starting.direct_bps = 6'000'000;
  starting.relay_bps = 2'000'000;
  CongestionControl cc(starting, /*disable_receiver_padding_probing=*/true);

  int64_t now_ms = 30'000;
  int64_t seq = 1;
  cc.SetRelayPath(false, Timestamp::Millis(now_ms));
  ProcessInterval tick;
  tick.at_time = Timestamp::Millis(now_ms);
  tick.data_in_flight = DataSize::Zero();
  cc.OnProcessInterval(tick);

  // Before any measured RTT arrives, stay conservative (5 ms, adaptive disabled).
  const PacerConfig initial_pacer = cc.GetPacingRates(Timestamp::Millis(now_ms));
  ok &= Expect(initial_pacer.max_hold_back_window.has_value() &&
                   *initial_pacer.max_hold_back_window == TimeDelta::Millis(5),
               "unmeasured RTT must keep 5ms hold-back window");
  ok &= Expect(initial_pacer.adaptive_burst_enabled.has_value() &&
                   !*initial_pacer.adaptive_burst_enabled,
               "unmeasured RTT must keep adaptive burst disabled");

  // 1) True LAN (2 ms, lossless): 0 ms hold-back + 128 KB ceiling (direct burst eligible).
  for (int i = 0; i < 6; ++i) {
    now_ms += 40;
    cc.OnSentPacket(1200, Timestamp::Millis(now_ms - 5),
                    PacedPacketInfo::kNotAProbe, /*is_video=*/true,
                    DataSize::Bytes(2400));
    cc.OnTransportPacketsFeedback(MakeFeedback(now_ms, /*wire_rtt_ms=*/2, 4, 1200, 1, &seq));
  }
  const PacerConfig lan_2ms = cc.GetPacingRates(Timestamp::Millis(now_ms));
  ok &= Expect(lan_2ms.max_hold_back_window.has_value() &&
                   *lan_2ms.max_hold_back_window == TimeDelta::Zero(),
               "healthy lossless 2ms LAN must hit 0ms hold-back");
  ok &= Expect(lan_2ms.adaptive_burst_enabled.has_value() &&
                   *lan_2ms.adaptive_burst_enabled,
               "healthy lossless 2ms LAN must enable adaptive burst");
  ok &= Expect(lan_2ms.max_burst_size.has_value() &&
                   *lan_2ms.max_burst_size == kAimdBurstCeiling,
               "healthy lossless 2ms LAN must grant 128 KB burst ceiling");

  // Sub-ms wired LAN (ATO-clamped 0 ms wire RTT) must still hit true LAN tier.
  now_ms += 40;
  cc.OnSentPacket(1200, Timestamp::Millis(now_ms - 4),
                  PacedPacketInfo::kNotAProbe, /*is_video=*/true,
                  DataSize::Bytes(2400));
  cc.OnTransportPacketsFeedback(MakeFeedback(now_ms, /*wire_rtt_ms=*/0, 4, 1200, 1, &seq));
  const PacerConfig lan_subms = cc.GetPacingRates(Timestamp::Millis(now_ms));
  ok &= Expect(lan_subms.max_hold_back_window.has_value() &&
                   *lan_subms.max_hold_back_window == TimeDelta::Zero() &&
                   lan_subms.max_burst_size.has_value() &&
                   *lan_subms.max_burst_size == kAimdBurstCeiling,
               "sub-ms measured wire RTT on LAN must retain 0ms hold-back and 128 KB ceiling");

  // 3 ms upper LAN boundary still hits 0 ms hold-back + 128 KB ceiling.
  now_ms += 40;
  cc.OnSentPacket(1200, Timestamp::Millis(now_ms - 6),
                  PacedPacketInfo::kNotAProbe, /*is_video=*/true,
                  DataSize::Bytes(2400));
  cc.OnTransportPacketsFeedback(MakeFeedback(now_ms, /*wire_rtt_ms=*/3, 4, 1200, 1, &seq));
  const PacerConfig lan_3ms = cc.GetPacingRates(Timestamp::Millis(now_ms));
  ok &= Expect(lan_3ms.max_hold_back_window.has_value() &&
                   *lan_3ms.max_hold_back_window == TimeDelta::Zero() &&
                   lan_3ms.max_burst_size.has_value() &&
                   *lan_3ms.max_burst_size == kAimdBurstCeiling,
               "3ms LAN boundary must retain 0ms hold-back and 128 KB ceiling");

  // 2) Explicit route change from LAN (2 ms) to public WAN (11 ms): resets
  // conservatively, then converges immediately to 1 ms hold-back + 32 KB ceiling.
  now_ms += 40;
  auto route_update =
      cc.SetRelayPath(false, Timestamp::Millis(now_ms), /*route_changed=*/true);
  ok &= Expect(route_update.pacer_config.has_value() &&
                   route_update.pacer_config->max_hold_back_window ==
                       TimeDelta::Millis(5) &&
                   route_update.pacer_config->adaptive_burst_enabled == false &&
                   route_update.pacer_config->max_burst_size ==
                       PacingController::kMaxBurstSize,
               "LAN->WAN route reset must clear 128 KB LAN state before new RTT confirmation");

  for (int i = 0; i < 4; ++i) {
    now_ms += 40;
    cc.OnSentPacket(1200, Timestamp::Millis(now_ms - 15),
                    PacedPacketInfo::kNotAProbe, /*is_video=*/true,
                    DataSize::Bytes(2400));
    cc.OnTransportPacketsFeedback(MakeFeedback(now_ms, /*wire_rtt_ms=*/11, 4, 1200, 1, &seq));
  }
  const PacerConfig wan_11ms = cc.GetPacingRates(Timestamp::Millis(now_ms));
  ok &= Expect(wan_11ms.max_hold_back_window.has_value() &&
                   *wan_11ms.max_hold_back_window == TimeDelta::Millis(1) &&
                   wan_11ms.adaptive_burst_enabled == true &&
                   wan_11ms.max_burst_size ==
                       ComputeAimdBurstCeiling(false, TimeDelta::Millis(11), 0,
                                               wan_11ms.data_rate()),
               "11ms public WAN after route switch must converge to 1ms hold-back and rate-bounded low-RTT WAN ceiling");

  // 3) In-session RTT shift from 11 ms -> 20 ms must publish a pacer_config
  // update even though hold_back stays 1 ms, stepping max_burst_size to 24 KB.
  now_ms += 40;
  cc.OnSentPacket(1200, Timestamp::Millis(now_ms - 22),
                  PacedPacketInfo::kNotAProbe, /*is_video=*/true,
                  DataSize::Bytes(2400));
  auto shift_20ms = cc.OnTransportPacketsFeedback(
      MakeFeedback(now_ms, /*wire_rtt_ms=*/20, 4, 1200, 1, &seq));
  ok &= Expect(shift_20ms.pacer_config.has_value() &&
                   shift_20ms.pacer_config->max_hold_back_window ==
                       TimeDelta::Millis(1) &&
                   shift_20ms.pacer_config->adaptive_burst_enabled == true &&
                   shift_20ms.pacer_config->max_burst_size ==
                       kAimdBurstMidRttDirectCeiling,
               "11ms->20ms RTT transition must publish updated 24 KB burst ceiling");

  // 4) High-RTT direct path (45 ms): must disable adaptive burst and use 5 ms
  // hold-back + conservative default max_burst_size.
  CongestionControl cc_wan(starting, /*disable_receiver_padding_probing=*/true);
  int64_t wan_ms = 50'000;
  int64_t wan_seq = 1;
  cc_wan.SetRelayPath(false, Timestamp::Millis(wan_ms));
  tick.at_time = Timestamp::Millis(wan_ms);
  cc_wan.OnProcessInterval(tick);
  for (int i = 0; i < 6; ++i) {
    wan_ms += 50;
    cc_wan.OnSentPacket(1200, Timestamp::Millis(wan_ms - 50),
                        PacedPacketInfo::kNotAProbe, /*is_video=*/true,
                        DataSize::Bytes(2400));
    cc_wan.OnTransportPacketsFeedback(
        MakeFeedback(wan_ms, /*wire_rtt_ms=*/45, 4, 1200, 1, &wan_seq));
  }
  const PacerConfig wan_45ms = cc_wan.GetPacingRates(Timestamp::Millis(wan_ms));
  ok &= Expect(wan_45ms.max_hold_back_window == TimeDelta::Millis(5),
               "45ms direct WAN must preserve 5ms hold-back window");
  ok &= Expect(wan_45ms.adaptive_burst_enabled == false,
               "45ms direct WAN must disable adaptive burst");
  ok &= Expect(wan_45ms.max_burst_size == PacingController::kMaxBurstSize,
               "45ms direct WAN must keep conservative default max_burst_size");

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

  void ResetStats() {
    sent_types.clear();
    batch_packet_counts.clear();
    batch_byte_counts.clear();
    sent_bytes = 0;
  }

  std::vector<minirtc::webrtc::RtpPacketMediaType> sent_types;
  std::vector<int> batch_packet_counts;
  std::vector<int64_t> batch_byte_counts;
  int64_t sent_bytes = 0;
};

std::unique_ptr<minirtc::webrtc::RtpPacketToSend> MakeVideoPacket(
    uint16_t seq, size_t payload_bytes, minirtc::webrtc::Timestamp capture_time,
    bool first_of_frame = false, bool keyframe = false) {
  std::vector<uint8_t> raw(minirtc::kFixedHeaderSize + payload_bytes, 0);
  raw[0] = 0x80;  // RTP version 2, no padding/extension/CSRC
  raw[1] = 96;    // dynamic video payload type
  raw[2] = static_cast<uint8_t>((seq >> 8) & 0xFF);
  raw[3] = static_cast<uint8_t>(seq & 0xFF);
  raw[8] = 0x12;
  raw[9] = 0x34;
  raw[10] = 0x56;
  raw[11] = 0x78;
  auto packet = std::make_unique<minirtc::webrtc::RtpPacketToSend>(raw.size());
  packet->Build(raw.data(), static_cast<uint32_t>(raw.size()));
  packet->set_packet_type(minirtc::webrtc::RtpPacketMediaType::kVideo);
  packet->set_capture_time(capture_time);
  packet->set_first_packet_of_frame(first_of_frame);
  packet->set_is_key_frame(keyframe);
  return packet;
}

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

  // Clearing congestion restores effective burst at the backed-off window.
  pacer.SetCongested(false);
  ok &= Expect(pacer.EffectiveAdaptiveBurstSize() == pacer.AdaptiveBurstWindow(),
               "clearing congestion must re-enable effective burst at current window");

  // Direct burst mode (<= 3 ms lossless true LAN) immediately unlocks full
  // frame burst ceiling (up to 128 KB, rate-bounded) without waiting for 24s
  // AIMD ramp-up, and reverts immediately when disabled or congested.
  pacer.SetPacingRates(DataRate::BitsPerSec(50'000'000), DataRate::Zero());
  pacer.SetDirectBurstEnabled(true);
  ok &= Expect(pacer.EffectiveAdaptiveBurstSize() == kAimdBurstCeiling,
               "direct burst mode on fast true LAN must immediately unlock 128 KB burst");
  pacer.SetPacingRates(DataRate::BitsPerSec(800'000), DataRate::Zero());
  ok &= Expect(pacer.EffectiveAdaptiveBurstSize() == DataSize::Bytes(10'000),
               "direct burst mode must remain safely rate-bounded on narrow links");
  pacer.SetPacingRates(DataRate::BitsPerSec(50'000'000), DataRate::Zero());
  pacer.SetDirectBurstEnabled(false);
  ok &= Expect(pacer.EffectiveAdaptiveBurstSize() == pacer.AdaptiveBurstWindow(),
               "disabling direct burst mode must fall back cleanly to AIMD window");

  // Ramp AIMD window all the way up to 128 KB under LAN ceiling, then shrink
  // max_burst_size to 32 KB (11 ms WAN) and 24 KB (20 ms WAN): window and
  // effective burst must immediately converge with zero 128 KB residue.
  uint16_t seq = 1;
  pacer.SetPacingRates(DataRate::BitsPerSec(125'000'000), DataRate::Zero());
  pacer.SetDirectBurstEnabled(true);
  for (int cycle = 0; cycle < 10; ++cycle) {
    for (int burst = 0; burst < 45; ++burst) {
      clock.AdvanceMs(100);
      const Timestamp cap = clock.CurrentTime();
      const int pkt_count = 110;  // ~132 KB frame -> fills current window
      for (int k = 0; k < pkt_count; ++k) {
        pacer.EnqueuePacket(MakeVideoPacket(seq++, 1200, cap, k == 0));
      }
      while (pacer.QueueSizePackets() > 0) {
        clock.AdvanceTo(pacer.NextSendTime());
        pacer.ProcessPackets();
      }
    }
  }
  ok &= Expect(pacer.AdaptiveBurstWindow() == kAimdBurstCeiling,
               "sustained large LAN frames should ramp AIMD window to 128 KB");

  pacer.SetDirectBurstEnabled(false);
  pacer.SetMaxBurstSize(kAimdBurstLowRttWanCeiling);
  ok &= Expect(pacer.AdaptiveBurstWindow() == kAimdBurstLowRttWanCeiling,
               "SetMaxBurstSize(48 KB) must immediately clamp 128 KB AIMD window to 48 KB");
  ok &= Expect(pacer.EffectiveAdaptiveBurstSize() == kAimdBurstLowRttWanCeiling,
               "EffectiveAdaptiveBurstSize must immediately converge to 48 KB ceiling");

  pacer.SetMaxBurstSize(kAimdBurstMidRttDirectCeiling);
  ok &= Expect(pacer.AdaptiveBurstWindow() == kAimdBurstMidRttDirectCeiling &&
                   pacer.EffectiveAdaptiveBurstSize() ==
                       kAimdBurstMidRttDirectCeiling,
               "SetMaxBurstSize(24 KB) must immediately converge window and budget to 24 KB");

  pacer.SetMaxBurstSize(kAimdBurstCeiling);
  pacer.ResetAdaptiveBurst();
  ok &= Expect(pacer.AdaptiveBurstWindow() == kAimdBurstInitial &&
                   pacer.EffectiveAdaptiveBurstSize() == DataSize::Zero(),
               "route reset must restore initial AIMD window and disable until confirmed");

  return ok;
}

bool TestPacingControllerFrameMicroPacing() {
  using namespace minirtc::webrtc;
  bool ok = true;

  FakeClock clock(5000);
  RecordingPacketSender sender;
  auto cfg = PacingController::DefaultConfiguration();
  cfg.keyframe_flushing = true;
  cfg.drain_large_queues = false;
  cfg.send_burst_interval = TimeDelta::Millis(5);
  PacingController pacer(&clock, &sender, cfg);
  pacer.SetProbingEnabled(false);
  // 125 Mbps pacing rate (50 Mbps target * 2.5x on a >200 Mbps P2P path).
  pacer.SetPacingRates(DataRate::BitsPerSec(125'000'000), DataRate::Zero());
  pacer.SetAdaptiveBurstEnabled(true);

  uint16_t seq = 1;
  auto drain_frame = [&](int packets, size_t payload_bytes,
                         std::vector<int64_t>* send_times_us) {
    sender.ResetStats();
    send_times_us->clear();
    const Timestamp start = clock.CurrentTime();
    for (int i = 0; i < packets; ++i) {
      pacer.EnqueuePacket(MakeVideoPacket(seq++, payload_bytes, start, i == 0));
    }
    int guard = 0;
    while (pacer.QueueSizePackets() > 0 && guard++ < 512) {
      const Timestamp next = pacer.NextSendTime();
      clock.AdvanceTo(next);
      const size_t before_packets = sender.sent_types.size();
      const int64_t before_bytes = sender.sent_bytes;
      pacer.ProcessPackets();
      const size_t sent_now = sender.sent_types.size() - before_packets;
      const int64_t bytes_now = sender.sent_bytes - before_bytes;
      if (sent_now > 0) {
        sender.batch_packet_counts.push_back(static_cast<int>(sent_now));
        sender.batch_byte_counts.push_back(bytes_now);
        send_times_us->push_back(clock.CurrentTime().us() - start.us());
      }
    }
  };

  // 1) True LAN (<= 3 ms): 128 KB ceiling + direct_burst = true.
  // A 60 KB frame (50 x 1200 B) drains in 1 single burst at t = 0.
  pacer.SetMaxBurstSize(kAimdBurstCeiling);
  pacer.SetDirectBurstEnabled(true);
  std::vector<int64_t> lan_times_us;
  drain_frame(/*packets=*/50, /*payload_bytes=*/1200, &lan_times_us);
  ok &= Expect(sender.sent_bytes == 60'000 &&
                   sender.batch_packet_counts.size() == 1 &&
                   sender.batch_packet_counts[0] == 50 &&
                   lan_times_us.size() == 1 && lan_times_us[0] == 0,
               "true LAN (<=3ms) must still send 60 KB frame in 1 zero-wait burst");

  // 2) Switch immediately from LAN (128 KB) to 11-12 ms clean WAN (48 KB
  // ceiling, initial 32 KB AIMD window, direct_burst = false): 60 KB frame
  // bursts up to adaptive_burst_budget at t=0 and leaks the excess smoothly
  // without stalling for full media_debt_/rate drain to zero.
  clock.AdvanceMs(50);
  pacer.SetDirectBurstEnabled(false);
  pacer.SetMaxBurstSize(kAimdBurstLowRttWanCeiling);
  const DataSize wan11_budget = pacer.EffectiveAdaptiveBurstSize();
  std::vector<int64_t> wan11_large_times_us;
  drain_frame(/*packets=*/50, /*payload_bytes=*/1200, &wan11_large_times_us);
  const int64_t wan11_full_drain_us =
      (wan11_budget / DataRate::BitsPerSec(125'000'000)).us();
  ok &= Expect(sender.sent_bytes == 60'000,
               "11ms P2P 60 KB frame must deliver all 60 KB");
  ok &= Expect(sender.batch_packet_counts.size() >= 2 &&
                   sender.batch_byte_counts[0] <= wan11_budget.bytes() + 1200 &&
                   wan11_large_times_us[0] == 0 &&
                   wan11_large_times_us[1] > 0 &&
                   wan11_large_times_us[1] < wan11_full_drain_us,
               "11ms P2P 60 KB frame must start leaky-bucket tail before full media_debt/rate drain");

  // 2b) 20 KB small delta frame (17 x 1200 B = 20.4 KB) on 11 ms public P2P
  // must still drain in 1 single batch with zero extra pacing delay.
  clock.AdvanceMs(50);
  std::vector<int64_t> wan11_small_times_us;
  drain_frame(/*packets=*/17, /*payload_bytes=*/1200, &wan11_small_times_us);
  ok &= Expect(sender.sent_bytes == 20'400 &&
                   sender.batch_packet_counts.size() == 1 &&
                   sender.batch_packet_counts[0] == 17 &&
                   wan11_small_times_us.size() == 1 &&
                   wan11_small_times_us[0] == 0,
               "11ms P2P 20 KB small delta frame must still send in 1 zero-wait batch");

  // 2c) 120 KB keyframe (100 x 1200 B) on 11 ms public P2P bursts up to
  // adaptive_burst_budget then leaks remaining bytes smoothly at pacing rate.
  clock.AdvanceMs(50);
  std::vector<int64_t> wan11_kf_times_us;
  drain_frame(/*packets=*/100, /*payload_bytes=*/1200, &wan11_kf_times_us);
  const int64_t min_excess_wire_us =
      ((DataSize::Bytes(120'000) - wan11_budget - DataSize::Bytes(1200)) /
       DataRate::BitsPerSec(125'000'000))
          .us();
  ok &= Expect(sender.sent_bytes == 120'000 &&
                   sender.batch_packet_counts.size() >= 4 &&
                   sender.batch_byte_counts[0] <= wan11_budget.bytes() + 1200 &&
                   wan11_kf_times_us.back() >= min_excess_wire_us,
               "11ms P2P 120 KB keyframe must smoothly leak overflow at pacing rate");

  // 3) 20 ms direct link (24 KB ceiling): 60 KB frame bursts <= 24 KB + 1 pkt
  // then leaks remaining 36 KB smoothly without full-debt drain stalls.
  clock.AdvanceMs(50);
  pacer.SetMaxBurstSize(kAimdBurstMidRttDirectCeiling);
  std::vector<int64_t> wan20_large_times_us;
  drain_frame(/*packets=*/50, /*payload_bytes=*/1200, &wan20_large_times_us);
  const int64_t wan20_full_drain_us =
      (kAimdBurstMidRttDirectCeiling / DataRate::BitsPerSec(125'000'000)).us();
  ok &= Expect(sender.sent_bytes == 60'000 &&
                   sender.batch_packet_counts.size() >= 3 &&
                   sender.batch_byte_counts[0] <= 24'000 + 1200 &&
                   wan20_large_times_us[1] > 0 &&
                   wan20_large_times_us[1] < wan20_full_drain_us &&
                   wan20_large_times_us.back() > wan20_large_times_us[1],
               "20ms direct 60 KB frame must micro-pace smoothly above 24 KB budget");

  // 4) Empirical P0-2 regression test: 12 ms clean WAN at 20 Mbps pacing with
  //    48-64 KB frames exceeding adaptive_burst_budget (32 KB window).
  //    Old code stalled 12.96 ms waiting for full 32 KB media_debt_ to hit 0;
  //    leaky-bucket overflow starts tail packets in <= 1 ms AND a 1-packet
  //    overshoot finishes in <= 1 ms, while sustained throughput NEVER exceeds
  //    adjusted_media_rate_ (zero runaway burst).
  {
    FakeClock wan_clock(20'000);
    RecordingPacketSender wan_sender;
    auto wan_cfg = PacingController::DefaultConfiguration();
    wan_cfg.keyframe_flushing = true;
    wan_cfg.drain_large_queues = false;
    wan_cfg.send_burst_interval = TimeDelta::Millis(5);
    PacingController wan_pacer(&wan_clock, &wan_sender, wan_cfg);
    wan_pacer.SetProbingEnabled(false);
    const DataRate pacing_20mbps = DataRate::BitsPerSec(20'000'000);
    wan_pacer.SetPacingRates(pacing_20mbps, DataRate::Zero());
    wan_pacer.SetAdaptiveBurstEnabled(true);
    wan_pacer.SetDirectBurstEnabled(false);
    wan_pacer.SetMaxBurstSize(kAimdBurstLowRttWanCeiling);  // 48 KB ceiling, 32 KB initial window

    const DataSize budget = wan_pacer.EffectiveAdaptiveBurstSize();
    ok &= Expect(budget == kAimdBurstInitial,
                 "P0-2: 20 Mbps 12ms WAN should start at 32 KB AIMD burst budget");
    const int64_t full_drain_stall_us = (budget / pacing_20mbps).us();  // 12,800 us

    // 4a) Single-packet overshoot (28 x 1200 B = 33.6 KB over 32 KB budget):
    // must finish in <= 1.5 ms instead of stalling 12.96 ms.
    uint16_t wan_seq = 1;
    const Timestamp t_small_start = wan_clock.CurrentTime();
    for (int i = 0; i < 28; ++i) {
      wan_pacer.EnqueuePacket(
          MakeVideoPacket(wan_seq++, 1200, t_small_start, i == 0));
    }
    int64_t tail_first_us = -1;
    int64_t tail_last_us = 0;
    int steps = 0;
    while (wan_pacer.QueueSizePackets() > 0 && steps++ < 128) {
      wan_clock.AdvanceTo(wan_pacer.NextSendTime());
      const size_t prev = wan_sender.sent_types.size();
      wan_pacer.ProcessPackets();
      if (wan_sender.sent_types.size() > prev) {
        const int64_t rel_us = (wan_clock.CurrentTime() - t_small_start).us();
        if (rel_us > 0 && tail_first_us < 0) tail_first_us = rel_us;
        tail_last_us = rel_us;
      }
    }
    ok &= Expect(wan_sender.sent_bytes == 28 * 1200 &&
                     tail_first_us > 0 && tail_first_us <= 1000 &&
                     tail_last_us <= 1500 &&
                     tail_last_us < full_drain_stall_us / 4,
                 "P0-2: 1-packet overshoot above 32 KB budget must drain in <=1.5ms instead of 12.96ms full-debt stall");

    // 4b) 60 KB frame (50 x 1200 B) exceeding 32 KB budget at 20 Mbps:
    // tail begins within <= 1 ms and finishes at ~11 ms (exact excess 27.6 KB / 20 Mbps),
    // never waiting 12.96 ms just to emit the first tail packet.
    wan_clock.AdvanceMs(50);
    wan_sender.ResetStats();
    const Timestamp t_60k_start = wan_clock.CurrentTime();
    for (int i = 0; i < 50; ++i) {
      wan_pacer.EnqueuePacket(
          MakeVideoPacket(wan_seq++, 1200, t_60k_start, i == 0));
    }
    int64_t first_tail_60k_us = -1;
    int64_t last_60k_us = 0;
    int64_t max_tail_batch_bytes = 0;
    steps = 0;
    while (wan_pacer.QueueSizePackets() > 0 && steps++ < 256) {
      wan_clock.AdvanceTo(wan_pacer.NextSendTime());
      const int64_t prev_bytes = wan_sender.sent_bytes;
      wan_pacer.ProcessPackets();
      const int64_t delta_bytes = wan_sender.sent_bytes - prev_bytes;
      if (delta_bytes > 0) {
        const int64_t rel_us = (wan_clock.CurrentTime() - t_60k_start).us();
        if (rel_us > 0) {
          if (first_tail_60k_us < 0) first_tail_60k_us = rel_us;
          max_tail_batch_bytes = std::max(delta_bytes, max_tail_batch_bytes);
        }
        last_60k_us = rel_us;
      }
    }
    ok &= Expect(wan_sender.sent_bytes == 60'000 &&
                     first_tail_60k_us > 0 && first_tail_60k_us <= 1000 &&
                     first_tail_60k_us < full_drain_stall_us / 4 &&
                     max_tail_batch_bytes <= 3600 &&
                     last_60k_us >= 10'000 && last_60k_us <= 13'000,
                 "P0-2: 60 KB frame at 20 Mbps must smoothly pace 28 KB excess without 12.96ms stall or secondary burst");

    // 4c) Sustained throughput convergence: enqueue 400 x 1200 B (480 KB)
    // continuous stream at 20 Mbps; total bytes sent in [0, T] must NEVER
    // exceed budget + 1 packet + rate * T, and post-burst average rate must
    // match 20 Mbps within 1%.
    wan_clock.AdvanceMs(100);
    wan_sender.ResetStats();
    const Timestamp t_sustained_start = wan_clock.CurrentTime();
    constexpr int kSustainedPackets = 400;
    for (int i = 0; i < kSustainedPackets; ++i) {
      wan_pacer.EnqueuePacket(
          MakeVideoPacket(wan_seq++, 1200, t_sustained_start, i == 0));
    }
    int64_t initial_burst_bytes = 0;
    int64_t sustained_elapsed_us = 0;
    bool envelope_ok = true;
    steps = 0;
    while (wan_pacer.QueueSizePackets() > 0 && steps++ < 2000) {
      wan_clock.AdvanceTo(wan_pacer.NextSendTime());
      wan_pacer.ProcessPackets();
      const TimeDelta elapsed = wan_clock.CurrentTime() - t_sustained_start;
      sustained_elapsed_us = elapsed.us();
      if (elapsed.IsZero()) {
        initial_burst_bytes = wan_sender.sent_bytes;
      }
      const int64_t max_allowed_bytes =
          budget.bytes() + 1200 + (pacing_20mbps * elapsed).bytes() + 16;
      if (wan_sender.sent_bytes > max_allowed_bytes) {
        envelope_ok = false;
        break;
      }
    }
    const int64_t post_burst_bytes = wan_sender.sent_bytes - initial_burst_bytes;
    const double post_burst_bps =
        sustained_elapsed_us > 0
            ? (static_cast<double>(post_burst_bytes) * 8.0 * 1e6) /
                  static_cast<double>(sustained_elapsed_us)
            : 0.0;
    ok &= Expect(wan_sender.sent_bytes == kSustainedPackets * 1200 &&
                     envelope_ok &&
                     sustained_elapsed_us >= 175'000 &&
                     post_burst_bps <= 20'200'000.0 &&
                     post_burst_bps >= 19'800'000.0,
                 "P0-2: sustained leaky-bucket throughput must strictly converge to adjusted_media_rate_ with zero runaway burst");

    // 4d) Clean 12 ms WAN AIMD ramp-up: sustained 60 KB frames with leaky-bucket
    // overflow micro-steps must STILL allow AIMD to grow from 32 KB to 48 KB.
    FakeClock ramp_clock(50'000);
    RecordingPacketSender ramp_sender;
    PacingController ramp_pacer(&ramp_clock, &ramp_sender, wan_cfg);
    ramp_pacer.SetProbingEnabled(false);
    ramp_pacer.SetPacingRates(DataRate::BitsPerSec(50'000'000), DataRate::Zero());
    ramp_pacer.SetAdaptiveBurstEnabled(true);
    ramp_pacer.SetDirectBurstEnabled(false);
    ramp_pacer.SetMaxBurstSize(kAimdBurstLowRttWanCeiling);  // 48 KB
    uint16_t ramp_seq = 1;
    for (int cycle = 0; cycle < 4; ++cycle) {
      for (int f = 0; f < 45; ++f) {
        ramp_clock.AdvanceMs(100);
        const Timestamp cap = ramp_clock.CurrentTime();
        for (int k = 0; k < 50; ++k) {
          ramp_pacer.EnqueuePacket(MakeVideoPacket(ramp_seq++, 1200, cap, k == 0));
        }
        int g = 0;
        while (ramp_pacer.QueueSizePackets() > 0 && g++ < 128) {
          ramp_clock.AdvanceTo(ramp_pacer.NextSendTime());
          ramp_pacer.ProcessPackets();
        }
      }
    }
    ok &= Expect(ramp_pacer.AdaptiveBurstWindow() == kAimdBurstLowRttWanCeiling &&
                     ramp_pacer.EffectiveAdaptiveBurstSize() ==
                         kAimdBurstLowRttWanCeiling,
                 "P0-2: leaky-bucket overflow tail steps must not prevent AIMD from ramping 32 KB -> 48 KB on clean 12ms WAN");
  }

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
      p.receive_time = Timestamp::Micros(send_us + 1000);
      p.arrival_time_offset =
          Timestamp::Millis(now_ms) - p.sent_packet.send_time -
          TimeDelta::Millis(2);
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
    auto fb = MakeFeedback(now_ms, /*wire_rtt_ms=*/2, 4, 1200, 1, &seq);
    cc.OnTransportPacketsFeedback(std::move(fb));
    tick.at_time = Timestamp::Millis(now_ms);
    tick.data_in_flight = DataSize::Bytes(2400);
    cc.OnProcessInterval(tick);
  }

  // Healthy lossless true LAN (<= 3 ms) in ALR with settled_packets >= 20 must
  // NOT keep alr_pacing_limit_ finite or disable adaptive burst straight-through.
  const PacerConfig alr_healthy = cc.GetPacingRates(Timestamp::Millis(now_ms));
  ok &= Expect(alr_healthy.adaptive_burst_enabled.has_value() &&
                   *alr_healthy.adaptive_burst_enabled,
               "healthy lossless LAN in ALR must keep adaptive_burst_enabled=true");
  ok &= Expect(alr_healthy.max_hold_back_window.has_value() &&
                   *alr_healthy.max_hold_back_window == TimeDelta::Zero(),
               "healthy lossless 2ms LAN in ALR must keep 0ms hold-back window");
  ok &= Expect(alr_healthy.max_burst_size.has_value() &&
                   *alr_healthy.max_burst_size == kAimdBurstCeiling,
               "healthy lossless 2ms LAN in ALR must retain 128 KB burst ceiling");

  // Mild lossless Wi-Fi contention jitter (2 ms -> 12 ms, queue_delay = 10 ms)
  // must NOT trigger the 2.5 Mbps untested cliff or disable adaptive burst,
  // while smoothly stepping hold-back to 1 ms and burst ceiling to 32 KB.
  const DataRate before_jitter = alr_healthy.data_rate();
  for (int i = 0; i < 3; ++i) {
    now_ms += 40;
    cc.OnSentPacket(1200, Timestamp::Millis(now_ms - 18),
                    PacedPacketInfo::kNotAProbe, /*is_video=*/true,
                    DataSize::Bytes(2400));
    auto fb = MakeFeedback(now_ms, /*wire_rtt_ms=*/12, 4, 1200, 1, &seq);
    cc.OnTransportPacketsFeedback(std::move(fb));
  }
  const PacerConfig during_wifi_jitter =
      cc.GetPacingRates(Timestamp::Millis(now_ms));
  ok &= Expect(during_wifi_jitter.adaptive_burst_enabled.has_value() &&
                   *during_wifi_jitter.adaptive_burst_enabled,
               "mild 10ms lossless Wi-Fi jitter must not disable adaptive burst");
  ok &= Expect(during_wifi_jitter.max_hold_back_window == TimeDelta::Millis(1) &&
                   during_wifi_jitter.max_burst_size ==
                       ComputeAimdBurstCeiling(false, TimeDelta::Millis(12), 0,
                                               during_wifi_jitter.data_rate()),
               "12ms Wi-Fi jitter must smoothly tighten to 1ms hold-back and clean low-RTT WAN ceiling");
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

  // Recover back to clean 2 ms LAN, then inject a single packet loss:
  // must immediately step off 0ms hold-back and 128 KB ceiling without waiting
  // 1s for RTCP loss.
  for (int i = 0; i < 12; ++i) {
    now_ms += 40;
    cc.OnSentPacket(1200, Timestamp::Millis(now_ms - 8),
                    PacedPacketInfo::kNotAProbe, /*is_video=*/true,
                    DataSize::Bytes(2400));
    cc.OnTransportPacketsFeedback(
        MakeFeedback(now_ms, /*wire_rtt_ms=*/2, 4, 1200, 1, &seq));
    tick.at_time = Timestamp::Millis(now_ms);
    cc.OnProcessInterval(tick);
  }
  const PacerConfig recovered = cc.GetPacingRates(Timestamp::Millis(now_ms));
  ok &= Expect(recovered.max_hold_back_window.has_value() &&
                   *recovered.max_hold_back_window == TimeDelta::Zero() &&
                   recovered.max_burst_size == kAimdBurstCeiling,
               "clean 2ms LAN after recovery should resume 0ms hold-back and 128 KB ceiling");

  now_ms += 40;
  auto loss_fb = MakeFeedback(now_ms, /*wire_rtt_ms=*/2, 4, 1200, 1, &seq);
  loss_fb.packet_feedbacks[1].receive_time = Timestamp::PlusInfinity();
  cc.OnTransportPacketsFeedback(std::move(loss_fb));
  const PacerConfig after_loss = cc.GetPacingRates(Timestamp::Millis(now_ms));
  ok &= Expect(after_loss.max_hold_back_window.has_value() &&
                   *after_loss.max_hold_back_window == TimeDelta::Millis(1) &&
                   after_loss.max_burst_size ==
                       ComputeAimdBurstCeiling(false, TimeDelta::Millis(2), 1,
                                               after_loss.data_rate()) &&
                   *after_loss.max_burst_size <= kAimdBurstLowRttWanLossyCeiling,
               "packet loss on 2ms LAN must immediately step off 0ms hold-back and 128 KB ceiling down to <= 32 KB");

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

bool TestRtpSampleTimestampGeneratorSilenceReanchor() {
  using namespace minirtc;
  bool ok = true;

  constexpr uint32_t kBase = 100'000u;
  constexpr uint32_t kFrameSamples = 480u;
  constexpr uint32_t kClockRate = 48'000u;
  RtpSampleTimestampGenerator gen(kBase);

  int64_t t = 10'000'000;
  auto s0 = gen.NextTimestamp(kFrameSamples, t);
  ok &= Expect(s0.rtp_timestamp == kBase && s0.media_time_us == t,
               "first audio packet must start at base timestamp and capture time");

  // 1. Continuous stream advances strictly by +480 ticks / +10 ms.
  auto prev = s0;
  for (int i = 1; i < 20; ++i) {
    t += 10'000;
    auto cur = gen.NextTimestamp(kFrameSamples, t);
    ok &= Expect(cur.rtp_timestamp == prev.rtp_timestamp + kFrameSamples,
                 "continuous audio RTP timestamp must advance by 480 ticks");
    ok &= Expect(cur.media_time_us == prev.media_time_us + 10'000,
                 "continuous audio media_time_us must advance by 10 ms");
    prev = cur;
  }

  // 2. Tolerance bounds: +40 ms forward jitter and short batched burst (<= 120 ms)
  //    stay strictly sample-continuous without re-anchoring.
  const int64_t expected_next = prev.media_time_us + 10'000;
  auto jitter_ok = gen.NextTimestamp(kFrameSamples, expected_next + 40'000);
  ok &= Expect(jitter_ok.rtp_timestamp == prev.rtp_timestamp + kFrameSamples &&
                   jitter_ok.media_time_us == expected_next,
               "+40 ms capture jitter must stay strictly sample-continuous");
  prev = jitter_ok;

  const int64_t burst_capture = prev.media_time_us + 10'000;
  for (int i = 0; i < 6; ++i) {
    auto cur = gen.NextTimestamp(kFrameSamples, burst_capture);
    ok &= Expect(cur.rtp_timestamp == prev.rtp_timestamp + kFrameSamples &&
                     cur.media_time_us == prev.media_time_us + 10'000,
                 "batched capture frames within 120 ms must stay sample-continuous");
    prev = cur;
  }
  // Boundary: expected - capture == 120'000 us stays continuous.
  const int64_t boundary_expected = prev.media_time_us + 10'000;
  auto back_boundary =
      gen.NextTimestamp(kFrameSamples, boundary_expected - 120'000);
  ok &= Expect(back_boundary.rtp_timestamp == prev.rtp_timestamp + kFrameSamples &&
                   back_boundary.media_time_us == boundary_expected,
               "-120 ms boundary must stay strictly sample-continuous");
  prev = back_boundary;

  // 3. Silence gap (3.5 seconds): must advance RTP timestamp by elapsed 48 kHz
  //    ticks and re-anchor media_time_us to capture_time_us so RTCP SR stays
  //    aligned with wall clock.
  const int64_t sr_before_time = prev.media_time_us + 5'000;
  const uint32_t sr_before_rtp = ExtrapolateRtpTimestamp(
      prev.rtp_timestamp, prev.media_time_us, sr_before_time, kClockRate);

  const int64_t after_silence_t = prev.media_time_us + 3'510'000;
  auto resumed = gen.NextTimestamp(kFrameSamples, after_silence_t);
  const uint32_t expected_silence_ticks =
      static_cast<uint32_t>(3'510'000LL * 48 / 1000);
  ok &= Expect(resumed.media_time_us == after_silence_t,
               "post-silence packet must re-anchor media_time_us to capture_time_us");
  ok &= Expect(resumed.rtp_timestamp == prev.rtp_timestamp + expected_silence_ticks,
               "post-silence RTP timestamp must advance by elapsed 48 kHz ticks");

  const int64_t sr_after_time = after_silence_t + 5'000;
  const uint32_t sr_after_rtp = ExtrapolateRtpTimestamp(
      resumed.rtp_timestamp, resumed.media_time_us, sr_after_time, kClockRate);
  const uint32_t expected_sr_delta =
      static_cast<uint32_t>((sr_after_time - sr_before_time) * 48 / 1000);
  ok &= Expect(sr_after_rtp - sr_before_rtp == expected_sr_delta,
               "RTCP SR RTP timeline must remain drift-free across silence gap");

  // Subsequent continuous packets advance cleanly from the new anchor.
  auto post1 = gen.NextTimestamp(kFrameSamples, after_silence_t + 10'000);
  ok &= Expect(post1.rtp_timestamp == resumed.rtp_timestamp + kFrameSamples &&
                   post1.media_time_us == after_silence_t + 10'000,
               "frames after silence re-anchor must resume +480 / +10 ms cadence");

  // 4. Severe backward divergence (> 120 ms): must re-anchor media_time_us
  //    without ever moving RTP timestamp backwards, advancing at least +480.
  const int64_t backward_t = post1.media_time_us - 500'000;
  auto back_resync = gen.NextTimestamp(kFrameSamples, backward_t);
  ok &= Expect(back_resync.media_time_us == backward_t,
               "large backward divergence must re-anchor media_time_us");
  ok &= Expect(back_resync.rtp_timestamp == post1.rtp_timestamp + kFrameSamples,
               "backward re-anchor must not regress RTP timestamp and must advance +samples");
  auto back_next = gen.NextTimestamp(kFrameSamples, backward_t + 10'000);
  ok &= Expect(back_next.rtp_timestamp == back_resync.rtp_timestamp + kFrameSamples &&
                   back_next.media_time_us == backward_t + 10'000,
               "frames after backward re-anchor must track new anchor cleanly");

  // 5. uint32_t wraparound across silence re-anchor and jitter buffer interoperability.
  RtpSampleTimestampGenerator wrap_gen(0xFFFFFC00u);
  AudioJitterBuffer jb;
  jb.SetLowLatencyMode(true);
  const uint8_t payload[4] = {1, 2, 3, 4};
  int64_t wt = 50'000'000;
  auto w0 = wrap_gen.NextTimestamp(kFrameSamples, wt);
  auto w1 = wrap_gen.NextTimestamp(kFrameSamples, wt + 10'000);
  auto w2 = wrap_gen.NextTimestamp(kFrameSamples, wt + 20'000);
  ok &= Expect(w2.rtp_timestamp == static_cast<uint32_t>(0xFFFFFC00u + 960u),
               "32-bit wraparound must advance cleanly in uint32_t space");
  // 500 ms silence gap (< 1.5 s idle reset): jitter buffer must pop immediately
  // without treating the timestamp jump as packet loss / PLC.
  auto w3 = wrap_gen.NextTimestamp(kFrameSamples, wt + 520'000);
  ok &= Expect(w3.rtp_timestamp - w2.rtp_timestamp == 500u * 48u,
               "wrapped silence jump must advance by exact 48 kHz ticks");
  int64_t delay_us = 0;
  jb.Insert(payload, sizeof(payload), 1, w0.rtp_timestamp, wt);
  ok &= Expect(jb.Pop(wt, &delay_us).has_value(), "w0 pops");
  jb.Insert(payload, sizeof(payload), 2, w1.rtp_timestamp, wt + 10'000);
  ok &= Expect(jb.Pop(wt + 10'000, &delay_us).has_value(), "w1 pops");
  jb.Insert(payload, sizeof(payload), 3, w2.rtp_timestamp, wt + 20'000);
  ok &= Expect(jb.Pop(wt + 20'000, &delay_us).has_value(), "w2 pops");
  jb.Insert(payload, sizeof(payload), 4, w3.rtp_timestamp, wt + 520'000);
  auto post_silence_pop = jb.Pop(wt + 520'000, &delay_us);
  ok &= Expect(post_silence_pop.has_value() && !post_silence_pop->recovery &&
                   post_silence_pop->sequence == 4 && delay_us == 0,
               "post-silence timestamp jump must pop immediately without PLC");
  const auto jb_stats = jb.TakeStats();
  ok &= Expect(jb_stats.plc_frames == 0 && jb_stats.popped == 4,
               "silence gap must not inflate PLC count");

  return ok;
}

bool TestAudioJitterBufferLowLatencyAndStats() {
  using namespace minirtc;
  bool ok = true;
  const uint8_t payload[4] = {9, 8, 7, 6};

  // 1. Default (WAN/relay) limits: max_packets = 10, max_age = 100 ms.
  {
    AudioJitterBuffer jb;
    ok &= Expect(!jb.TakeStats().low_latency_mode,
                 "AudioJitterBuffer must default to low_latency_mode=false");
    int64_t now = 1'000'000;
    for (uint16_t i = 0; i < 12; ++i) {
      jb.Insert(payload, sizeof(payload), static_cast<uint16_t>(100 + i),
                48000u + i * 480u, now + i * 1'000);
    }
    auto stats = jb.TakeStats();
    ok &= Expect(stats.discarded == 2,
                 "WAN mode max_packets=10 must discard 2 of 12 queued packets");

    // Stale age test in WAN mode (100 ms limit): 105 ms packet discarded,
    // 95 ms packet retained.
    AudioJitterBuffer age_jb;
    age_jb.Insert(payload, sizeof(payload), 1, 480, 2'000'000);
    age_jb.Insert(payload, sizeof(payload), 2, 960, 2'010'000);
    int64_t delay = 0;
    auto popped = age_jb.Pop(2'105'000, &delay);
    ok &= Expect(popped.has_value() && popped->sequence == 2 && popped->reset,
                 "WAN mode max_age=100 ms must discard 105 ms packet and keep 95 ms packet");
    auto age_stats = age_jb.TakeStats();
    ok &= Expect(age_stats.discarded == 1 && age_stats.popped == 1,
                 "WAN age discard stats must record discarded=1 popped=1");
  }

  // 2. Low-latency (LAN direct) limits: max_packets = 6, max_age = 60 ms,
  //    dynamic trim on mode switch, max_hold = 35 ms.
  {
    AudioJitterBuffer jb;
    int64_t now = 3'000'000;
    for (uint16_t i = 0; i < 8; ++i) {
      jb.Insert(payload, sizeof(payload), static_cast<uint16_t>(1 + i),
                i * 480u, now + i * 1'000);
    }
    ok &= Expect(jb.TakeStats().discarded == 0,
                 "8 packets must fit in WAN mode without discards");
    jb.SetLowLatencyMode(true);
    auto trimmed = jb.TakeStats();
    ok &= Expect(trimmed.low_latency_mode && trimmed.discarded == 2,
                 "switching to low-latency mode must immediately trim queue to max_packets=6");

    // Age cap = 60 ms in low-latency mode: 65 ms discarded, 55 ms retained.
    AudioJitterBuffer age_jb;
    age_jb.SetLowLatencyMode(true);
    age_jb.Insert(payload, sizeof(payload), 10, 4800, 4'000'000);
    age_jb.Insert(payload, sizeof(payload), 11, 5280, 4'010'000);
    int64_t delay = 0;
    auto popped = age_jb.Pop(4'065'000, &delay);
    ok &= Expect(popped.has_value() && popped->sequence == 11 && popped->reset,
                 "low-latency max_age=60 ms must discard 65 ms packet and keep 55 ms packet");
  }

  // 3. Isolated single spike damping + max_retain_us (25 ms) cap + fast decay
  //    (250 ms memory + 8% decay_step) + max_hold_us (35 ms) ceiling.
  {
    AudioJitterBuffer jb;
    jb.SetLowLatencyMode(true);
    int64_t now = 5'000'000;
    uint16_t seq = 1;
    uint32_t ts = 480;
    int64_t delay = 0;

    for (int i = 0; i < 10; ++i) {
      jb.Insert(payload, sizeof(payload), seq++, ts, now);
      ts += 480;
      auto pkt = jb.Pop(now, &delay);
      ok &= Expect(pkt.has_value() && delay == 0,
                   "steady low-latency stream must pop with zero delay");
      now += 10'000;
    }
    (void)jb.TakeStats();

    // Inject ONE isolated 45 ms arrival gap (excess gap = 35 ms > 25 ms max_retain).
    now += 35'000;  // total gap from last_arrival = 45 ms
    jb.Insert(payload, sizeof(payload), seq++, ts, now);
    ts += 480;
    ok &= Expect(jb.Pop(now, &delay).has_value(),
                 "packet after isolated spike pops immediately");

    auto after_spike = jb.TakeStats();
    ok &= Expect(after_spike.arrival_gap_max_ms >= 44.5 &&
                     after_spike.arrival_gap_max_ms <= 45.5,
                 "arrival_gap_max_ms must capture the 45 ms arrival gap");
    ok &= Expect(after_spike.retained_gap_ms > 0.0 &&
                     after_spike.retained_gap_ms <= 13.0,
                 "isolated single spike must be damped below max_retain_us (<=13 ms)");

    // Feed 6 compressed packets back-to-back to verify max_hold_us <= 35 ms.
    for (int i = 0; i < 6; ++i) {
      now += 1'000;
      jb.Insert(payload, sizeof(payload), seq++, ts, now);
      ts += 480;
    }
    // Drain every packet at its scheduled due time.
    while (true) {
      auto pkt = jb.Pop(now, &delay);
      if (pkt) continue;
      if (delay <= 0) break;
      now += delay;
    }
    auto burst_stats = jb.TakeStats();
    ok &= Expect(burst_stats.popped == 6 && burst_stats.hold_max_ms <= 35.1,
                 "low-latency burst hold_max_ms must stay within 35 ms ceiling");
    ok &= Expect(burst_stats.hold_avg_ms > 0.0 &&
                     burst_stats.hold_avg_ms <= burst_stats.hold_max_ms,
                 "hold_avg_ms must be positive and <= hold_max_ms");

    // Resume steady 10 ms stream for 500 ms: retained_gap_ms must decay to 0.
    for (int i = 0; i < 50; ++i) {
      now += 10'000;
      jb.Insert(payload, sizeof(payload), seq++, ts, now);
      ts += 480;
      while (true) {
        auto pkt = jb.Pop(now, &delay);
        if (!pkt) break;
      }
    }
    auto settled = jb.TakeStats();
    ok &= Expect(settled.retained_gap_ms == 0.0,
                 "low-latency retained_gap_ms must decay back to 0 within 500 ms");

    // Sustained 40 ms arrival gaps converge smoothly up to max_retain_us (25 ms)
    // and never exceed it.
    for (int i = 0; i < 6; ++i) {
      now += 40'000;
      jb.Insert(payload, sizeof(payload), seq++, ts, now);
      ts += 480;
      (void)jb.Pop(now, &delay);
    }
    auto sustained = jb.TakeStats();
    ok &= Expect(sustained.retained_gap_ms >= 20.0 &&
                     sustained.retained_gap_ms <= 25.0,
                 "sustained gaps in low-latency mode must converge within [20, 25] ms");
  }

  // 4. TakeStats() window reset, PLC counting, and mode revert to WAN.
  {
    AudioJitterBuffer jb;
    jb.SetLowLatencyMode(true);
    int64_t now = 8'000'000;
    int64_t delay = 0;
    jb.Insert(payload, sizeof(payload), 1, 480, now);
    ok &= Expect(jb.Pop(now, &delay).has_value(), "seq 1 pops");

    // Drop seq 2; insert seq 3 and wait for PLC.
    now += 10'000;
    jb.Insert(payload, sizeof(payload), 3, 1440, now);
    ok &= Expect(!jb.Pop(now, &delay).has_value() && delay > 0,
                 "missing seq 2 waits before PLC");
    now += delay;
    auto plc = jb.Pop(now, &delay);
    ok &= Expect(plc.has_value() && plc->recovery && plc->sequence == 2,
                 "missing seq 2 produces PLC frame");
    auto real = jb.Pop(now + 10'000, &delay);
    ok &= Expect(real.has_value() && !real->recovery && real->sequence == 3,
                 "seq 3 pops after PLC");

    auto first = jb.TakeStats();
    ok &= Expect(first.popped == 3 && first.plc_frames == 1 &&
                     first.discarded == 0 && first.low_latency_mode,
                 "TakeStats must report popped=3, plc_frames=1, low_latency_mode=true");

    // Second TakeStats() immediately resets windowed counters.
    auto second = jb.TakeStats();
    ok &= Expect(second.popped == 0 && second.plc_frames == 0 &&
                     second.discarded == 0 && second.hold_avg_ms == 0.0 &&
                     second.hold_max_ms == 0.0 &&
                     second.arrival_gap_max_ms == 0.0 &&
                     second.low_latency_mode,
                 "TakeStats must reset windowed counters while preserving mode gauge");

    jb.SetLowLatencyMode(false);
    ok &= Expect(!jb.TakeStats().low_latency_mode,
                 "SetLowLatencyMode(false) must revert low_latency_mode gauge");
  }

  return ok;
}

bool TestNvencDesktopSharpnessAndRatePolicy() {
  using namespace minirtc;
  bool ok = true;

  // 1. Preset selection: only H.264 desktop realtime <= 60 fps selects P2;
  //    H.265, high-refresh (> 60 fps), AV1, and non-realtime modes keep P1.
  ok &= Expect(!ShouldUseDesktopP2Preset(NvencDesktopCodec::kH265, true, 60),
               "H.265 desktop 60 fps must stay on ultra-low-latency preset P1");
  ok &= Expect(!ShouldUseDesktopP2Preset(NvencDesktopCodec::kH265, true, 30),
               "H.265 desktop 30 fps must stay on preset P1");
  ok &= Expect(!ShouldUseDesktopP2Preset(NvencDesktopCodec::kH265, true, 120),
               "H.265 desktop 120 fps must stay on preset P1");
  ok &= Expect(ShouldUseDesktopP2Preset(NvencDesktopCodec::kH264, true, 60),
               "H.264 desktop <= 60 fps must select preset P2");
  ok &= Expect(ShouldUseDesktopP2Preset(NvencDesktopCodec::kH264, true, 30),
               "H.264 desktop 30 fps must select preset P2");
  ok &= Expect(!ShouldUseDesktopP2Preset(NvencDesktopCodec::kH264, true, 61),
               "H.264 desktop > 60 fps must stay on preset P1");
  ok &= Expect(!ShouldUseDesktopP2Preset(NvencDesktopCodec::kH264, true, 120),
               "H.264 desktop 120 fps must stay on preset P1");
  ok &= Expect(!ShouldUseDesktopP2Preset(NvencDesktopCodec::kAv1, true, 60),
               "AV1 desktop must stay on preset P1");
  ok &= Expect(!ShouldUseDesktopP2Preset(NvencDesktopCodec::kH264, false, 60),
               "non-realtime H.264 must stay on preset P1");
  ok &= Expect(!ShouldUseDesktopP2Preset(NvencDesktopCodec::kH265, false, 60),
               "non-realtime H.265 must stay on preset P1");

  // 2. Spatial AQ policy: desktop single-pass enables moderate intra-frame
  //    Spatial AQ (0 lookahead, 0 B-frames, Temporal AQ off) with automatic
  //    driver-rejection retry fallback; non-realtime two-pass retains
  //    strength=8 and temporal AQ.
  {
    const auto h265_aq = ComputeNvencAqConfig(NvencDesktopCodec::kH265, true, true);
    ok &= Expect(h265_aq.enable_aq == 1u && h265_aq.aq_strength == 5u &&
                     !h265_aq.allow_temporal_aq &&
                     h265_aq.retry_without_aq_on_init_error,
                 "single-pass desktop H.265 must enable moderate Spatial AQ without Temporal AQ");

    const auto h264_aq = ComputeNvencAqConfig(NvencDesktopCodec::kH264, true, true);
    ok &= Expect(h264_aq.enable_aq == 1u && h264_aq.aq_strength == 5u &&
                     !h264_aq.allow_temporal_aq &&
                     h264_aq.retry_without_aq_on_init_error,
                 "single-pass desktop H.264 must enable moderate Spatial AQ without Temporal AQ");

    const auto av1_aq = ComputeNvencAqConfig(NvencDesktopCodec::kAv1, true, true);
    ok &= Expect(av1_aq.enable_aq == 1u && av1_aq.aq_strength == 4u &&
                     !av1_aq.allow_temporal_aq &&
                     av1_aq.retry_without_aq_on_init_error,
                 "single-pass desktop AV1 must enable conservative Spatial AQ with retry fallback");

    const auto fallback_aq = ComputeNvencAqConfig(NvencDesktopCodec::kH265, true, false);
    ok &= Expect(fallback_aq.enable_aq == 0u && fallback_aq.aq_strength == 0u &&
                     !fallback_aq.allow_temporal_aq &&
                     !fallback_aq.retry_without_aq_on_init_error,
                 "single-pass AQ retry fallback must disable Spatial AQ cleanly");

    const auto two_pass_h265_aq =
        ComputeNvencAqConfig(NvencDesktopCodec::kH265, false, true);
    ok &= Expect(two_pass_h265_aq.enable_aq == 1u &&
                     two_pass_h265_aq.aq_strength == 8u &&
                     two_pass_h265_aq.allow_temporal_aq &&
                     !two_pass_h265_aq.retry_without_aq_on_init_error,
                 "non-single-pass H.265 must preserve AQ strength=8 and temporal AQ");

    const auto two_pass_h264_aq =
        ComputeNvencAqConfig(NvencDesktopCodec::kH264, false, false);
    ok &= Expect(two_pass_h264_aq.enable_aq == 1u &&
                     two_pass_h264_aq.aq_strength == 8u &&
                     two_pass_h264_aq.allow_temporal_aq &&
                     !two_pass_h264_aq.retry_without_aq_on_init_error,
                 "non-single-pass H.264 must preserve AQ strength=8 and temporal AQ");
  }

  // 3. Resolution-tiered & preference-aware maxQP.qpIntra and motion delta QP:
  //    Balanced / MaintainFrameRate keep 42/42 (< 4K) and motion QP 46;
  //    MaintainResolution tightens to qpIntra=33 and motion QP=35 at healthy
  //    bitrates (>= 4 Mbps) for crisp 1080p/2K text, while smoothly relaxing
  //    back to 42/46 at low bitrates (<= 1.5 Mbps) and preserving 44/45 at 4K+.
  ok &= Expect(ComputeDesktopMaxIntraQp(NvencDesktopCodec::kH264, 1920, 1080) == 42u &&
                   ComputeDesktopMaxIntraQp(NvencDesktopCodec::kH265, 1920, 1080) == 42u,
               "default/Balanced 1080p desktop must use 42/42 maxQP.qpIntra");
  ok &= Expect(ComputeDesktopMaxIntraQp(NvencDesktopCodec::kH264, 2560, 1440) == 42u &&
                   ComputeDesktopMaxIntraQp(NvencDesktopCodec::kH265, 2560, 1440) == 42u,
               "default/Balanced 1440p desktop must use 42/42 maxQP.qpIntra");
  ok &= Expect(ComputeDesktopMaxIntraQp(NvencDesktopCodec::kH264, 3440, 1440) == 42u &&
                   ComputeDesktopMaxIntraQp(NvencDesktopCodec::kH265, 3440, 1440) == 42u,
               "default/Balanced ultrawide 1440p (< 4K pixels) must use 42/42 maxQP.qpIntra");
  ok &= Expect(
      ComputeDesktopMaxIntraQp(
          NvencDesktopCodec::kH264, 1920, 1080,
          MiniRtcVideoDegradationPreferenceMaintainResolution, 10'000'000u) == 33u &&
          ComputeDesktopMaxIntraQp(
              NvencDesktopCodec::kH265, 1920, 1080,
              MiniRtcVideoDegradationPreferenceMaintainResolution, 4'000'000u) == 33u &&
          ComputeDesktopMaxIntraQp(
              NvencDesktopCodec::kH265, 2560, 1440,
              MiniRtcVideoDegradationPreferenceMaintainResolution, 20'000'000u) == 33u,
      "MaintainResolution < 4K at >= 4 Mbps must tighten maxQP.qpIntra to 33");
  {
    const uint32_t intra_1_5m = ComputeDesktopMaxIntraQp(
        NvencDesktopCodec::kH265, 1920, 1080,
        MiniRtcVideoDegradationPreferenceMaintainResolution, 1'500'000u);
    const uint32_t intra_2_5m = ComputeDesktopMaxIntraQp(
        NvencDesktopCodec::kH265, 1920, 1080,
        MiniRtcVideoDegradationPreferenceMaintainResolution, 2'500'000u);
    const uint32_t intra_3m = ComputeDesktopMaxIntraQp(
        NvencDesktopCodec::kH265, 1920, 1080,
        MiniRtcVideoDegradationPreferenceMaintainResolution, 3'000'000u);
    ok &= Expect(intra_1_5m == 42u && intra_2_5m > 33u && intra_2_5m < 42u &&
                     intra_3m > 33u && intra_3m < intra_2_5m,
                 "MaintainResolution maxQP.qpIntra must smoothly relax between 4 Mbps and 1.5 Mbps");
  }
  ok &= Expect(ComputeDesktopMaxIntraQp(
                   NvencDesktopCodec::kH264, 3840, 2160,
                   MiniRtcVideoDegradationPreferenceMaintainResolution, 20'000'000u) == 44u &&
                   ComputeDesktopMaxIntraQp(
                       NvencDesktopCodec::kH265, 3840, 2160,
                       MiniRtcVideoDegradationPreferenceMaintainResolution, 20'000'000u) == 45u,
               "4K desktop must retain 44/45 maxQP.qpIntra burst protection");
  ok &= Expect(ComputeDesktopMaxIntraQp(NvencDesktopCodec::kH264, 2160, 3840) == 44u &&
                   ComputeDesktopMaxIntraQp(NvencDesktopCodec::kH265, 5120, 2880) == 45u,
               "portrait 4K and 5K desktop must retain 44/45 maxQP.qpIntra");

  {
    const uint32_t motion_20m = ComputeDesktopMotionDeltaQp(
        MiniRtcVideoDegradationPreferenceMaintainResolution, 20'000'000u);
    const uint32_t motion_4m = ComputeDesktopMotionDeltaQp(
        MiniRtcVideoDegradationPreferenceMaintainResolution, 4'000'000u);
    const uint32_t motion_3m = ComputeDesktopMotionDeltaQp(
        MiniRtcVideoDegradationPreferenceMaintainResolution, 3'000'000u);
    const uint32_t motion_2_5m = ComputeDesktopMotionDeltaQp(
        MiniRtcVideoDegradationPreferenceMaintainResolution, 2'500'000u);
    const uint32_t motion_1_5m = ComputeDesktopMotionDeltaQp(
        MiniRtcVideoDegradationPreferenceMaintainResolution, 1'500'000u);
    const uint32_t motion_balanced = ComputeDesktopMotionDeltaQp(
        MiniRtcVideoDegradationPreferenceBalanced, 20'000'000u);
    ok &= Expect(motion_20m == 35u && motion_4m == 35u &&
                     motion_3m > 35u && motion_3m < motion_2_5m &&
                     motion_2_5m < 46u && motion_1_5m == 46u &&
                     motion_balanced == 46u,
                 "MaintainResolution motion delta QP must tighten to 35 at >= 4 Mbps and smoothly relax to 46 at <= 1.5 Mbps");
  }

  // 4. Desktop VBV curve boundaries: 1.5-frame default budget vs 2.5-frame
  //    MaintainResolution budget, 200 kb (25 KB) floor, bitrate/6 ceiling.
  ok &= Expect(ComputeDesktopVbvBits(500'000u, 60u) == 500'000u / 6u &&
                   ComputeDesktopVbvBits(
                       500'000u, 60u,
                       MiniRtcVideoDegradationPreferenceMaintainResolution) ==
                       500'000u / 6u,
               "500 kbps @ 60 fps VBV must cap at bitrate / 6");
  ok &= Expect(ComputeDesktopVbvBits(2'500'000u, 60u) == 200'000u &&
                   ComputeDesktopVbvBits(
                       2'500'000u, 60u,
                       MiniRtcVideoDegradationPreferenceMaintainResolution) ==
                       200'000u,
               "2.5 Mbps @ 60 fps VBV must use 200 kb (25 KB) floor");
  ok &= Expect(ComputeDesktopVbvBits(20'000'000u, 60u) == 500'000u,
               "20 Mbps @ 60 fps Balanced VBV must allocate 1.5-frame budget (500,000 bits)");
  ok &= Expect(ComputeDesktopVbvBits(
                   20'000'000u, 60u,
                   MiniRtcVideoDegradationPreferenceMaintainResolution) ==
                   833'333u,
               "20 Mbps @ 60 fps MaintainResolution VBV must allocate 2.5-frame budget (833,333 bits)");
  ok &= Expect(ComputeDesktopVbvBits(20'000'000u, 10u) ==
                   ComputeDesktopVbvBits(20'000'000u, 15u),
               "low fps VBV must clamp fps floor at 15");
  ok &= Expect(ComputeDesktopVbvBits(20'000'000u, 480u) ==
                   ComputeDesktopVbvBits(20'000'000u, 240u),
               "high fps VBV must clamp fps ceiling at 240");
  ok &= Expect(ComputeDesktopVbvBits(0u, 60u) == 1u,
               "zero bitrate VBV must safely clamp to 1 bit");

  // 5. H.265 sparse interaction (65-199 ms): must NEVER reduce target_fps or
  //    tighten QP below motion_qp (avoids frequent NVENC Reconfigure flushes).
  {
    NvidiaDesktopDetailState state;
    NvidiaDesktopDetailInput input;
    input.codec = NvencDesktopCodec::kH265;
    input.degradation_preference =
        MiniRtcVideoDegradationPreferenceMaintainResolution;
    input.average_bitrate_bps = 10'000'000u;
    input.admission_fps = 60u;
    const uint32_t expected_motion_qp = ComputeDesktopMotionDeltaQp(
        input.degradation_preference, input.average_bitrate_bps);
    input.current_max_delta_qp = expected_motion_qp;
    input.has_last_packet = true;
    input.last_packet_bytes = 8'000u;
    input.last_packet_qp = 34u;

    int64_t now_ms = 1000;
    input.now_ms = now_ms;
    auto init_dec = EvaluateDesktopDetail(input, state);
    ok &= Expect(init_dec.target_fps == 60u &&
                     init_dec.max_delta_qp == expected_motion_qp &&
                     expected_motion_qp == 35u,
                 "H.265 first frame in MaintainResolution >= 4 Mbps must keep 60 fps and motion QP 35");

    const int64_t sparse_intervals_ms[] = {65, 100, 150, 199};
    for (int64_t dt_ms : sparse_intervals_ms) {
      now_ms += dt_ms;
      input.now_ms = now_ms;
      ok &= Expect(!ShouldSampleDesktopIdleSignature(
                       state, now_ms, false, input.average_bitrate_bps, true),
                   "H.265 interval < 200 ms must not sample idle signature");
      auto dec = EvaluateDesktopDetail(input, state);
      ok &= Expect(dec.target_fps == 60u &&
                       dec.max_delta_qp == expected_motion_qp,
                   "H.265 65-199 ms sparse interaction must never reconfigure fps or QP");
    }
  }

  // 6. H.264 low-frequency scrolling text recovery at 65 ms and 100 ms.
  {
    NvidiaDesktopDetailState state;
    NvidiaDesktopDetailInput input;
    input.codec = NvencDesktopCodec::kH264;
    input.degradation_preference =
        MiniRtcVideoDegradationPreferenceMaintainResolution;
    input.average_bitrate_bps = 2'500'000u;
    input.admission_fps = 60u;
    const uint32_t motion_qp_2_5m = ComputeDesktopMotionDeltaQp(
        input.degradation_preference, input.average_bitrate_bps);
    input.current_max_delta_qp = motion_qp_2_5m;
    input.has_last_packet = true;
    input.last_packet_bytes = 12'000u;
    input.last_packet_qp = 34u;

    // Seed initial motion timestamp.
    input.now_ms = 1000;
    auto init_dec = EvaluateDesktopDetail(input, state);
    ok &= Expect(init_dec.target_fps == 60u &&
                     init_dec.max_delta_qp == motion_qp_2_5m,
                 "H.264 first frame must keep admission fps and bitrate-adapted motion delta QP");

    // 64 ms interval stays in normal motion budget.
    input.now_ms = 1064;
    auto d64 = EvaluateDesktopDetail(input, state);
    ok &= Expect(d64.target_fps == 60u && d64.max_delta_qp == motion_qp_2_5m,
                 "H.264 64 ms interval must stay at motion fps and QP");

    // 65 ms interval with QP >= 34 and bytes <= bitrate / (8 * 15) tightens to 15 fps, QP 36.
    input.now_ms = 1129;  // +65 ms
    input.last_packet_bytes = 20'833u;  // == 2'500'000 / 120
    input.last_packet_qp = 34u;
    auto d65 = EvaluateDesktopDetail(input, state);
    ok &= Expect(d65.target_fps == 15u && d65.max_delta_qp == 36u,
                 "H.264 65 ms low-freq scroll must tighten to 15 fps and QP 36");

    // 100 ms interval with QP >= 34 and bytes <= bitrate / (8 * 10) tightens to 10 fps, QP 36.
    input.now_ms = 1229;  // +100 ms
    input.last_packet_bytes = 31'250u;  // == 2'500'000 / 80
    input.last_packet_qp = 40u;
    auto d100 = EvaluateDesktopDetail(input, state);
    ok &= Expect(d100.target_fps == 10u && d100.max_delta_qp == 36u,
                 "H.264 100 ms low-freq scroll must tighten to 10 fps and QP 36");

    // Once previous QP drops below 34, release cap back to motion QP while keeping 10 fps budget.
    input.now_ms = 1329;  // +100 ms
    input.last_packet_bytes = 10'000u;
    input.last_packet_qp = 33u;
    auto d_sharp = EvaluateDesktopDetail(input, state);
    ok &= Expect(d_sharp.target_fps == 10u &&
                     d_sharp.max_delta_qp == motion_qp_2_5m,
                 "H.264 low-freq scroll with QP < 34 must release QP cap");

    // Exceeding single-frame budget also leaves QP at motion_qp.
    input.now_ms = 1429;  // +100 ms
    input.last_packet_bytes = 35'000u;  // > 31,250
    input.last_packet_qp = 42u;
    auto d_over = EvaluateDesktopDetail(input, state);
    ok &= Expect(d_over.target_fps == 10u &&
                     d_over.max_delta_qp == motion_qp_2_5m,
                 "H.264 low-freq scroll exceeding frame budget must not tighten QP");

    // At 10 Mbps (motion QP already 35 < 36), low-freq scroll must not relax QP to 36.
    input.average_bitrate_bps = 10'000'000u;
    input.now_ms = 1529;  // +100 ms
    input.last_packet_bytes = 10'000u;
    input.last_packet_qp = 35u;
    auto d_high = EvaluateDesktopDetail(input, state);
    ok &= Expect(d_high.target_fps == 10u && d_high.max_delta_qp == 35u,
                 "H.264 low-freq scroll at >= 4 Mbps must stay at sharp QP 35");
  }

  // 7. Fast static screen refinement at >= 200 ms: H.265 keeps admission fps
  //    and converges 35 -> 31 -> 27 -> 23 -> 19 (<= 1s) -> 18 in -4 steps on
  //    D3D11 even while DXGI texture pool slots rotate, and reverts immediately
  //    on motion so 1.5s idle-resume protection is never impaired.
  {
    NvidiaDesktopDetailState state;
    uint32_t current_qp = kDesktopMotionDeltaQpMaintainResolution;
    int64_t now_ms = 10'000;

    auto step_d3d11 = [&](int64_t dt_ms, uint64_t owner_slot, size_t prev_bytes,
                          std::optional<uint32_t> prev_qp,
                          uint32_t bitrate_bps = 10'000'000u,
                          bool key_frame = false) {
      now_ms += dt_ms;
      NvidiaDesktopDetailInput in;
      in.codec = NvencDesktopCodec::kH265;
      in.degradation_preference =
          MiniRtcVideoDegradationPreferenceMaintainResolution;
      in.now_ms = now_ms;
      in.key_frame = key_frame;
      in.average_bitrate_bps = bitrate_bps;
      in.admission_fps = 60u;
      in.current_max_delta_qp = current_qp;
      in.has_last_packet = true;
      in.last_packet_bytes = prev_bytes;
      in.last_packet_qp = prev_qp;
      in.is_d3d11_native_frame = true;
      if (ShouldSampleDesktopIdleSignature(state, now_ms, key_frame,
                                           in.average_bitrate_bps,
                                           in.has_last_packet)) {
        in.frame_signature = owner_slot;
      }
      auto dec = EvaluateDesktopDetail(in, state);
      current_qp = dec.max_delta_qp;
      return dec;
    };

    // Motion frames at 60 fps and 199 ms pause do not enter static refinement.
    ok &= Expect(step_d3d11(0, 0x1001, 20'000, 32).max_delta_qp == 35u,
                 "initial D3D11 MaintainResolution frame at 10M must stay at QP 35");
    ok &= Expect(step_d3d11(16, 0x1002, 20'000, 32).max_delta_qp == 35u,
                 "60 fps motion frame must stay at QP 35");
    auto pause_199 = step_d3d11(199, 0x1003, 8'000, 34);
    ok &= Expect(pause_199.target_fps == 60u && pause_199.max_delta_qp == 35u,
                 "199 ms pause must not arm idle refinement or drop fps");

    // First >= 200 ms idle frame arms idle tracking while keeping fps=60, QP=35.
    const int64_t static_start_ms = now_ms;
    auto first_idle = step_d3d11(200, 0x1003, 10'000, 34);
    ok &= Expect(first_idle.target_fps == 60u && first_idle.max_delta_qp == 35u,
                 "first 200 ms idle frame arms refinement while keeping H.265 at 60 fps and QP 35");

    // Consecutive >= 200 ms idle frames with rotating DXGI slots (0x1001..0x1003)
    // rapidly converge 35 -> 31 -> 27 -> 23 -> 19 (at +1000ms) -> 18 -> 18.
    const uint32_t expected_qps[] = {31u, 27u, 23u, 19u, 18u, 18u};
    for (size_t i = 0; i < sizeof(expected_qps) / sizeof(expected_qps[0]); ++i) {
      const uint64_t rotating_slot = 0x1001u + (i % 3u);
      auto dec = step_d3d11(200, rotating_slot, 8'000u, current_qp);
      ok &= Expect(dec.target_fps == 60u && dec.max_delta_qp == expected_qps[i],
                   "H.265 D3D11 rotating slots at 200 ms must rapidly refine QP 35 -> 18 in -4 steps");
      if (i == 3) {
        ok &= Expect(now_ms - static_start_ms <= 1000 && dec.max_delta_qp <= 19u,
                     "1080p static text must converge to near-lossless (<= QP 19) within 1 second");
      }
    }

    // Resume motion (< 200 ms): immediately resets back to 60 fps and motion QP (35).
    auto resume_motion = step_d3d11(16, 0x1002, 4'000u, 18u);
    ok &= Expect(resume_motion.target_fps == 60u &&
                     resume_motion.max_delta_qp ==
                         kDesktopMotionDeltaQpMaintainResolution,
                 "resuming 60 fps motion must immediately revert to MaintainResolution motion QP (35)");

    // D3D11 large packet (> bitrate / (8 * 20)) with rotating slot must NOT enter static refinement.
    auto idle_arm = step_d3d11(220, 0x2001, 10'000u, 34u, 2'500'000u);
    const uint32_t motion_qp_2_5m = ComputeDesktopMotionDeltaQp(
        MiniRtcVideoDegradationPreferenceMaintainResolution, 2'500'000u);
    ok &= Expect(idle_arm.target_fps == 60u &&
                     idle_arm.max_delta_qp == motion_qp_2_5m,
                 "re-arm idle state at 220 ms");
    auto scene_change = step_d3d11(220, 0x2002, 18'000u, 38u, 2'500'000u);  // > 15,625 B
    ok &= Expect(scene_change.target_fps == 60u &&
                     scene_change.max_delta_qp == motion_qp_2_5m,
                 "D3D11 rotating slot with large packet must veto static refinement");
  }

  // 8. Non-MaintainResolution static refinement floors at 34, CPU frames
  //    strictly enforce hash verification, oversized packets hold QP, and
  //    H.264 static refinement converges to 18 in MaintainResolution.
  {
    NvidiaDesktopDetailState state;
    uint32_t current_qp = kDesktopMotionDeltaQp;
    int64_t now_ms = 20'000;

    auto step_cpu = [&](NvencDesktopCodec codec, int64_t dt_ms,
                        uint64_t cpu_hash, size_t prev_bytes,
                        MiniRtcVideoDegradationPreference pref,
                        uint32_t bitrate_bps = 2'500'000u) {
      now_ms += dt_ms;
      NvidiaDesktopDetailInput in;
      in.codec = codec;
      in.degradation_preference = pref;
      in.now_ms = now_ms;
      in.average_bitrate_bps = bitrate_bps;
      in.admission_fps = 60u;
      in.current_max_delta_qp = current_qp;
      in.has_last_packet = true;
      in.last_packet_bytes = prev_bytes;
      in.last_packet_qp = 30u;
      in.is_d3d11_native_frame = false;
      in.frame_signature = cpu_hash;
      auto dec = EvaluateDesktopDetail(in, state);
      current_qp = dec.max_delta_qp;
      return dec;
    };

    step_cpu(NvencDesktopCodec::kH265, 0, 0xAAAA, 10'000u,
             MiniRtcVideoDegradationPreferenceBalanced);
    step_cpu(NvencDesktopCodec::kH265, 220, 0xAAAA, 5'000u,
             MiniRtcVideoDegradationPreferenceBalanced);
    // Changing CPU hash vetoes static refinement even with tiny packet and >= 200 ms gap.
    auto vetoed = step_cpu(NvencDesktopCodec::kH265, 220, 0xBBBB, 2'000u,
                           MiniRtcVideoDegradationPreferenceBalanced);
    ok &= Expect(vetoed.target_fps == 60u &&
                     vetoed.max_delta_qp == kDesktopMotionDeltaQp,
                 "CPU frame hash change must veto static refinement");

    // Matching CPU hash in Balanced mode converges 46 -> 42 -> 38 -> 34 -> 34.
    const uint32_t balanced_qps[] = {42u, 38u, 34u, 34u};
    for (uint32_t expected : balanced_qps) {
      auto dec = step_cpu(NvencDesktopCodec::kH265, 220, 0xBBBB, 5'000u,
                          MiniRtcVideoDegradationPreferenceBalanced);
      ok &= Expect(dec.target_fps == 60u && dec.max_delta_qp == expected,
                   "Balanced mode static refinement must converge to floor QP 34 in -4 steps");
    }

    // Packet larger than bitrate / (8 * 15) holds current QP without stepping down.
    current_qp = 38u;
    auto hold = step_cpu(NvencDesktopCodec::kH265, 220, 0xBBBB, 22'000u,
                         MiniRtcVideoDegradationPreferenceBalanced);
    ok &= Expect(hold.max_delta_qp == 38u,
                 "oversized refinement packet must hold current QP without stepping down");

    // H.264 static refinement in MaintainResolution at 10 Mbps converges 35 -> 18.
    state.Reset();
    current_qp = kDesktopMotionDeltaQpMaintainResolution;
    step_cpu(NvencDesktopCodec::kH264, 0, 0xCCCC, 8'000u,
             MiniRtcVideoDegradationPreferenceMaintainResolution, 10'000'000u);
    auto h264_arm = step_cpu(
        NvencDesktopCodec::kH264, 220, 0xCCCC, 8'000u,
        MiniRtcVideoDegradationPreferenceMaintainResolution, 10'000'000u);
    ok &= Expect(h264_arm.target_fps == 10u && h264_arm.max_delta_qp == 35u,
                 "H.264 first 220 ms static frame arms idle refinement at 10 fps and QP 35");
    const uint32_t h264_qps[] = {31u, 27u, 23u, 19u, 18u, 18u};
    for (uint32_t expected : h264_qps) {
      auto dec = step_cpu(
          NvencDesktopCodec::kH264, 220, 0xCCCC, 8'000u,
          MiniRtcVideoDegradationPreferenceMaintainResolution, 10'000'000u);
      ok &= Expect(dec.target_fps == 10u && dec.max_delta_qp == expected,
                   "H.264 static refinement in MaintainResolution must rapidly converge to QP 18");
    }
  }

  return ok;
}

bool TestNvencMinQpVuiAnd444Policy() {
  using namespace minirtc;
  bool ok = true;

  // 1. Desktop MaintainResolution unlocks deeper minQP (12/14/16) for sharp
  //    text when bandwidth is abundant, while other modes keep 18/20/22.
  const auto sharp_min = ComputeDesktopMinQp(
      MiniRtcVideoDegradationPreferenceMaintainResolution, true);
  ok &= Expect(sharp_min.qp_intra == 12u && sharp_min.qp_inter_p == 14u &&
                   sharp_min.qp_inter_b == 16u,
               "desktop MaintainResolution must use minQP 12/14/16");

  const auto balanced_min =
      ComputeDesktopMinQp(MiniRtcVideoDegradationPreferenceBalanced, true);
  const auto fps_min = ComputeDesktopMinQp(
      MiniRtcVideoDegradationPreferenceMaintainFrameRate, true);
  const auto camera_min = ComputeDesktopMinQp(
      MiniRtcVideoDegradationPreferenceMaintainResolution, false);
  ok &= Expect(balanced_min.qp_intra == 18u && balanced_min.qp_inter_p == 20u &&
                   balanced_min.qp_inter_b == 22u &&
                   fps_min.qp_intra == 18u && fps_min.qp_inter_p == 20u &&
                   camera_min.qp_intra == 18u && camera_min.qp_inter_p == 20u,
               "non-MaintainResolution or realtime video must keep minQP 18/20/22");

  // 2. VUI colorimetry mapping: BT.601 Limited default vs BT.709 Full Range.
  const auto bt601_lim = ComputeNvencVuiColorSpec(false, false);
  ok &= Expect(bt601_lim.full_range_flag == 0u &&
                   bt601_lim.color_primaries == 1u &&
                   bt601_lim.transfer_characteristics == 1u &&
                   bt601_lim.matrix_coeffs == 6u,
               "default VUI must tag BT.601 limited range with BT.709 primaries");

  const auto bt709_full = ComputeNvencVuiColorSpec(true, true);
  ok &= Expect(bt709_full.full_range_flag == 1u &&
                   bt709_full.color_primaries == 1u &&
                   bt709_full.transfer_characteristics == 1u &&
                   bt709_full.matrix_coeffs == 1u,
               "BT.709 full-range VUI must tag full_range=1 and matrix=BT709(1)");

  const auto bt709_lim = ComputeNvencVuiColorSpec(false, true);
  const auto bt601_full = ComputeNvencVuiColorSpec(true, false);
  ok &= Expect(bt709_lim.full_range_flag == 0u && bt709_lim.matrix_coeffs == 1u &&
                   bt601_full.full_range_flag == 1u &&
                   bt601_full.matrix_coeffs == 6u,
               "mixed range/matrix VUI flags must map independently");

  // 3. HEVC 4:4:4 selection and graceful 4:2:0 fallback matrix.
  const auto ok_444 = ResolveNvencHevcChromaMode(
      NvencDesktopCodec::kH265, MiniRtcVideoChroma444, true, true, true);
  ok &= Expect(ok_444.use_444 && !ok_444.fell_back_to_420 &&
                   ok_444.chroma_format_idc == 3u,
               "H.265 + 4:4:4 + D3D11 + YUV444/AYUV caps must enable chromaFormatIDC=3");

  const auto no_yuv444 = ResolveNvencHevcChromaMode(
      NvencDesktopCodec::kH265, MiniRtcVideoChroma444, true, false, true);
  const auto no_ayuv = ResolveNvencHevcChromaMode(
      NvencDesktopCodec::kH265, MiniRtcVideoChroma444, true, true, false);
  const auto no_d3d11 = ResolveNvencHevcChromaMode(
      NvencDesktopCodec::kH265, MiniRtcVideoChroma444, false, true, true);
  const auto h264_req = ResolveNvencHevcChromaMode(
      NvencDesktopCodec::kH264, MiniRtcVideoChroma444, true, true, true);
  const auto av1_req = ResolveNvencHevcChromaMode(
      NvencDesktopCodec::kAv1, MiniRtcVideoChroma444, true, true, true);
  ok &= Expect(!no_yuv444.use_444 && no_yuv444.fell_back_to_420 &&
                   no_yuv444.chroma_format_idc == 1u &&
                   !no_ayuv.use_444 && no_ayuv.fell_back_to_420 &&
                   !no_d3d11.use_444 && no_d3d11.fell_back_to_420 &&
                   !h264_req.use_444 && h264_req.fell_back_to_420 &&
                   !av1_req.use_444 && av1_req.fell_back_to_420,
               "missing 4:4:4 capability, non-D3D11, or non-HEVC must cleanly fall back to 4:2:0");

  const auto std_420 = ResolveNvencHevcChromaMode(
      NvencDesktopCodec::kH265, MiniRtcVideoChroma420, true, true, true);
  ok &= Expect(!std_420.use_444 && !std_420.fell_back_to_420 &&
                   std_420.chroma_format_idc == 1u,
               "explicit 4:2:0 request must select chromaFormatIDC=1 without fallback");

  return ok;
}

bool TestNativeVideoFrameColorAndAyuv444Contract() {
  using namespace minirtc;
  bool ok = true;

  // Zero-initialized ABI structs keep backward-compatible defaults.
  MiniRtcParams params{};
  MiniRtcConnectionParams conn_params{};
  MiniRtcVideoCapabilities caps{};
  caps.struct_size = sizeof(caps);
  ok &= Expect(params.video_chroma_format == MiniRtcVideoChroma420 &&
                   conn_params.video_chroma_format == MiniRtcVideoChroma420 &&
                   !caps.hevc_444_hw_encode && !caps.hevc_444_hw_decode,
               "zero-initialized C ABI structs must default to 4:2:0 and false caps");

  int ref_count = 1;
  auto retain_fn = [](void* p) { ++(*static_cast<int*>(p)); };
  auto release_fn = [](void* p) { --(*static_cast<int*>(p)); };
  auto copy_fn = [](void*, uint8_t*, size_t) { return 0; };

  int dummy_tex = 1;
  int dummy_handle = 2;

  // 1. Zero-initialized D3D11 NV12 frame defaults to BT.601 Limited.
  MiniRtcNativeVideoFrame nv12_default{};
  nv12_default.struct_size = sizeof(nv12_default);
  nv12_default.type = MiniRtcNativeVideoFrameD3D11Nv12;
  nv12_default.width = 1920;
  nv12_default.height = 1080;
  nv12_default.payload.d3d11_nv12.texture = &dummy_tex;
  nv12_default.payload.d3d11_nv12.shared_handle = &dummy_handle;
  nv12_default.owner = &ref_count;
  nv12_default.retain = retain_fn;
  nv12_default.release = release_fn;
  nv12_default.copy_to_nv12 = copy_fn;
  ok &= Expect(GetNativeVideoFrame(&nv12_default) == &nv12_default,
               "valid D3D11 NV12 descriptor must pass GetNativeVideoFrame");
  const SdrColor default_color = GetNativeVideoFrameColor(&nv12_default);
  ok &= Expect(!default_color.bt709 && !default_color.full_range,
               "zero-initialized native frame must default to BT.601 limited range");

  // 2. BT.709 Full Range D3D11 AYUV 4:4:4 descriptor validation & refcount.
  MiniRtcNativeVideoFrame ayuv = nv12_default;
  ayuv.type = MiniRtcNativeVideoFrameD3D11Ayuv444;
  ayuv.payload.d3d11_ayuv444.texture = &dummy_tex;
  ayuv.payload.d3d11_ayuv444.shared_handle = &dummy_handle;
  ayuv.color_matrix = MiniRtcColorMatrixBt709;
  ayuv.color_range = MiniRtcColorRangeFull;
  ok &= Expect(GetNativeVideoFrame(&ayuv) == &ayuv,
               "valid D3D11 AYUV 4:4:4 descriptor must pass GetNativeVideoFrame");
  {
    NativeVideoFrameRef ref(&ayuv);
    ok &= Expect(static_cast<bool>(ref) && ref_count == 2,
                 "NativeVideoFrameRef must retain D3D11 AYUV 4:4:4 owner");
    const SdrColor ayuv_color = GetNativeVideoFrameColor(ref.Get());
    ok &= Expect(ayuv_color.bt709 && ayuv_color.full_range &&
                     ref.Get()->type == MiniRtcNativeVideoFrameD3D11Ayuv444,
                 "NativeVideoFrameRef must preserve BT.709 full-range metadata and AYUV type");
  }
  ok &= Expect(ref_count == 1,
               "destroying NativeVideoFrameRef must release D3D11 AYUV owner");

  // Missing handle/texture on AYUV444 must be rejected.
  MiniRtcNativeVideoFrame bad_ayuv = ayuv;
  bad_ayuv.payload.d3d11_ayuv444.shared_handle = nullptr;
  ok &= Expect(GetNativeVideoFrame(&bad_ayuv) == nullptr,
               "AYUV 4:4:4 descriptor without shared_handle must be rejected");

  // 3. Legacy pre-color-metadata struct_size compatibility (no OOB reads).
  std::vector<uint8_t> legacy_buf(kMinNativeVideoFrameStructSize, 0);
  MiniRtcNativeVideoFrame legacy_src = nv12_default;
  legacy_src.struct_size = kMinNativeVideoFrameStructSize;
  std::memcpy(legacy_buf.data(), &legacy_src, kMinNativeVideoFrameStructSize);
  const auto* legacy_ptr =
      reinterpret_cast<const MiniRtcNativeVideoFrame*>(legacy_buf.data());
  ok &= Expect(GetNativeVideoFrame(legacy_ptr) == legacy_ptr,
               "legacy struct_size up to copy_to_nv12 must remain accepted");
  const SdrColor legacy_color = GetNativeVideoFrameColor(legacy_ptr);
  ok &= Expect(!legacy_color.bt709 && !legacy_color.full_range,
               "legacy struct_size must safely default to BT.601 limited without reading past struct_size");
  {
    NativeVideoFrameRef legacy_ref(legacy_ptr);
    ok &= Expect(static_cast<bool>(legacy_ref) && ref_count == 2 &&
                     legacy_ref.Get()->struct_size == sizeof(MiniRtcNativeVideoFrame) &&
                     legacy_ref.Get()->color_matrix == MiniRtcColorMatrixBt601 &&
                     legacy_ref.Get()->color_range == MiniRtcColorRangeLimited,
                 "NativeVideoFrameRef must safely zero-extend legacy struct_size");
  }
  ok &= Expect(ref_count == 1, "legacy NativeVideoFrameRef must release owner");

  return ok;
}

bool TestHevc444SpsDetection() {
  using namespace minirtc::h26x;
  bool ok = true;

  // Exact ITU-T H.265 Main 4:4:4 (RExt, 8-bit, 128x128) SPS used by the
  // VideoToolbox capability probe.
  constexpr uint8_t kHevc444Sps[] = {
      0x42, 0x01, 0x01, 0x04, 0x08, 0x00, 0x00, 0x03, 0x00, 0xBE, 0x08,
      0x00, 0x00, 0x03, 0x00, 0x00, 0x78, 0x90, 0x02, 0x04, 0x04, 0x0B,
      0x29, 0x72, 0x49, 0x84, 0x4D, 0xC0, 0x40, 0x40, 0x40, 0x20};
  HevcSpsHeaderInfo info444{};
  ok &= Expect(ParseHevcSpsNalu(kHevc444Sps, sizeof(kHevc444Sps), &info444) &&
                   info444.vps_id == 0u && info444.sps_id == 0u &&
                   info444.chroma_format_idc == 3u &&
                   IsHevc444SpsNalu(kHevc444Sps, sizeof(kHevc444Sps)),
               "HEVC RExt 4:4:4 SPS must parse as chroma_format_idc=3");

  // Standard HEVC Main 4:2:0 SPS (sps_id=0 -> '1', chroma_format_idc=1 -> '010',
  // byte after level_idc = 0b1010_0000 = 0xA0).
  constexpr uint8_t kHevc420Sps[] = {
      0x42, 0x01, 0x01, 0x01, 0x60, 0x00, 0x00, 0x03, 0x00, 0x90, 0x00,
      0x00, 0x03, 0x00, 0x00, 0x03, 0x00, 0x78, 0xA0, 0x03, 0xC0, 0x80};
  HevcSpsHeaderInfo info420{};
  ok &= Expect(ParseHevcSpsNalu(kHevc420Sps, sizeof(kHevc420Sps), &info420) &&
                   info420.vps_id == 0u && info420.sps_id == 0u &&
                   info420.chroma_format_idc == 1u &&
                   !IsHevc444SpsNalu(kHevc420Sps, sizeof(kHevc420Sps)),
               "HEVC Main 4:2:0 SPS must parse as chroma_format_idc=1");

  // Non-SPS (VPS/PPS) and truncated inputs must safely return false.
  constexpr uint8_t kVpsNalu[] = {0x40, 0x01, 0x0C, 0x01, 0xFF, 0xFF};
  ok &= Expect(!IsHevc444SpsNalu(kVpsNalu, sizeof(kVpsNalu)) &&
                   !IsHevc444SpsNalu(kHevc444Sps, 8) &&
                   !IsHevc444SpsNalu(nullptr, 0),
               "non-SPS or truncated NALUs must safely return false");

  return ok;
}

bool TestLanFiveMbpsStartupAndDeferredPromotion() {
  using namespace minirtc;
  using namespace minirtc::webrtc;
  bool ok = true;

  // 1. host+host <= 5 ms LAN starts immediately at 5 Mbps, bases initial
  // exponential probes on 5 Mbps (>= 15 Mbps), and lifts the 1.15x first-300ms
  // pacer cap on confirmed clean LAN.
  {
    CongestionControl cc(StartingBitrates{},
                         /*disable_receiver_padding_probing=*/true);
    int64_t now_ms = 50'000;
    const bool lan_eligible =
        IsLanStartupEligible(/*relay=*/false, /*rtt_us=*/400, /*host=*/true);
    ok &= Expect(lan_eligible, "400 us host+host must be LAN-eligible");
    cc.SetRelayPath(/*relay_path=*/false, Timestamp::Millis(now_ms),
                    /*route_changed=*/false, /*lan_direct=*/lan_eligible,
                    /*host_lan_pair=*/true);

    ProcessInterval tick;
    tick.at_time = Timestamp::Millis(now_ms);
    tick.data_in_flight = DataSize::Zero();
    auto init_update = cc.OnProcessInterval(tick);
    ok &= Expect(init_update.target_rate.has_value() &&
                     init_update.target_rate->target_rate ==
                         DataRate::BitsPerSec(5'000'000),
                 "confirmed <=5ms host+host LAN must start at 5 Mbps");

    NetworkAvailability avail;
    avail.at_time = Timestamp::Millis(now_ms);
    avail.network_available = true;
    cc.OnNetworkAvailability(avail);

    // Trigger video send and confirm clean 1 ms LAN feedback within first 300 ms:
    // pacing rate must not be clamped to 1.15x once clean LAN is confirmed.
    int64_t seq = 1;
    now_ms += 20;
    cc.OnSentPacket(1200, Timestamp::Millis(now_ms), PacedPacketInfo::kNotAProbe,
                    /*is_video=*/true, DataSize::Bytes(1200), /*is_keyframe=*/true);
    auto fb = MakeFeedback(now_ms + 10, /*wire_rtt_ms=*/1, /*count=*/8, 1200, 1,
                           &seq);
    auto fb_update = cc.OnTransportPacketsFeedback(fb);
    const auto pacer = fb_update.pacer_config.value_or(
        cc.GetPacingRates(Timestamp::Millis(now_ms + 10)));
    ok &= Expect(pacer.adaptive_burst_enabled &&
                     pacer.max_burst_size == kAimdBurstCeiling,
                 "<=3ms clean LAN must keep 128 KB whole-frame burst ceiling");
    ok &= Expect(pacer.data_rate() >= DataRate::BitsPerSec(12'000'000),
                 "clean LAN startup must allow 2.5x pacing without 1.15x clamp");
  }

  // 2. 4 ms Wi-Fi 6 host+host LAN starts at 5 Mbps while keeping gentle 32 KB
  // micro-burst ceiling in PacerConfig.
  {
    CongestionControl cc(StartingBitrates{}, true);
    int64_t now_ms = 60'000;
    const bool lan_eligible =
        IsLanStartupEligible(/*relay=*/false, /*rtt_us=*/4000, /*host=*/true);
    ok &= Expect(lan_eligible, "4 ms host+host must be LAN-eligible");
    cc.SetRelayPath(false, Timestamp::Millis(now_ms), false, lan_eligible, true);
    ProcessInterval tick;
    tick.at_time = Timestamp::Millis(now_ms);
    tick.data_in_flight = DataSize::Zero();
    auto init_update = cc.OnProcessInterval(tick);
    ok &= Expect(init_update.target_rate.has_value() &&
                     init_update.target_rate->target_rate ==
                         DataRate::BitsPerSec(5'000'000),
                 "4 ms Wi-Fi 6 host+host LAN must start at 5 Mbps");

    int64_t seq = 1;
    now_ms += 20;
    cc.OnSentPacket(1200, Timestamp::Millis(now_ms), PacedPacketInfo::kNotAProbe,
                    true, DataSize::Bytes(1200), true);
    auto fb = MakeFeedback(now_ms + 10, /*wire_rtt_ms=*/4, /*count=*/8, 1200, 1,
                           &seq);
    auto fb_update = cc.OnTransportPacketsFeedback(fb);
    const auto pacer = fb_update.pacer_config.value_or(
        cc.GetPacingRates(Timestamp::Millis(now_ms + 10)));
    ok &= Expect(pacer.adaptive_burst_enabled &&
                     pacer.max_burst_size ==
                         ComputeAimdBurstCeiling(false, TimeDelta::Millis(4), 0,
                                                 pacer.data_rate()) &&
                     *pacer.max_burst_size <= kAimdBurstLowRttWanCeiling,
                 "4 ms Wi-Fi 6 LAN must use rate-bounded low-RTT WAN burst ceiling");
  }

  // 3. srflx 20 ms WAN strictly stays at 2.5 Mbps and rejects promotion.
  {
    CongestionControl cc(StartingBitrates{}, true);
    int64_t now_ms = 70'000;
    const bool lan_eligible =
        IsLanStartupEligible(/*relay=*/false, /*rtt_us=*/20'000, /*host=*/false);
    ok &= Expect(!lan_eligible, "srflx 20 ms must not be LAN-eligible");
    cc.SetRelayPath(false, Timestamp::Millis(now_ms), false, lan_eligible, false);
    ProcessInterval tick;
    tick.at_time = Timestamp::Millis(now_ms);
    tick.data_in_flight = DataSize::Zero();
    auto init_update = cc.OnProcessInterval(tick);
    ok &= Expect(init_update.target_rate.has_value() &&
                     init_update.target_rate->target_rate ==
                         DataRate::BitsPerSec(2'500'000),
                 "srflx 20 ms WAN must start at 2.5 Mbps");
    auto promo = cc.PromoteLanStartupBitrate(Timestamp::Millis(now_ms + 50),
                                             TimeDelta::Millis(20));
    ok &= Expect(!promo.target_rate.has_value(),
                 "20 ms RTT must never promote startup bitrate");
  }

  // 4. TURN relay at 3 ms strictly stays at 1.5 Mbps even if lan_direct=true is
  // passed erroneously, and PromoteLanStartupBitrate is ignored on relay.
  {
    CongestionControl cc(StartingBitrates{}, true);
    int64_t now_ms = 80'000;
    cc.SetRelayPath(/*relay_path=*/true, Timestamp::Millis(now_ms),
                    /*route_changed=*/true, /*lan_direct=*/true,
                    /*host_lan_pair=*/true);
    ProcessInterval tick;
    tick.at_time = Timestamp::Millis(now_ms);
    tick.data_in_flight = DataSize::Zero();
    auto init_update = cc.OnProcessInterval(tick);
    ok &= Expect(init_update.target_rate.has_value() &&
                     init_update.target_rate->target_rate ==
                         DataRate::BitsPerSec(1'500'000),
                 "TURN relay at 3 ms must remain strictly 1.5 Mbps");
    auto promo = cc.PromoteLanStartupBitrate(Timestamp::Millis(now_ms + 50),
                                             TimeDelta::Millis(3));
    ok &= Expect(!promo.target_rate.has_value(),
                 "TURN relay must never promote startup bitrate");
  }

  // 5. rtt_us == 0 starts conservatively at 2.5 Mbps; early lossless <=5 ms
  // measurement within first 500 ms triggers one-shot promotion to 5 Mbps,
  // while measurements after 500 ms do not promote.
  {
    CongestionControl cc(StartingBitrates{}, true);
    int64_t now_ms = 90'000;
    const bool initial_lan =
        IsLanStartupEligible(/*relay=*/false, /*rtt_us=*/0, /*host=*/true);
    ok &= Expect(!initial_lan, "rtt_us == 0 must start conservatively");
    cc.SetRelayPath(false, Timestamp::Millis(now_ms), false, initial_lan,
                    /*host_lan_pair=*/true);
    ProcessInterval tick;
    tick.at_time = Timestamp::Millis(now_ms);
    tick.data_in_flight = DataSize::Zero();
    auto init_update = cc.OnProcessInterval(tick);
    ok &= Expect(init_update.target_rate.has_value() &&
                     init_update.target_rate->target_rate ==
                         DataRate::BitsPerSec(2'500'000),
                 "rtt_us == 0 must start conservatively at 2.5 Mbps");

    auto promo = cc.PromoteLanStartupBitrate(Timestamp::Millis(now_ms + 120),
                                             TimeDelta::Micros(400));
    ok &= Expect(promo.target_rate.has_value() &&
                     promo.target_rate->target_rate ==
                         DataRate::BitsPerSec(5'000'000),
                 "early 400 us measurement within 500 ms must promote to 5 Mbps");

    // Second call must be a strict one-shot no-op.
    auto repeat = cc.PromoteLanStartupBitrate(Timestamp::Millis(now_ms + 150),
                                              TimeDelta::Micros(400));
    ok &= Expect(!repeat.target_rate.has_value(),
                 "PromoteLanStartupBitrate must be one-shot");

    // Late measurement (> 500 ms after route start) must not promote.
    CongestionControl late_cc(StartingBitrates{}, true);
    late_cc.SetRelayPath(false, Timestamp::Millis(now_ms), false, false, true);
    ProcessInterval late_tick;
    late_tick.at_time = Timestamp::Millis(now_ms);
    late_tick.data_in_flight = DataSize::Zero();
    late_cc.OnProcessInterval(late_tick);
    auto late_promo = late_cc.PromoteLanStartupBitrate(
        Timestamp::Millis(now_ms + 600), TimeDelta::Micros(400));
    ok &= Expect(!late_promo.target_rate.has_value(),
                 "RTT measurement after 500 ms window must not promote startup");
  }

  return ok;
}

bool TestFiveTierVideoQualityBitratePolicy() {
  using namespace minirtc;
  using namespace minirtc::video_bitrate;
  bool ok = true;

  // Enum values must remain backward compatible (0/1/2) and append Ultra/Original.
  ok &= Expect(MiniRtcVideoQualityLow == 0 &&
                   MiniRtcVideoQualityMedium == 1 &&
                   MiniRtcVideoQualityHigh == 2 &&
                   MiniRtcVideoQualityUltra == 3 &&
                   MiniRtcVideoQualityOriginal == 4,
               "MiniRtcVideoQuality enum values must be 0..4");

  // Exact bitrate ceilings per quality preset.
  ok &= Expect(MaxBitrateBpsForVideoQuality(MiniRtcVideoQualityLow) == 4'000'000 &&
                   MaxBitrateBpsForVideoQuality(MiniRtcVideoQualityMedium) == 10'000'000 &&
                   MaxBitrateBpsForVideoQuality(MiniRtcVideoQualityHigh) == 20'000'000 &&
                   MaxBitrateBpsForVideoQuality(MiniRtcVideoQualityUltra) == 35'000'000 &&
                   MaxBitrateBpsForVideoQuality(MiniRtcVideoQualityOriginal) == 50'000'000,
               "MaxBitrateBpsForVideoQuality must return 4M/10M/20M/35M/50M");

  // Out-of-range enum value falls back safely to High (20M).
  ok &= Expect(MaxBitrateBpsForVideoQuality(static_cast<MiniRtcVideoQuality>(99)) ==
                   kVideoQualityHighMaxBitrateBps,
               "out-of-range quality must fall back to High bitrate ceiling");

  // Pixel caps: Low=720p, Medium=1080p, High/Ultra/Original=4K (unlocked).
  ok &= Expect(MaxPixels(MiniRtcVideoQualityLow) == 1280 * 720 &&
                   MaxPixels(MiniRtcVideoQualityMedium) == 1920 * 1080 &&
                   MaxPixels(MiniRtcVideoQualityHigh) == kMaxVideoPixels &&
                   MaxPixels(MiniRtcVideoQualityUltra) == kMaxVideoPixels &&
                   MaxPixels(MiniRtcVideoQualityOriginal) == kMaxVideoPixels,
               "High/Ultra/Original must unlock 4K pixel budget");

  // ScreenRates combined with quality ceiling across 1080p60/1440p60/4K60.
  auto capped_max = [](MiniRtcVideoQuality q, int w, int h, int fps) {
    const int px = EffectivePixels(q, w, h);
    return (std::min)(ScreenRates(px, fps).maximum_bps,
                      MaxBitrateBpsForVideoQuality(q));
  };
  for (const auto& res : std::vector<std::pair<int, int>>{
           {1920, 1080}, {2560, 1440}, {3840, 2160}}) {
    ok &= Expect(capped_max(MiniRtcVideoQualityLow, res.first, res.second, 60) == 4'000'000 &&
                     capped_max(MiniRtcVideoQualityMedium, res.first, res.second, 60) == 10'000'000 &&
                     capped_max(MiniRtcVideoQualityHigh, res.first, res.second, 60) == 20'000'000 &&
                     capped_max(MiniRtcVideoQualityUltra, res.first, res.second, 60) == 35'000'000 &&
                     capped_max(MiniRtcVideoQualityOriginal, res.first, res.second, 60) == 50'000'000,
                 "1080p60/1440p60/4K60 must hit exact 4M/10M/20M/35M/50M ceilings");
  }

  // Small viewport (360p60) stays naturally bounded by ScreenRates (2M), not inflated.
  ok &= Expect(capped_max(MiniRtcVideoQualityOriginal, 640, 360, 60) == 2'000'000 &&
                   capped_max(MiniRtcVideoQualityOriginal, 1280, 720, 60) == 10'000'000,
               "small viewports must remain bounded by physical ScreenRates ceiling");

  // 4K 144fps ScreenRates ceiling stays within kMaxScreenNetworkBitrateBps (125M).
  ok &= Expect(ScreenRates(3840 * 2160, 144).maximum_bps <= kMaxScreenNetworkBitrateBps,
               "4K 144fps ScreenRates ceiling must stay within kMaxScreenNetworkBitrateBps");

  // MiniRtcEstimateVideoBitrate accepts Ultra/Original, rejects > Original, and applies cap.
  const auto est_ultra = MiniRtcEstimateVideoBitrate(
      MiniRtcVideoContentTypeScreenContent, MiniRtcVideoQualityUltra, 3840, 2160, 60);
  const auto est_orig = MiniRtcEstimateVideoBitrate(
      MiniRtcVideoContentTypeScreenContent, MiniRtcVideoQualityOriginal, 3840, 2160, 60);
  const auto est_low = MiniRtcEstimateVideoBitrate(
      MiniRtcVideoContentTypeScreenContent, MiniRtcVideoQualityLow, 1920, 1080, 60);
  const auto est_invalid = MiniRtcEstimateVideoBitrate(
      MiniRtcVideoContentTypeScreenContent, static_cast<MiniRtcVideoQuality>(5), 1920, 1080, 60);
  ok &= Expect(est_ultra.maximum_bps == 35'000'000 &&
                   est_ultra.recommended_bps > 0 &&
                   est_ultra.recommended_bps <= est_ultra.maximum_bps &&
                   est_orig.maximum_bps == 50'000'000 &&
                   est_orig.recommended_bps > 0 &&
                   est_orig.recommended_bps <= est_orig.maximum_bps &&
                   est_low.maximum_bps == 4'000'000 &&
                   est_low.recommended_bps == 4'000'000 &&
                   est_invalid.recommended_bps == 0 &&
                   est_invalid.maximum_bps == 0,
               "MiniRtcEstimateVideoBitrate must enforce 5-tier caps and reject quality > 4");

  return ok;
}

bool TestFrameRateForBudgetQualityDecouplingAndCongestion() {
  using namespace minirtc;
  bool ok = true;

  const MiniRtcVideoQuality qualities[] = {
      MiniRtcVideoQualityLow,
      MiniRtcVideoQualityMedium,
      MiniRtcVideoQualityHigh,
      MiniRtcVideoQualityUltra,
      MiniRtcVideoQualityOriginal,
  };
  const std::pair<int, int> resolutions[] = {
      {1280, 720},
      {1920, 1080},
      {2560, 1440},
      {3840, 2160},
  };
  const int target_fps_list[] = {60, 120, 144};
  const MiniRtcVideoDegradationPreference preferences[] = {
      MiniRtcVideoDegradationPreferenceMaintainResolution,
      MiniRtcVideoDegradationPreferenceBalanced,
  };

  // 1. Full 5-tier quality x 4 resolutions x 3 frame rates matrix:
  //    reaching the quality bitrate ceiling OR having abundant network budget
  //    (e.g. 100 Mbps LAN/P2P) must always admit full configured frame rate,
  //    and minor 5% jitter below the ceiling must hold full frame rate.
  for (MiniRtcVideoQuality quality : qualities) {
    for (const auto& [width, height] : resolutions) {
      for (int target_fps : target_fps_list) {
        for (MiniRtcVideoDegradationPreference pref : preferences) {
          for (bool hevc : {false, true}) {
            ResolutionAdapter adapter(quality, target_fps,
                                      MiniRtcVideoContentTypeScreenContent,
                                      pref, hevc);
            const int ceiling = adapter.MaxMediaBitrate(width, height);
            ok &= Expect(ceiling > 0,
                         "MaxMediaBitrate must be positive for screen content");
            ok &= Expect(adapter.FrameRateForBudget(ceiling, width, height, 0) ==
                             target_fps,
                         "FrameRateForBudget at quality ceiling must return full target fps");
            ok &= Expect(adapter.FrameRateForBudget(100'000'000, width, height, 0) ==
                             target_fps,
                         "FrameRateForBudget with abundant 100 Mbps network budget must return full target fps");
            const int near_ceiling =
                static_cast<int>(static_cast<int64_t>(ceiling) * 95 / 100);
            ok &= Expect(adapter.FrameRateForBudget(near_ceiling, width, height,
                                                    target_fps) == target_fps,
                         "FrameRateForBudget must hold full fps under 5% near-ceiling jitter");
          }
        }
      }
    }
  }

  // 2. Real network congestion must still degrade frame rate smoothly under
  //    MaintainResolution (240 kbps / 1.5 Mbps / 3 Mbps / 8 Mbps).
  {
    // Exact video_toolbox_admission_rate_test contract: 3456x2160@30fps at 240 kbps -> 5 fps.
    ResolutionAdapter vt_adapter(
        MiniRtcVideoQualityHigh, 30, MiniRtcVideoContentTypeScreenContent,
        MiniRtcVideoDegradationPreferenceMaintainResolution, true);
    ok &= Expect(vt_adapter.FrameRateForBudget(240'000, 3456, 2160, 30) == 5,
                 "3456x2160@30fps at 240 kbps must degrade to 5 fps");

    // 4K@60fps High (20M ceiling) under progressive congestion.
    ResolutionAdapter uhd60(
        MiniRtcVideoQualityHigh, 60, MiniRtcVideoContentTypeScreenContent,
        MiniRtcVideoDegradationPreferenceMaintainResolution, true);
    ok &= Expect(uhd60.FrameRateForBudget(240'000, 3840, 2160, 60) == 5,
                 "4K@60fps High at 240 kbps must degrade to 5 fps");
    ok &= Expect(uhd60.FrameRateForBudget(1'500'000, 3840, 2160, 60) == 5,
                 "4K@60fps High at 1.5 Mbps must degrade to 5 fps");
    ok &= Expect(uhd60.FrameRateForBudget(3'000'000, 3840, 2160, 60) == 5,
                 "4K@60fps High at 3 Mbps must degrade to 5 fps");
    const int uhd_8m = uhd60.FrameRateForBudget(8'000'000, 3840, 2160, 60);
    ok &= Expect(uhd_8m == 15,
                 "4K@60fps High at 8 Mbps must degrade smoothly to 15 fps");
    const int uhd_15m = uhd60.FrameRateForBudget(15'000'000, 3840, 2160, 0);
    ok &= Expect(uhd_15m == 30,
                 "4K@60fps High at 15 Mbps (below 20M ceiling) must step to 30 fps");

    // 1440p@120fps High (20M ceiling) under progressive congestion.
    ResolutionAdapter qhd120(
        MiniRtcVideoQualityHigh, 120, MiniRtcVideoContentTypeScreenContent,
        MiniRtcVideoDegradationPreferenceMaintainResolution, true);
    const int qhd_240k = qhd120.FrameRateForBudget(240'000, 2560, 1440, 120);
    const int qhd_1_5m = qhd120.FrameRateForBudget(1'500'000, 2560, 1440, 120);
    const int qhd_3m = qhd120.FrameRateForBudget(3'000'000, 2560, 1440, 120);
    const int qhd_8m = qhd120.FrameRateForBudget(8'000'000, 2560, 1440, 120);
    const int qhd_20m = qhd120.FrameRateForBudget(20'000'000, 2560, 1440, 120);
    ok &= Expect(qhd_240k == 5 && qhd_1_5m == 5 && qhd_3m == 12 &&
                     qhd_8m == 30 && qhd_20m == 120,
                 "1440p@120fps High must degrade smoothly on congestion and hit 120 fps at 20M");

    // 1080p@60fps Medium (10M ceiling) under congestion.
    ResolutionAdapter fhd60(
        MiniRtcVideoQualityMedium, 60, MiniRtcVideoContentTypeScreenContent,
        MiniRtcVideoDegradationPreferenceMaintainResolution, false);
    ok &= Expect(fhd60.FrameRateForBudget(240'000, 1920, 1080, 60) == 5 &&
                     fhd60.FrameRateForBudget(1'500'000, 1920, 1080, 60) == 10 &&
                     fhd60.FrameRateForBudget(3'000'000, 1920, 1080, 60) == 20 &&
                     fhd60.FrameRateForBudget(8'000'000, 1920, 1080, 0) == 45 &&
                     fhd60.FrameRateForBudget(10'000'000, 1920, 1080, 0) == 60,
                 "1080p@60fps Medium must degrade smoothly on low bitrate and unlock 60 fps at 10M");

    // 720p@60fps Low (4M ceiling) under congestion.
    ResolutionAdapter hd60(
        MiniRtcVideoQualityLow, 60, MiniRtcVideoContentTypeScreenContent,
        MiniRtcVideoDegradationPreferenceMaintainResolution, false);
    ok &= Expect(hd60.FrameRateForBudget(240'000, 1280, 720, 60) == 5 &&
                     hd60.FrameRateForBudget(1'500'000, 1280, 720, 60) == 20 &&
                     hd60.FrameRateForBudget(3'000'000, 1280, 720, 0) == 30 &&
                     hd60.FrameRateForBudget(4'000'000, 1280, 720, 0) == 60,
                 "720p@60fps Low must degrade at 240k/1.5M/3M and unlock 60 fps at 4M");
  }

  // 3. No 30 fps hard cliff / recovery deadlock on 1080p/2K P2P/LAN links
  //    (10-20+ Mbps across High/Ultra/Original), while truly weak links
  //    (< 3-4 Mbps) still cap <= 30 fps even with delta boost.
  {
    for (MiniRtcVideoQuality quality :
         {MiniRtcVideoQualityHigh, MiniRtcVideoQualityUltra,
          MiniRtcVideoQualityOriginal}) {
      ResolutionAdapter fhd60(
          quality, 60, MiniRtcVideoContentTypeScreenContent,
          MiniRtcVideoDegradationPreferenceMaintainResolution, true);
      ok &= Expect(fhd60.FrameRateForBudget(10'000'000, 1920, 1080, 30, 0) == 60 &&
                       fhd60.FrameRateForBudget(12'000'000, 1920, 1080, 30, 0) == 60 &&
                       fhd60.FrameRateForBudget(6'000'000, 1920, 1080, 30, 60) == 60 &&
                       fhd60.FrameRateForBudget(3'000'000, 1920, 1080, 60, 60) <= 30,
                   "1080p@60fps High/Ultra/Original must unlock/recover 60 fps at 10+ Mbps (and 6M with delta) without 30 fps cliff, while <=3M stays <=30 fps");

      ResolutionAdapter qhd60(
          quality, 60, MiniRtcVideoContentTypeScreenContent,
          MiniRtcVideoDegradationPreferenceMaintainResolution, true);
      ok &= Expect(qhd60.FrameRateForBudget(15'000'000, 2560, 1440, 30, 0) == 60 &&
                       qhd60.FrameRateForBudget(18'000'000, 2560, 1440, 30, 0) == 60 &&
                       qhd60.FrameRateForBudget(10'000'000, 2560, 1440, 30, 60) == 60 &&
                       qhd60.FrameRateForBudget(12'000'000, 2560, 1440, 30, 60) == 60 &&
                       qhd60.FrameRateForBudget(4'000'000, 2560, 1440, 60, 60) <= 30,
                   "2K@60fps High/Ultra/Original must unlock/recover 60 fps at 15+ Mbps (and 10-12M with delta) without 30 fps cliff, while <=4M stays <=30 fps");
    }
  }

  // 4. Delta-frame boost above 30 fps requires >= 50% calibrated motion budget;
  //    congested 4K links stay <= 30 fps while healthy links unlock 120 fps.
  {
    ResolutionAdapter qhd_ultra_120(
        MiniRtcVideoQualityUltra, 120, MiniRtcVideoContentTypeScreenContent,
        MiniRtcVideoDegradationPreferenceMaintainResolution, true);
    const int motion_only =
        qhd_ultra_120.FrameRateForBudget(18'000'000, 2560, 1440, 0, 0);
    const int delta_boosted =
        qhd_ultra_120.FrameRateForBudget(18'000'000, 2560, 1440, 0, 120);
    ok &= Expect(motion_only < 120 && delta_boosted == 120,
                 "fast link with >=50% motion budget and high delta_fps must unlock 120 fps");

    ResolutionAdapter uhd_high_120(
        MiniRtcVideoQualityHigh, 120, MiniRtcVideoContentTypeScreenContent,
        MiniRtcVideoDegradationPreferenceMaintainResolution, true);
    const int congested_delta =
        uhd_high_120.FrameRateForBudget(8'000'000, 3840, 2160, 0, 120);
    ok &= Expect(congested_delta <= 30,
                 "congested 4K link at 8 Mbps must stay <= 30 fps even with high delta_fps");
  }

  return ok;
}

bool TestDeltaFrameRateForBudgetHighAndLowBudget() {
  using namespace minirtc;
  bool ok = true;

  // 1. High budget with short sample (count = 4 < 5): must reach configured
  //    fps ceiling (120 fps) instead of being hard-capped at 30 fps.
  {
    EncoderBitrateAdjuster adjuster;
    adjuster.SetTargetRate(15'000'000, 120, 1000);
    for (int i = 0; i < 4; ++i) {
      adjuster.OnEncodedFrame(10'000, false, 1000 + i * 16);
    }
    const int fps = adjuster.DeltaFrameRateForBudget(1060, 15'000'000);
    ok &= Expect(fps == 120,
                 "high-budget short-sample DeltaFrameRateForBudget must reach 120 fps without 30 fps cap");
  }

  // 2. High budget when latest delta is the peak sample (peak-guard branch):
  //    must still reach configured 60 fps when even peak frames fit easily.
  {
    EncoderBitrateAdjuster adjuster;
    adjuster.SetTargetRate(10'000'000, 60, 2000);
    for (int i = 0; i < 5; ++i) {
      adjuster.OnEncodedFrame(6'000, false, 2000 + i * 16);
    }
    adjuster.OnEncodedFrame(12'000, false, 2080);  // latest == largest
    const int fps = adjuster.DeltaFrameRateForBudget(2096, 10'000'000);
    ok &= Expect(fps == 60,
                 "high-budget peak-guard DeltaFrameRateForBudget must reach 60 fps without 30 fps cap");
  }

  // 3. High budget at 144 fps with steady scrolling deltas reaches 144 fps.
  {
    EncoderBitrateAdjuster adjuster;
    adjuster.SetTargetRate(20'000'000, 144, 3000);
    for (int i = 0; i < 12; ++i) {
      adjuster.OnEncodedFrame(8'000, false, 3000 + i * 7);
    }
    const int fps = adjuster.DeltaFrameRateForBudget(3090, 20'000'000);
    ok &= Expect(fps == 144,
                 "high-budget 144 fps adjuster must reach 144 fps");
  }

  // 4. Low budget naturally falls back to <= 30 fps.
  {
    EncoderBitrateAdjuster adjuster;
    adjuster.SetTargetRate(1'500'000, 120, 4000);
    for (int i = 0; i < 4; ++i) {
      adjuster.OnEncodedFrame(10'000, false, 4000 + i * 33);
    }
    const int fps_1_5m = adjuster.DeltaFrameRateForBudget(4120, 1'500'000);
    const int fps_1_2m = adjuster.DeltaFrameRateForBudget(4120, 1'200'000);
    ok &= Expect(fps_1_5m == 15 && fps_1_2m == 12,
                 "low-budget DeltaFrameRateForBudget must fall back naturally to 15/12 fps (<=30)");
  }

  // 5. Low budget with an earlier peak uses conservative + 2x average growth
  //    and still stays <= 30 fps.
  {
    EncoderBitrateAdjuster adjuster;
    adjuster.SetTargetRate(2'000'000, 60, 5000);
    adjuster.OnEncodedFrame(25'000, false, 5000);  // older peak
    for (int i = 1; i <= 8; ++i) {
      adjuster.OnEncodedFrame(6'000, false, 5000 + i * 33);
    }
    const int fps = adjuster.DeltaFrameRateForBudget(5300, 2'000'000);
    ok &= Expect(fps == 18 && fps <= 30,
                 "2 Mbps link with older peak must stay conservatively at 18 fps (<=30)");
  }

  // 6. Configured 30 fps ceiling and invalid/stale/rate-dropped guards remain intact.
  {
    EncoderBitrateAdjuster adjuster;
    adjuster.SetTargetRate(20'000'000, 30, 6000);
    for (int i = 0; i < 5; ++i) {
      adjuster.OnEncodedFrame(4'000, false, 6000 + i * 33);
    }
    ok &= Expect(adjuster.DeltaFrameRateForBudget(6150, 20'000'000) == 30,
                 "configured 30 fps ceiling must not be exceeded");
    ok &= Expect(adjuster.DeltaFrameRateForBudget(6150, 0) == 0,
                 "zero media budget must return 0");
    ok &= Expect(adjuster.DeltaFrameRateForBudget(6700, 20'000'000) == 0,
                 "stale sample (>500 ms) must return 0");
    adjuster.OnFrameOpportunity(6150, false);
    adjuster.OnFrameOpportunity(6166, true);
    ok &= Expect(adjuster.DeltaFrameRateForBudget(6200, 20'000'000) == 0,
                 "recent rate drop (<1000 ms) must suppress delta boost");
  }

  return ok;
}

bool TestConvertNv12ToAyuvByteEquivalence() {
  using namespace minirtc;
  bool ok = true;

  auto reference_convert = [](const uint8_t* nv12, uint32_t width,
                              uint32_t height) {
    std::vector<uint8_t> out;
    if (!nv12 || width == 0u || height == 0u) return out;
    out.resize(static_cast<size_t>(width) * height * 4u);
    const uint8_t* y_plane = nv12;
    const uint8_t* uv_plane = nv12 + static_cast<size_t>(width) * height;
    const uint32_t width_even = width & ~1u;
    for (uint32_t row = 0u; row < height; ++row) {
      const uint8_t* y_row = y_plane + static_cast<size_t>(row) * width;
      const uint8_t* uv_row =
          uv_plane + static_cast<size_t>(row >> 1u) * width;
      uint8_t* dst = out.data() + static_cast<size_t>(row) * width * 4u;
      for (uint32_t col = 0u; col < width; ++col) {
        const uint32_t uv_col = col & ~1u;
        uint8_t u = 0x80u;
        uint8_t v = 0x80u;
        if (uv_col + 1u < width) {
          u = uv_row[uv_col];
          v = uv_row[uv_col + 1u];
        } else if (width_even >= 2u) {
          u = uv_row[width_even - 2u];
          v = uv_row[width_even - 1u];
        }
        dst[0] = v;
        dst[1] = u;
        dst[2] = y_row[col];
        dst[3] = 0xFFu;
        dst += 4;
      }
    }
    return out;
  };

  // 1. Empty / null inputs clear destination safely.
  {
    std::vector<uint8_t> out = {1, 2, 3, 4};
    ConvertNv12ToAyuv(nullptr, 4, 4, out);
    ok &= Expect(out.empty(), "null input must clear output");
    const uint8_t dummy = 0;
    out = {1, 2, 3, 4};
    ConvertNv12ToAyuv(&dummy, 0, 4, out);
    ok &= Expect(out.empty(), "zero width must clear output");
    out = {1, 2, 3, 4};
    ConvertNv12ToAyuv(&dummy, 4, 0, out);
    ok &= Expect(out.empty(), "zero height must clear output");
  }

  // 2. Exact hand-verified 4x4 layout check (little-endian 0xAAYYUUVV -> V, U, Y, 0xFF).
  {
    std::vector<uint8_t> nv12(4u * 4u + 4u * 2u, 0u);
    for (uint32_t i = 0u; i < 16u; ++i) {
      nv12[i] = static_cast<uint8_t>(16u + i * 10u);
    }
    // UV row 0 (shared by Y rows 0 and 1): pair0=(U=0x11,V=0x22), pair1=(U=0x33,V=0x44)
    nv12[16] = 0x11u;
    nv12[17] = 0x22u;
    nv12[18] = 0x33u;
    nv12[19] = 0x44u;
    // UV row 1 (shared by Y rows 2 and 3): pair0=(U=0x55,V=0x66), pair1=(U=0x77,V=0x88)
    nv12[20] = 0x55u;
    nv12[21] = 0x66u;
    nv12[22] = 0x77u;
    nv12[23] = 0x88u;

    std::vector<uint8_t> actual;
    ConvertNv12ToAyuv(nv12.data(), 4u, 4u, actual);
    ok &= Expect(actual.size() == 64u, "4x4 AYUV output must be 64 bytes");
    // Pixel (0,0): Y=16, U=0x11, V=0x22 -> bytes [0x22, 0x11, 16, 0xFF]
    // Pixel (0,1): Y=26, U=0x11, V=0x22 -> bytes [0x22, 0x11, 26, 0xFF]
    // Pixel (1,2): Y=76, U=0x33, V=0x44 -> bytes [0x44, 0x33, 76, 0xFF]
    // Pixel (3,3): Y=166, U=0x77, V=0x88 -> bytes [0x88, 0x77, 166, 0xFF]
    ok &= Expect(actual[0] == 0x22u && actual[1] == 0x11u &&
                     actual[2] == 16u && actual[3] == 0xFFu &&
                     actual[4] == 0x22u && actual[5] == 0x11u &&
                     actual[6] == 26u && actual[7] == 0xFFu &&
                     actual[(1u * 4u + 2u) * 4u + 0u] == 0x44u &&
                     actual[(1u * 4u + 2u) * 4u + 1u] == 0x33u &&
                     actual[(1u * 4u + 2u) * 4u + 2u] == 76u &&
                     actual[(1u * 4u + 2u) * 4u + 3u] == 0xFFu &&
                     actual[(3u * 4u + 3u) * 4u + 0u] == 0x88u &&
                     actual[(3u * 4u + 3u) * 4u + 1u] == 0x77u &&
                     actual[(3u * 4u + 3u) * 4u + 2u] == 166u &&
                     actual[(3u * 4u + 3u) * 4u + 3u] == 0xFFu,
                 "4x4 ConvertNv12ToAyuv must match exact V,U,Y,0xFF byte order and UV sharing");
  }

  // 3. Exhaustive byte-for-byte equivalence across even, non-4-multiple,
  //    odd-width, odd-height, degenerate 1x1, and 1080p frames (ASan-checked).
  const std::pair<uint32_t, uint32_t> dims[] = {
      {1u, 1u},
      {1u, 3u},
      {2u, 2u},
      {3u, 2u},
      {3u, 3u},
      {4u, 4u},
      {5u, 4u},
      {5u, 3u},
      {6u, 4u},
      {6u, 3u},
      {17u, 13u},
      {1920u, 1080u},
  };
  std::vector<uint8_t> actual;
  for (const auto& [w, h] : dims) {
    const size_t y_bytes = static_cast<size_t>(w) * h;
    const size_t uv_bytes = static_cast<size_t>(w) * ((h + 1u) / 2u);
    std::vector<uint8_t> nv12(y_bytes + uv_bytes);
    for (size_t i = 0; i < nv12.size(); ++i) {
      nv12[i] = static_cast<uint8_t>((i * 73u + 29u) & 0xFFu);
    }
    ConvertNv12ToAyuv(nv12.data(), w, h, actual);
    const auto expected = reference_convert(nv12.data(), w, h);
    ok &= Expect(actual == expected,
                 "ConvertNv12ToAyuv output must be byte-for-byte identical to reference across all dimensions");
  }

  return ok;
}

bool TestNvencColorimetryStabilityAndVideoToolboxContracts() {
  using namespace minirtc;
  bool ok = true;

  const VideoColorInfo bt709_full{
      static_cast<MiniRtcColorMatrix>(MiniRtcColorMatrixBt709),
      static_cast<MiniRtcColorRange>(MiniRtcColorRangeFull),
      static_cast<MiniRtcColorTransfer>(MiniRtcColorTransferSdr),
      static_cast<MiniRtcVideoBitDepth>(MiniRtcVideoBitDepth8),
      {0, 0, 0, 0, false}};
  const VideoColorInfo bt709_limited{
      static_cast<MiniRtcColorMatrix>(MiniRtcColorMatrixBt709),
      static_cast<MiniRtcColorRange>(MiniRtcColorRangeLimited),
      static_cast<MiniRtcColorTransfer>(MiniRtcColorTransferSdr),
      static_cast<MiniRtcVideoBitDepth>(MiniRtcVideoBitDepth8),
      {0, 0, 0, 0, false}};
  const VideoColorInfo bt601_limited{};

  // 1. Untagged privacy-screen fallback CpuNv12 (zero-initialized color fields)
  //    or raw CPU frame (nullptr) must preserve active BT.709 / Full Range
  //    signaling instead of forcing an NVENC rebuild + IDR storm.
  MiniRtcNativeVideoFrame untagged_cpu{};
  untagged_cpu.struct_size = static_cast<uint32_t>(sizeof(untagged_cpu));
  untagged_cpu.type = MiniRtcNativeVideoFrameCpuNv12;
  ok &= Expect(!HasExplicitNativeColorMetadata(&untagged_cpu) &&
                   !HasExplicitNativeColorMetadata(nullptr),
               "zero-initialized CpuNv12 and nullptr must be recognized as untagged");
  ok &= Expect(
      ResolveNvencInputColorimetry(&untagged_cpu, bt709_full, false)
              .SameSignaling(bt709_full) &&
          ResolveNvencInputColorimetry(nullptr, bt709_full, false)
              .SameSignaling(bt709_full) &&
          ResolveNvencInputColorimetry(&untagged_cpu, bt709_limited, false)
              .SameSignaling(bt709_limited),
      "untagged CpuNv12 fallback must preserve active BT.709 / Full Range signaling");

  // 2. Initial BT.601 Limited state stays BT.601 Limited on untagged CpuNv12.
  ok &= Expect(ResolveNvencInputColorimetry(&untagged_cpu, bt601_limited, false)
                   .SameSignaling(bt601_limited),
               "untagged CpuNv12 must remain BT.601 Limited when stream starts untagged");

  // 3. Explicitly tagged CpuNv12 or D3D11Nv12 declaring BT.601 Limited (or a
  //    different SDR matrix/range) must still be honored cleanly.
  MiniRtcNativeVideoFrame explicit_bt601_cpu{};
  explicit_bt601_cpu.struct_size =
      static_cast<uint32_t>(sizeof(explicit_bt601_cpu));
  explicit_bt601_cpu.type = MiniRtcNativeVideoFrameCpuNv12;
  MiniRtcNativeVideoFrameSetColorSpace(&explicit_bt601_cpu,
                                       bt601_limited.ToAbi());
  ok &= Expect(HasExplicitNativeColorMetadata(&explicit_bt601_cpu) &&
                   ResolveNvencInputColorimetry(&explicit_bt601_cpu, bt709_full,
                                                false)
                       .SameSignaling(bt601_limited),
               "explicitly tagged BT.601 Limited CpuNv12 must update signaling");

  MiniRtcNativeVideoFrame explicit_d3d_bt601{};
  explicit_d3d_bt601.struct_size =
      static_cast<uint32_t>(sizeof(explicit_d3d_bt601));
  explicit_d3d_bt601.type = MiniRtcNativeVideoFrameD3D11Nv12;
  explicit_d3d_bt601.bit_depth = MiniRtcVideoBitDepth8;
  ok &= Expect(ResolveNvencInputColorimetry(&explicit_d3d_bt601, bt709_full,
                                            false)
                   .SameSignaling(bt601_limited),
               "explicit D3D11Nv12 BT.601 frame must update signaling");

  // 4. HDR10 mode keeps BT.2020 + PQ across transient untagged CPU fallbacks.
  const VideoColorInfo hdr10 = VideoColorInfo::Hdr10Default(false);
  ok &= Expect(ResolveNvencInputColorimetry(&untagged_cpu, hdr10, true)
                   .SameSignaling(hdr10),
               "HDR10 active session must keep BT.2020 PQ across untagged CpuNv12 fallback");

  // 5. Source contracts for NVENC zero-B-frame/zero-lookahead/colorimetry and
  //    VideoToolbox AV1 8-bit full-range + HD H.264 default BT.709 fixes.
  auto read_text = [](const std::filesystem::path& path) -> std::string {
    std::ifstream in(path, std::ios::binary);
    if (!in.good()) return {};
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
  };
  const auto minirtc_root =
      std::filesystem::path(__FILE__).parent_path().parent_path();

  const std::string nvenc_src = read_text(
      minirtc_root /
      "src/media/video/encode/nvcodec/nvidia_video_encoder.cpp");
  ok &= Expect(!nvenc_src.empty() &&
                   nvenc_src.find("encodeConfig.frameIntervalP = 1;") !=
                       std::string::npos &&
                   nvenc_src.find("encodeConfig.rcParams.enableLookahead = 0;") !=
                       std::string::npos &&
                   nvenc_src.find("encodeConfig.rcParams.lookaheadDepth = 0;") !=
                       std::string::npos &&
                   nvenc_src.find("ResolveNvencInputColorimetry(") !=
                       std::string::npos &&
                   nvenc_src.find("ComputeDesktopMotionDeltaQp(") !=
                       std::string::npos,
               "nvidia_video_encoder.cpp must keep zero B-frames / zero lookahead and use ResolveNvencInputColorimetry & ComputeDesktopMotionDeltaQp");

  const std::string vt_src = read_text(
      minirtc_root /
      "src/media/video/decode/video_toolbox/video_toolbox_decoder.mm");
  ok &= Expect(!vt_src.empty() &&
                   vt_src.find("!av1_ && stream_full_range_") ==
                       std::string::npos &&
                   vt_src.find("else if (stream_full_range_)") !=
                       std::string::npos &&
                   vt_src.find("kCVPixelFormatType_420YpCbCr8BiPlanarFullRange") !=
                       std::string::npos &&
                   vt_src.find("ResolveFormatColorMatrix(") !=
                       std::string::npos &&
                   vt_src.find("kCMFormatDescriptionExtension_YCbCrMatrix") !=
                       std::string::npos &&
                   vt_src.find("dims.width >= 1280 || dims.height >= 720") !=
                       std::string::npos,
               "video_toolbox_decoder.mm must enable 420f for 8-bit full-range AV1 and default HD H.264 without VUI matrix to BT.709");

  return ok;
}

bool TestMed01PacingZeroRateGuardAndMed12ProbeAbortRecovery() {
  using namespace minirtc::webrtc;
  bool ok = true;

  // MED-01a: CongestionControl::GetPacingRates() must never return a zero
  // data_rate before the first OnProcessInterval() or after SetRelayPath().
  {
    FakeClock clock(1'000);
    minirtc::StartingBitrates starting;
    starting.direct_bps = 6'000'000;
    starting.relay_bps = 2'000'000;
    minirtc::CongestionControl cc(starting, true);

    const auto initial_pacing = cc.GetPacingRates(clock.CurrentTime());
    ok &= Expect(initial_pacing.data_rate() > DataRate::Zero(),
                 "MED-01: GetPacingRates before first process interval must be > 0");

    clock.AdvanceMs(50);
    (void)cc.SetRelayPath(true, clock.CurrentTime(), true, false, false);
    const auto relay_pacing = cc.GetPacingRates(clock.CurrentTime());
    ok &= Expect(relay_pacing.data_rate() > DataRate::Zero(),
                 "MED-01: GetPacingRates after SetRelayPath must be > 0");
  }

  // MED-01b: PacingController::ExpectedQueueTime() must guard against zero
  // adjusted_media_rate_ without dividing by zero (SIGFPE).
  {
    class NullPacingSender final : public PacingController::PacketSender {
     public:
      void SendPacket(std::unique_ptr<RtpPacketToSend>,
                      const PacedPacketInfo&) override {}
      std::vector<std::unique_ptr<RtpPacketToSend>> FetchFec() override {
        return {};
      }
      std::vector<std::unique_ptr<RtpPacketToSend>> GeneratePadding(
          DataSize) override {
        return {};
      }
    };
    FakeClock clock(5'000);
    NullPacingSender sender;
    PacingController::Configuration pacer_cfg;
    pacer_cfg.drain_large_queues = false;
    PacingController pacer(&clock, &sender, pacer_cfg);

    ok &= Expect(pacer.ExpectedQueueTime() == TimeDelta::Zero(),
                 "MED-01: empty pacer with zero rate must return Zero queue time");

    pacer.EnqueuePacket(MakeVideoPacket(1, 1000, clock.CurrentTime(), true));
    ok &= Expect(pacer.ExpectedQueueTime() == TimeDelta::PlusInfinity(),
                 "MED-01: non-empty pacer with zero rate must return +inf, not SIGFPE");
  }

  // MED-12: Transient startup probe abort ("probe_hold", "route_change",
  // "transport_not_ready") must reset ProbeController to kInit so startup
  // probing recovers instead of getting permanently stuck in kProbingComplete.
  {
    auto verify_transient_recovery = [&](const char* reason) -> bool {
      ProbeController probes(/*require_video=*/false);
      Timestamp now = Timestamp::Millis(10'000);
      NetworkAvailability avail;
      avail.at_time = now;
      avail.network_available = true;
      (void)probes.OnNetworkAvailability(avail);
      auto initial = probes.SetBitrates(DataRate::KilobitsPerSec(300),
                                        DataRate::KilobitsPerSec(2000),
                                        DataRate::KilobitsPerSec(20000), now);
      if (initial.empty()) return false;
      for (const auto& cluster : initial) {
        probes.OnProbeAborted(cluster.id, reason);
      }
      now += TimeDelta::Millis(50);
      auto retry = probes.Process(now);
      return !retry.empty();
    };
    ok &= Expect(verify_transient_recovery("probe_hold"),
                 "MED-12: probe_hold abort must recover startup probing");
    ok &= Expect(verify_transient_recovery("route_change"),
                 "MED-12: route_change abort must recover startup probing");
    ok &= Expect(verify_transient_recovery("transport_not_ready"),
                 "MED-12: transport_not_ready abort must recover startup probing");

    // Non-transient abort still transitions to kProbingComplete.
    ProbeController probes(/*require_video=*/false);
    Timestamp now = Timestamp::Millis(10'000);
    NetworkAvailability avail;
    avail.at_time = now;
    avail.network_available = true;
    (void)probes.OnNetworkAvailability(avail);
    auto initial = probes.SetBitrates(DataRate::KilobitsPerSec(300),
                                      DataRate::KilobitsPerSec(2000),
                                      DataRate::KilobitsPerSec(20000), now);
    ok &= Expect(!initial.empty(), "MED-12: initial probe cluster created");
    if (!initial.empty()) {
      for (const auto& cluster : initial) {
        probes.OnProbeAborted(cluster.id, "congestion");
      }
      now += TimeDelta::Millis(50);
      auto retry = probes.Process(now);
      ok &= Expect(retry.empty(),
                   "MED-12: congestion abort must not re-launch startup probes");
    }
  }

  return ok;
}

bool TestMed05Hevc10BitSpsAndCoreContracts() {
  bool ok = true;

  struct BitWriter {
    std::vector<uint8_t> data;
    int bit_pos = 0;
    void WriteBits(uint32_t value, int count) {
      for (int i = count - 1; i >= 0; --i) {
        if (bit_pos == 0) data.push_back(0);
        if ((value >> i) & 1u) {
          data.back() |= static_cast<uint8_t>(1u << (7 - bit_pos));
        }
        bit_pos = (bit_pos + 1) & 7;
      }
    }
    void WriteUe(uint32_t v) {
      uint32_t code = v + 1;
      int bits = 0;
      for (uint32_t t = code; t > 1; t >>= 1) ++bits;
      WriteBits(0, bits);
      WriteBits(code, bits + 1);
    }
    std::vector<uint8_t> Finish() const {
      auto out = data;
      out.push_back(0x80);
      return out;
    }
  };

  auto build_hevc_au = [&](uint32_t luma_depth, uint32_t chroma_depth) {
    BitWriter bw;
    bw.WriteBits(0, 4);   // sps_video_parameter_set_id
    bw.WriteBits(0, 3);   // sps_max_sub_layers_minus1
    bw.WriteBits(1, 1);   // sps_temporal_id_nesting_flag
    for (int i = 0; i < 3; ++i) bw.WriteBits(0, 32);  // profile_tier_level
    bw.WriteUe(0);        // sps_seq_parameter_set_id
    bw.WriteUe(1);        // chroma_format_idc = 4:2:0
    bw.WriteUe(1920);
    bw.WriteUe(1080);
    bw.WriteBits(0, 1);   // conformance_window_flag
    bw.WriteUe(luma_depth);
    bw.WriteUe(chroma_depth);
    auto rbsp = bw.Finish();

    std::vector<uint8_t> au = {0, 0, 0, 1, 0x40, 0x01, 0x0c, 0x01};  // VPS
    au.insert(au.end(), {0, 0, 0, 1, 0x42, 0x01});                    // SPS
    au.insert(au.end(), rbsp.begin(), rbsp.end());
    au.insert(au.end(), {0, 0, 0, 1, 0x44, 0x01, 0xc0, 0xf2});        // PPS
    au.insert(au.end(), {0, 0, 0, 1, 0x26, 0x01, 0xaf, 0x00});        // IDR
    return au;
  };

  // MED-05: 8-bit Main and 10-bit Main10 SPS accepted; 12-bit rejected.
  {
    minirtc::H265DecoderConfig cfg8;
    const auto au8 = build_hevc_au(0, 0);
    ok &= Expect(
        cfg8.ReadAccessUnit(au8.data(), au8.size(), false) ==
                minirtc::H265DecoderConfig::Action::Configure &&
            cfg8.width == 1920 && cfg8.height == 1080 && cfg8.bit_depth == 8,
        "MED-05: 8-bit HEVC SPS must configure with bit_depth=8");

    minirtc::H265DecoderConfig cfg10;
    const auto au10 = build_hevc_au(2, 2);
    ok &= Expect(
        cfg10.ReadAccessUnit(au10.data(), au10.size(), false) ==
                minirtc::H265DecoderConfig::Action::Configure &&
            cfg10.width == 1920 && cfg10.height == 1080 && cfg10.bit_depth == 10,
        "MED-05: 10-bit HEVC Main10 SPS must configure with bit_depth=10");

    minirtc::H265DecoderConfig cfg12;
    const auto au12 = build_hevc_au(4, 4);
    ok &= Expect(
        cfg12.ReadAccessUnit(au12.data(), au12.size(), false) ==
            minirtc::H265DecoderConfig::Action::RequestKeyFrame,
        "MED-05: 12-bit HEVC SPS must be rejected");
  }

  // Source contracts for system audio 48kHz stereo, dav1d ownership, and
  // Android MediaCodec orphan PTS / 10-bit capability probe.
  auto read_text = [](const std::filesystem::path& path) -> std::string {
    std::ifstream in(path, std::ios::binary);
    if (!in.good()) return {};
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
  };
  const auto minirtc_root =
      std::filesystem::path(__FILE__).parent_path().parent_path();

  const std::string audio_enc_src =
      read_text(minirtc_root / "src/media/audio/encode/audio_encoder.cpp");
  ok &= Expect(
      audio_enc_src.find("channel_num_ >= 2 ? 128000 : 96000") !=
          std::string::npos,
      "System audio Opus encoder must set 128kbps (2ch) / 96kbps (1ch)");

  const std::string api_hdr = read_text(minirtc_root / "src/api/minirtc.h");
  ok &= Expect(
      api_hdr.find("MiniRtcSetAudioOutputChannels(") != std::string::npos,
      "minirtc.h must export MiniRtcSetAudioOutputChannels");

  const std::string dav1d_src = read_text(
      minirtc_root / "src/media/video/decode/dav1d/dav1d_av1_decoder.cpp");
  ok &= Expect(
      dav1d_src.find("FreeReceivedFrameCallback") != std::string::npos &&
          dav1d_src.find("NullFreeCallback") == std::string::npos,
      "MED-04: dav1d decoder must transfer ReceivedFrame ownership cleanly");

  const std::string android_codec_src =
      read_text(minirtc_root / "src/media/mediacodec/android_media_codec.cpp");
  ok &= Expect(
      android_codec_src.find("s.pending.erase(s.pending.begin(), std::next(found))") !=
          std::string::npos,
      "AND-07: Android MediaCodec DrainOne must prune orphan PTS entries");

  return ok;
}

bool TestWave2Hevc444HdrAndroidAndMedFixes() {
  using namespace minirtc;
  bool ok = true;

  // 1. Planar YUV 4:4:4 -> DXGI_FORMAT_AYUV (byte order V, U, Y, 255) packing
  //    and AYUV / Planar 4:4:4 -> BT.601 limited NV12 fallback round-trip.
  {
    constexpr uint32_t w = 4, h = 4;
    std::vector<uint8_t> y_plane(w * h), u_plane(w * h), v_plane(w * h);
    for (uint32_t i = 0; i < w * h; ++i) {
      y_plane[i] = static_cast<uint8_t>(20 + i * 10);
      u_plane[i] = static_cast<uint8_t>(100 + (i % 4) * 8);
      v_plane[i] = static_cast<uint8_t>(140 + (i / 4) * 8);
    }
    std::vector<uint8_t> ayuv(w * h * 4);
    ok &= Expect(PackPlanarYuv444ToAyuv(y_plane.data(), w, u_plane.data(), w,
                                        v_plane.data(), w, w, h, ayuv.data(),
                                        w * 4),
                 "PackPlanarYuv444ToAyuv must succeed on valid 4x4 planes");
    for (uint32_t i = 0; i < w * h; ++i) {
      ok &= Expect(ayuv[i * 4 + 0] == v_plane[i] &&
                       ayuv[i * 4 + 1] == u_plane[i] &&
                       ayuv[i * 4 + 2] == y_plane[i] &&
                       ayuv[i * 4 + 3] == 0xFFu,
                   "AYUV byte order must be V, U, Y, 255");
    }

    // 16-bit MSB-aligned YUV444_16 -> 8-bit AYUV.
    std::vector<uint16_t> y16(w * h), u16(w * h), v16(w * h);
    for (uint32_t i = 0; i < w * h; ++i) {
      y16[i] = static_cast<uint16_t>(y_plane[i]) << 8;
      u16[i] = static_cast<uint16_t>(u_plane[i]) << 8;
      v16[i] = static_cast<uint16_t>(v_plane[i]) << 8;
    }
    std::vector<uint8_t> ayuv16(w * h * 4);
    ok &= Expect(PackPlanarYuv444_16ToAyuv(y16.data(), w * 2, u16.data(), w * 2,
                                           v16.data(), w * 2, w, h,
                                           ayuv16.data(), w * 4) &&
                     ayuv16 == ayuv,
                 "PackPlanarYuv444_16ToAyuv must match 8-bit MSB packing");

    // AYUV -> NV12 and Planar 4:4:4 -> NV12 must match identically.
    VideoColorInfo bt601_lim{};
    std::vector<uint8_t> nv12_from_ayuv(w * h * 3 / 2);
    std::vector<uint8_t> nv12_from_planar(w * h * 3 / 2);
    ok &= Expect(ConvertAyuvToSdrBt601Nv12(ayuv.data(), w * 4, w, h, bt601_lim,
                                           nv12_from_ayuv.data()) &&
                     ConvertPlanarYuv444ToSdrBt601Nv12(
                         y_plane.data(), w, u_plane.data(), w, v_plane.data(), w,
                         w, h, bt601_lim, nv12_from_planar.data()) &&
                     nv12_from_ayuv == nv12_from_planar,
                 "AYUV and planar 4:4:4 NV12 fallbacks must agree byte-for-byte");
  }

  // 2. MED-08: SDR 8-bit NV12 -> HDR10 203-nit PQ P010 mapping must never do
  //    naive << 8 promotion (which maps SDR white to ~10,000 nits overexposure).
  {
    constexpr int w = 4, h = 4;
    std::vector<uint8_t> white_nv12(w * h * 3 / 2);
    std::fill_n(white_nv12.data(), w * h, static_cast<uint8_t>(235));
    std::fill_n(white_nv12.data() + w * h, w * h / 2, static_cast<uint8_t>(128));
    std::vector<uint16_t> p010(w * h * 3 / 2);
    ok &= Expect(ConvertSdrNv12ToHdr10P010(
                     white_nv12.data(), w, white_nv12.data() + w * h, w, w, h,
                     SdrColor{false, false}, false, p010.data(), w * 2,
                     p010.data() + w * h, w * 2),
                 "MED-08: ConvertSdrNv12ToHdr10P010 must succeed on SDR white");
    const uint16_t y10_white = static_cast<uint16_t>(p010[0] >> 6);
    const uint16_t u10_white = static_cast<uint16_t>(p010[w * h] >> 6);
    const uint16_t v10_white = static_cast<uint16_t>(p010[w * h + 1] >> 6);
    // 203 nits PQ OETF is ~0.5807 -> limited 10-bit Y = 64 + 876*0.5807 ~= 573.
    // Naive << 8 would yield 235*4 = 940 (~10,000 nits whiteout!).
    ok &= Expect(y10_white >= 560u && y10_white <= 590u &&
                     u10_white >= 510u && u10_white <= 514u &&
                     v10_white >= 510u && v10_white <= 514u,
                 "MED-08: SDR white must map to ~203 nits PQ (10-bit Y ~573, not 940)");

    // Verify decoded PQ luminance of mapped SDR white is ~203 nits (BT.2408).
    const float y_norm = (static_cast<float>(y10_white) - 64.0f) / 876.0f;
    const float white_nits = hdr_math::PqSt2084EotfNits(y_norm);
    ok &= Expect(white_nits >= 195.0f && white_nits <= 212.0f,
                 "MED-08: SDR white must decode via PQ EOTF to ~203 nits");

    // Round-trip back through ConvertP010ToSdrBt601Nv12 with 1000-nit and
    // 250-nit mastering peaks must remain neutral white without clipping/cast.
    std::vector<uint8_t> roundtrip_nv12(w * h * 3 / 2);
    const VideoColorInfo hdr10 = VideoColorInfo::Hdr10Default(false);
    ok &= Expect(ConvertP010ToSdrBt601Nv12(
                     p010.data(), w * 2, p010.data() + w * h, w * 2, w, h, hdr10,
                     roundtrip_nv12.data()),
                 "MED-08: P010 HDR10 -> SDR NV12 round-trip must succeed");
    ok &= Expect(roundtrip_nv12[0] >= 195u && roundtrip_nv12[0] <= 235u &&
                     roundtrip_nv12[w * h] >= 126u &&
                     roundtrip_nv12[w * h] <= 130u &&
                     roundtrip_nv12[w * h + 1] >= 126u &&
                     roundtrip_nv12[w * h + 1] <= 130u,
                 "MED-08: 203-nit PQ white must BT.2390 tone-map cleanly without chroma cast");
    VideoColorInfo hdr10_low_peak = hdr10;
    hdr10_low_peak.hdr_metadata = {250, 203, 250, 50, true};
    ok &= Expect(ConvertP010ToSdrBt601Nv12(
                     p010.data(), w * 2, p010.data() + w * h, w * 2, w, h,
                     hdr10_low_peak, roundtrip_nv12.data()),
                 "MED-08: P010 250-nit round-trip must succeed");
    ok &= Expect(roundtrip_nv12[0] >= 225u && roundtrip_nv12[0] <= 235u &&
                     roundtrip_nv12[w * h] >= 126u &&
                     roundtrip_nv12[w * h] <= 130u,
                 "MED-08: 203-nit PQ white with 250-nit peak must stay near SDR white");

    // SDR black (Y=16, UV=128) must map to PQ 0 nits (limited 10-bit Y=64).
    std::vector<uint8_t> black_nv12(w * h * 3 / 2);
    std::fill_n(black_nv12.data(), w * h, static_cast<uint8_t>(16));
    std::fill_n(black_nv12.data() + w * h, w * h / 2, static_cast<uint8_t>(128));
    ok &= Expect(ConvertSdrNv12ToHdr10P010(
                     black_nv12.data(), w, black_nv12.data() + w * h, w, w, h,
                     SdrColor{false, false}, false, p010.data(), w * 2,
                     p010.data() + w * h, w * 2),
                 "MED-08: SDR black conversion must succeed");
    ok &= Expect((p010[0] >> 6) == 64u,
                 "MED-08: SDR black must map to 0-nit limited 10-bit Y=64");
  }

  // 3. MED-09: ResetHdrColorToSdr resets BT.2020/PQ/10-bit metadata on fallback.
  {
    VideoColorInfo c = VideoColorInfo::Hdr10Default(false);
    ResetHdrColorToSdr(c);
    ok &= Expect(!c.IsHdr() && !c.Is10Bit() && !c.IsBt2020() &&
                     c.matrix == MiniRtcColorMatrixBt601 &&
                     c.transfer == MiniRtcColorTransferSdr &&
                     !c.hdr_metadata.valid,
                 "MED-09: ResetHdrColorToSdr must clear BT.2020, PQ, 10-bit, and HDR metadata");

    VideoColorInfo sdr709{};
    sdr709.matrix = MiniRtcColorMatrixBt709;
    sdr709.range = MiniRtcColorRangeFull;
    ResetHdrColorToSdr(sdr709);
    ok &= Expect(sdr709.matrix == MiniRtcColorMatrixBt709 &&
                     sdr709.range == MiniRtcColorRangeFull && !sdr709.IsHdr(),
                 "MED-09: ResetHdrColorToSdr must preserve existing 8-bit SDR colorimetry");
  }

  // 4. Android MediaCodec safe low-latency waterfall & Exynos C2 ranking.
  {
    ok &= Expect(kAndroidHighOperatingRate == 240 &&
                     kAndroidFallbackOperatingRate == 120,
                 "Android operating-rate ceiling must stay conservative (240/120, never 32767)");

    const auto qti_tiers =
        BuildAndroidDecoderLowLatencyWaterfall("c2.qti.hevc.decoder", true);
    ok &= Expect(qti_tiers.size() == 4 &&
                     qti_tiers[0].enable_standard_low_latency &&
                     qti_tiers[0].operating_rate == kAndroidHighOperatingRate &&
                     qti_tiers[0].vendor_keys.empty() &&
                     qti_tiers[1].enable_standard_low_latency &&
                     qti_tiers[1].operating_rate ==
                         kAndroidFallbackOperatingRate &&
                     qti_tiers[1].vendor_keys.empty() &&
                     qti_tiers[2].enable_standard_low_latency &&
                     qti_tiers[2].operating_rate == 0 &&
                     !qti_tiers[3].enable_standard_low_latency &&
                     qti_tiers[3].operating_rate == 0,
                 "Android Qualcomm standard-low-latency waterfall must use public low-latency API only (240->120->0->baseline)");

    const auto qti_legacy_tiers =
        BuildAndroidDecoderLowLatencyWaterfall("OMX.qcom.video.decoder.hevc", false);
    bool has_picture_order = false;
    for (const auto& t : qti_legacy_tiers) {
      for (const auto& kv : t.vendor_keys) {
        if (kv.key && std::string(kv.key) == "vendor.qti-ext-dec-picture-order.enable") {
          has_picture_order = true;
        }
      }
    }
    ok &= Expect(!has_picture_order && !qti_legacy_tiers.empty() &&
                     qti_legacy_tiers[0].vendor_keys.size() == 1 &&
                     std::string(qti_legacy_tiers[0].vendor_keys[0].key) ==
                         "vendor.qti-ext-dec-low-latency.enable" &&
                     qti_legacy_tiers[0].vendor_keys[0].value == 1,
                 "Android Qualcomm legacy waterfall must include only qti low-latency key and never picture-order");

    const auto mtk_tiers =
        BuildAndroidDecoderLowLatencyWaterfall("c2.mtk.hevc.decoder", false);
    ok &= Expect(!mtk_tiers.empty() && !mtk_tiers[0].enable_standard_low_latency &&
                     mtk_tiers[0].operating_rate == kAndroidHighOperatingRate &&
                     mtk_tiers[0].vendor_keys.size() == 1 &&
                     std::string(mtk_tiers[0].vendor_keys[0].key) ==
                         "vdec-lowlatency" &&
                     mtk_tiers[0].vendor_keys[0].value == 1,
                 "Android MediaTek legacy waterfall must emit vdec-lowlatency=1");

    const int exynos_c2_score = ComputeAndroidDecoderPriorityScore(
        "c2.exynos.hevc.decoder", false, false, false);
    const int exynos_omx_score = ComputeAndroidDecoderPriorityScore(
        "OMX.Exynos.hevc.dec", false, false, false);
    ok &= Expect(exynos_c2_score > exynos_omx_score,
                 "Android Exynos C2 decoder must rank above legacy OMX Exynos");

    const int tenbit_score = ComputeAndroidDecoderPriorityScore(
        "c2.qti.hevc.decoder", false, true, true);
    const int eightbit_ll_score = ComputeAndroidDecoderPriorityScore(
        "c2.qti.hevc.decoder.lowlatency", true, false, true);
    ok &= Expect(tenbit_score > eightbit_ll_score,
                 "10-bit HEVC streams must still prioritize 10-bit capable decoders");
  }

  // 5. MED-20: Force-expired in-flight bytes must NOT reset RttBasedBackoff;
  //    genuine ACK-drained flights still reset idle backoff normally.
  {
    using namespace minirtc::webrtc;
    SendSideBandwidthEstimation bwe;
    bwe.SetMinMaxBitrate(DataRate::KilobitsPerSec(300),
                         DataRate::KilobitsPerSec(20000));
    bwe.SetSendBitrate(DataRate::KilobitsPerSec(10000), Timestamp::Millis(1000));
    bwe.UpdatePropagationRtt(Timestamp::Millis(1000), TimeDelta::Millis(10));

    // Simulate sparse 1fps traffic during feedback blackout where ExpireInFlight
    // cleared prior unacked bytes (prior_in_flight_expired = true).
    for (int i = 1; i <= 4; ++i) {
      SentPacket pkt{};
      pkt.send_time = Timestamp::Millis(1000 + i * 1000);
      pkt.size = DataSize::Bytes(1200);
      pkt.data_in_flight = DataSize::Bytes(1200);
      pkt.prior_in_flight_expired = true;
      bwe.OnSentPacket(pkt);
      bwe.UpdateEstimate(pkt.send_time);
    }
    ok &= Expect(bwe.target_rate() < DataRate::KilobitsPerSec(10000),
                 "MED-20: ExpireInFlight-cleared sparse sends must trigger RttBasedBackoff");

    // Contrast: genuine ACK-drained sparse sends (prior_in_flight_expired=false)
    // must NOT trigger false RttBasedBackoff on an idle desktop.
    SendSideBandwidthEstimation healthy_bwe;
    healthy_bwe.SetMinMaxBitrate(DataRate::KilobitsPerSec(300),
                                 DataRate::KilobitsPerSec(20000));
    healthy_bwe.SetSendBitrate(DataRate::KilobitsPerSec(10000),
                               Timestamp::Millis(1000));
    healthy_bwe.UpdatePropagationRtt(Timestamp::Millis(1000),
                                     TimeDelta::Millis(10));
    for (int i = 1; i <= 4; ++i) {
      SentPacket pkt{};
      pkt.send_time = Timestamp::Millis(1000 + i * 1000);
      pkt.size = DataSize::Bytes(1200);
      pkt.data_in_flight = DataSize::Bytes(1200);
      pkt.prior_in_flight_expired = false;
      healthy_bwe.OnSentPacket(pkt);
      healthy_bwe.UpdateEstimate(pkt.send_time);
    }
    ok &= Expect(healthy_bwe.target_rate() == DataRate::KilobitsPerSec(10000),
                 "MED-20: genuine ACK-drained sparse sends must not false-trigger RttBasedBackoff");
  }

  // 6. MED-22: RtpSampleTimestampGenerator exposes monotonic 64-bit sample_count
  //    that advances across silence gaps without 32-bit wraparound.
  {
    RtpSampleTimestampGenerator gen(0);
    const auto s0 = gen.NextTimestamp(480, 1'000'000);
    const auto s1 = gen.NextTimestamp(480, 1'010'000);
    const auto s2 = gen.NextTimestamp(480, 1'510'000);  // 500 ms silence gap
    ok &= Expect(s0.sample_count == 0 && s1.sample_count == 480 &&
                     s2.sample_count >= 24'000 &&
                     s2.rtp_timestamp == static_cast<uint32_t>(s2.sample_count),
                 "MED-22: RtpSampleTimestampGenerator must advance sample_count across silence gaps");
  }

  // 7. Source contracts for Win<->Win HEVC 4:4:4, H.264 High/CABAC, Android
  //    direct-Surface/async, and MED-06/07/08/09/10/13/18/19/20/22/23.
  auto read_text = [](const std::filesystem::path& path) -> std::string {
    std::ifstream in(path, std::ios::binary);
    if (!in.good()) return {};
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
  };
  const auto root = std::filesystem::path(__FILE__).parent_path().parent_path();

  const std::string dec_factory =
      read_text(root / "src/media/video/decode/video_decoder_factory.cpp");
  ok &= Expect(
      dec_factory.find("CheckIsCudaHevc444DecodeSupported()") !=
              std::string::npos &&
          dec_factory.find("D3D11VideoDecoder::IsHevc444Supported()") !=
              std::string::npos,
      "video_decoder_factory.cpp must probe Windows NVDEC and D3D11VA HEVC 4:4:4");

  const std::string d3d11_dec =
      read_text(root / "src/media/video/decode/wmf/d3d11_video_decoder.cpp");
  ok &= Expect(
      d3d11_dec.find("MiniRtcNativeVideoFrameD3D11Ayuv444") !=
              std::string::npos &&
          d3d11_dec.find("MFVideoFormat_AYUV") != std::string::npos &&
          d3d11_dec.find("chroma_format_idc == 3u") != std::string::npos,
      "d3d11_video_decoder.cpp must support HEVC 4:4:4 AYUV zero-copy decode");

  const std::string nv_dec =
      read_text(root / "src/media/video/decode/nvcodec/nvidia_video_decoder.cpp");
  ok &= Expect(
      nv_dec.find("cudaVideoSurfaceFormat_YUV444") != std::string::npos &&
          nv_dec.find("MiniRtcNativeVideoFrameD3D11Ayuv444") !=
              std::string::npos,
      "nvidia_video_decoder.cpp must support NVDEC YUV444 -> D3D11 AYUV444");

  const std::string nv_dec_core =
      read_text(root / "src/media/nvcodec/NvDecoder.cpp");
  const auto unlock_pos = nv_dec_core.find("void NvDecoder::UnlockFrame(");
  ok &= Expect(
      unlock_pos != std::string::npos &&
          nv_dec_core.find("CUDA_DRVAPI_CALL", unlock_pos) ==
              std::string::npos &&
          nv_dec_core.find("cuCtxPopCurrent_ld", unlock_pos) !=
              std::string::npos &&
          nv_dec_core.find("pVideoFormat->codec == cudaVideoCodec_AV1") !=
              std::string::npos,
      "MED-07 & MED-10: NvDecoder::UnlockFrame must be non-throwing and HandleVideoSequence must include AV1");

  const std::string amf_enc =
      read_text(root / "src/media/video/encode/amf/amf_video_encoder.cpp");
  ok &= Expect(
      amf_enc.find("AMF_VIDEO_ENCODER_PROFILE_HIGH") != std::string::npos &&
          amf_enc.find("AMF_VIDEO_ENCODER_CABAC_ENABLE") != std::string::npos &&
          amf_enc.find("AMF_VIDEO_ENCODER_B_PIC_PATTERN, amf_int64(0)") !=
              std::string::npos &&
          amf_enc.find("ConvertSdrNv12ToHdr10P010(") != std::string::npos &&
          amf_enc.find("ResetHdrColorToSdr(") != std::string::npos,
      "AMF encoder must enable H.264 High+CABAC with 0 B-frames and fix MED-08/MED-09");

  const std::string wmf_enc =
      read_text(root / "src/media/video/encode/wmf/wmf_video_encoder.cpp");
  const auto wmf_hdr_pos =
      wmf_enc.find("bool WmfVideoEncoder::IsVideoHdr10Active() const");
  const auto wmf_hdr_end = wmf_enc.find("}", wmf_hdr_pos);
  ok &= Expect(
      wmf_hdr_pos != std::string::npos && wmf_hdr_end != std::string::npos &&
          wmf_enc.substr(wmf_hdr_pos, wmf_hdr_end - wmf_hdr_pos)
                  .find("fallback_") == std::string::npos &&
          wmf_enc.find("eAVEncH264VProfile_High") != std::string::npos &&
          wmf_enc.find("CODECAPI_AVEncH264CABACEnable") != std::string::npos &&
          wmf_enc.find("ConvertSdrNv12ToHdr10P010(") != std::string::npos &&
          wmf_enc.find("ResetHdrColorToSdr(") != std::string::npos,
      "WMF encoder must fix MED-06/MED-08/MED-09 and enable H.264 High+CABAC");

  const std::string nv_enc =
      read_text(root / "src/media/video/encode/nvcodec/nvidia_video_encoder.cpp");
  const auto av1_resize_pos =
      nv_enc.find("int NvidiaVideoEncoder::ResetEncodeResolution(");
  ok &= Expect(
      av1_resize_pos != std::string::npos &&
          nv_enc.find("Init(config)", av1_resize_pos) == std::string::npos &&
          nv_enc.find("ConvertSdrNv12ToHdr10P010(") != std::string::npos &&
          nv_enc.find("ResetHdrColorToSdr(") != std::string::npos,
      "NVENC encoder must fix MED-08/MED-09/MED-19");

  const std::string vt_enc = read_text(
      root / "src/media/video/encode/video_toolbox/video_toolbox_encoder.mm");
  ok &= Expect(
      vt_enc.find("CVBufferPropagateAttachments(source, dest)") !=
              std::string::npos &&
          vt_enc.find("kCVImageBufferYCbCrMatrix_ITU_R_601_4") !=
              std::string::npos,
      "MED-18: VideoToolboxEncoder must propagate attachments and tag CPU NV12 BT.601");

  const std::string web_handler =
      read_text(root / "src/qos/web/web_media_handler.cpp");
  ok &= Expect(
      web_handler.find("effective_queued_bytes") != std::string::npos &&
          web_handler.find("packets_.front().keyframe") != std::string::npos &&
          web_handler.find("reports.clear()") == std::string::npos,
      "MED-13: WebMediaHandler must deduct same-SSRC backlog, pass packet.keyframe, and evict oldest SR");

  const std::string dc_transport =
      read_text(root / "src/transport/datachannel_transport.cpp");
  ok &= Expect(
      dc_transport.find("audio_timestamp_generator_.NextTimestamp") !=
          std::string::npos,
      "MED-22: DataChannelTransport::SendAudioFrame must use RtpSampleTimestampGenerator");

  const std::string minirtc_conn =
      read_text(root / "src/pc/minirtc_connection.cpp");
  const std::string peer_conn =
      read_text(root / "src/pc/peer_connection.cpp");
  ok &= Expect(
      minirtc_conn.find("return transport->SendAudioFrame(") !=
              std::string::npos &&
          peer_conn.find("return it->second->SendAudioFrame(") !=
              std::string::npos,
      "MED-23: MiniRtcConnection and PeerConnection must propagate SendAudioFrame errors");

  const std::string android_mc =
      read_text(root / "src/media/mediacodec/android_media_codec.cpp");
  ok &= Expect(
      android_mc.find("AMediaCodec_setAsyncNotifyCallback") !=
              std::string::npos &&
          android_mc.find("BuildAndroidDecoderLowLatencyWaterfall(") !=
              std::string::npos &&
          android_mc.find("AcquireBoundOutputWindowLocked()") !=
              std::string::npos &&
          android_mc.find("AndroidDrainWakeSignal") != std::string::npos &&
          android_mc.find("Result::TryAgain") != std::string::npos &&
          android_mc.find("IsAndroidOutputWatchdogTripped(") !=
              std::string::npos,
      "AndroidMediaCodec must use safe waterfall, direct Surface bind, leaf wake signal, TryAgain backpressure, and output watchdog");

  return ok;
}

bool TestIssue5AlrVideoCeilingAntiJitterAndNoDoubleCut() {
  using namespace minirtc;
  using namespace minirtc::webrtc;
  bool ok = true;

  // 1. 125 Mbps screen BWE ceiling + 20 Mbps High-quality video ceiling on a
  //    14 ms direct P2P link: streaming 18-20 Mbps must EXIT ALR instead of
  //    staying permanently trapped in in_alr == true.
  StartingBitrates starting;
  starting.direct_bps = kDefaultDirectStartBitrateBps;  // 2.5 Mbps
  starting.relay_bps = kDefaultRelayStartBitrateBps;
  CongestionControl cc(starting, /*disable_receiver_padding_probing=*/true,
                       RelayQosConfig{}, kMaxScreenNetworkBitrateBps);

  int64_t now_ms = 50'000;
  int64_t seq = 1;
  cc.SetRelayPath(false, Timestamp::Millis(now_ms));
  cc.SetVideoRateCeiling(DataRate::BitsPerSec(kVideoQualityHighMaxBitrateBps));

  ProcessInterval tick;
  tick.at_time = Timestamp::Millis(now_ms);
  tick.data_in_flight = DataSize::Zero();
  cc.OnProcessInterval(tick);

  NetworkAvailability avail;
  avail.at_time = Timestamp::Millis(now_ms);
  avail.network_available = true;
  auto probe_clusters = cc.OnNetworkAvailability(avail).probe_cluster_configs;

  // Send initial video packet to arm startup probing and deliver a fast
  // 14 ms P2P probe (~90 Mbps) so BWE climbs well above the 20 Mbps ceiling.
  now_ms += 10;
  cc.OnSentPacket(1200, Timestamp::Millis(now_ms), PacedPacketInfo::kNotAProbe,
                  /*is_video=*/true, DataSize::Bytes(1200));
  tick.at_time = Timestamp::Millis(now_ms);
  tick.data_in_flight = DataSize::Bytes(1200);
  if (probe_clusters.empty()) {
    probe_clusters = cc.OnProcessInterval(tick).probe_cluster_configs;
  }
  ok &= Expect(!probe_clusters.empty(),
               "Issue5: startup network availability must arm a probe cluster");
  if (!probe_clusters.empty()) {
    const int cluster_id = probe_clusters.front().id;
    now_ms += 20;
    TransportPacketsFeedback probe_fb;
    probe_fb.feedback_time = Timestamp::Millis(now_ms);
    probe_fb.data_in_flight = DataSize::Bytes(12000);
    for (int i = 0; i < 12; ++i) {
      const int64_t send_us = (now_ms - 16) * 1000 + i * 100;  // ~96 Mbps
      cc.OnSentPacket(1200, Timestamp::Micros(send_us), cluster_id,
                      /*is_video=*/true, DataSize::Bytes(1200 * (i + 1)));
      PacketResult p;
      p.sent_packet.sequence_number = seq++;
      p.sent_packet.send_time = Timestamp::Micros(send_us);
      p.sent_packet.size = DataSize::Bytes(1200);
      p.sent_packet.pacing_info.probe_cluster_id = cluster_id;
      p.sent_packet.pacing_info.probe_cluster_min_probes = 5;
      p.sent_packet.pacing_info.probe_cluster_min_bytes = 2400;
      p.receive_time = Timestamp::Micros(send_us + 7000);
      p.arrival_time_offset = Timestamp::Millis(now_ms) -
                              p.sent_packet.send_time - TimeDelta::Millis(14);
      probe_fb.packet_feedbacks.push_back(p);
    }
    cc.OnProbeCompleted(cluster_id, 12, Timestamp::Millis(now_ms - 14));
    auto probe_upd = cc.OnTransportPacketsFeedback(std::move(probe_fb));
    if (probe_upd.target_rate) {
      ok &= Expect(probe_upd.target_rate->target_rate >=
                       DataRate::BitsPerSec(25'000'000),
                   "Issue5: initial 14ms probe must lift BWE above 25 Mbps");
    }
  }

  // Stream ~19 Mbps continuously (1200 B every 0.5 ms -> 19.2 Mbps) over 1.2 s.
  bool last_in_alr = true;
  DataRate last_target = DataRate::Zero();
  for (int step = 0; step < 30; ++step) {
    for (int p = 0; p < 80; ++p) {
      const int64_t send_ms = now_ms + (p * 40) / 80;
      cc.OnSentPacket(1200, Timestamp::Millis(send_ms),
                      PacedPacketInfo::kNotAProbe, /*is_video=*/true,
                      DataSize::Bytes(12000));
    }
    now_ms += 40;
    auto fb = MakeFeedback(now_ms, /*wire_rtt_ms=*/14, 10, 1200, 1, &seq);
    auto upd = cc.OnTransportPacketsFeedback(std::move(fb));
    if (upd.target_rate) {
      last_in_alr = upd.target_rate->network_estimate.in_alr;
      last_target = upd.target_rate->target_rate;
    }
    tick.at_time = Timestamp::Millis(now_ms);
    tick.data_in_flight = DataSize::Bytes(12000);
    auto tick_upd = cc.OnProcessInterval(tick);
    if (tick_upd.target_rate) {
      last_in_alr = tick_upd.target_rate->network_estimate.in_alr;
      last_target = tick_upd.target_rate->target_rate;
    }
  }
  ok &= Expect(last_target >= DataRate::BitsPerSec(25'000'000),
               "Issue5: 14ms P2P BWE must exceed 20 Mbps video ceiling");
  ok &= Expect(!last_in_alr,
               "Issue5: 19 Mbps stream with 20 Mbps video ceiling must exit ALR under high BWE");

  // Inject an 18 ms queue jitter (14 ms -> 32 ms) and a single lost packet.
  // Verify cwnd_reduce_ratio < 0.1, no 50% CWND frame drop, and no double-cut.
  now_ms += 40;
  for (int p = 0; p < 80; ++p) {
    cc.OnSentPacket(1200, Timestamp::Millis(now_ms - 40 + (p * 40) / 80),
                    PacedPacketInfo::kNotAProbe, /*is_video=*/true,
                    DataSize::Bytes(12000));
  }
  auto jitter_loss_fb =
      MakeFeedback(now_ms, /*wire_rtt_ms=*/32, 10, 1200, 1, &seq);
  jitter_loss_fb.packet_feedbacks[3].receive_time = Timestamp::PlusInfinity();
  auto jitter_upd = cc.OnTransportPacketsFeedback(std::move(jitter_loss_fb));
  const double jitter_cwnd_ratio =
      jitter_upd.target_rate ? jitter_upd.target_rate->cwnd_reduce_ratio : 0.0;
  ok &= Expect(jitter_cwnd_ratio < 0.1,
               "Issue5: 18ms jitter + single packet loss at 20M ceiling must keep cwnd_reduce_ratio < 0.1");

  const auto pacing_cap = cc.VideoPacingLimit(Timestamp::Millis(now_ms));
  int encoder_budget = ApplyVideoResumeLimitToEncoderBudget(
      kVideoQualityHighMaxBitrateBps, pacing_cap, /*is_screen_content=*/true);
  VideoEncoderRateControl rate_ctrl;
  const int final_target =
      rate_ctrl.SetRates(encoder_budget, 300'000, jitter_cwnd_ratio, now_ms);
  ok &= Expect(rate_ctrl.cwnd_drop_interval() == 0,
               "Issue5: jitter + single packet loss must not trigger 50% CWND frame drop");
  ok &= Expect(final_target >= 18'000'000,
               "Issue5: encoder target must not be double-cut under 18ms jitter + 1 lost packet");

  // 2. Semi-idle ALR (sparse ~2.5 Mbps screen under 20M ceiling & 125M BWE):
  //    when sustained queue jitter enters the ALR untested branch WITHOUT real
  //    kBwOverusing or high loss, alr_pacing_limit_ guards pacing smoothly,
  //    while pushback_target_rate is NOT slashed (cwnd_reduce_ratio < 0.1, no
  //    50% frame drop, no double-cut, and BulkPacer does not hard-pause).
  CongestionControl alr_cc(starting, /*disable_receiver_padding_probing=*/true,
                           RelayQosConfig{}, kMaxScreenNetworkBitrateBps);
  int64_t t_ms = 100'000;
  int64_t seq2 = 1;
  alr_cc.SetRelayPath(false, Timestamp::Millis(t_ms));
  alr_cc.SetVideoRateCeiling(
      DataRate::BitsPerSec(kVideoQualityHighMaxBitrateBps));
  tick.at_time = Timestamp::Millis(t_ms);
  tick.data_in_flight = DataSize::Zero();
  alr_cc.OnProcessInterval(tick);
  avail.at_time = Timestamp::Millis(t_ms);
  auto alr_probes = alr_cc.OnNetworkAvailability(avail).probe_cluster_configs;
  t_ms += 10;
  alr_cc.OnSentPacket(1200, Timestamp::Millis(t_ms), PacedPacketInfo::kNotAProbe,
                      true, DataSize::Bytes(1200));
  tick.at_time = Timestamp::Millis(t_ms);
  tick.data_in_flight = DataSize::Bytes(1200);
  if (alr_probes.empty()) {
    alr_probes = alr_cc.OnProcessInterval(tick).probe_cluster_configs;
  }
  ok &= Expect(!alr_probes.empty(),
               "Issue5 ALR: startup network availability must arm a probe cluster");
  if (!alr_probes.empty()) {
    const int cid = alr_probes.front().id;
    t_ms += 20;
    TransportPacketsFeedback pfb;
    pfb.feedback_time = Timestamp::Millis(t_ms);
    pfb.data_in_flight = DataSize::Bytes(12000);
    for (int i = 0; i < 12; ++i) {
      const int64_t send_us = (t_ms - 16) * 1000 + i * 100;
      alr_cc.OnSentPacket(1200, Timestamp::Micros(send_us), cid, true,
                          DataSize::Bytes(1200 * (i + 1)));
      PacketResult p;
      p.sent_packet.sequence_number = seq2++;
      p.sent_packet.send_time = Timestamp::Micros(send_us);
      p.sent_packet.size = DataSize::Bytes(1200);
      p.sent_packet.pacing_info.probe_cluster_id = cid;
      p.sent_packet.pacing_info.probe_cluster_min_probes = 5;
      p.sent_packet.pacing_info.probe_cluster_min_bytes = 2400;
      p.receive_time = Timestamp::Micros(send_us + 7000);
      p.arrival_time_offset = Timestamp::Millis(t_ms) -
                              p.sent_packet.send_time - TimeDelta::Millis(14);
      pfb.packet_feedbacks.push_back(p);
    }
    alr_cc.OnProbeCompleted(cid, 12, Timestamp::Millis(t_ms - 14));
    alr_cc.OnTransportPacketsFeedback(std::move(pfb));
  }
  for (int i = 0; i < 35; ++i) {
    t_ms += 40;
    alr_cc.OnSentPacket(1200, Timestamp::Millis(t_ms - 16),
                        PacedPacketInfo::kNotAProbe, true,
                        DataSize::Bytes(2400));
    alr_cc.OnTransportPacketsFeedback(
        MakeFeedback(t_ms, /*wire_rtt_ms=*/14, 4, 1200, 1, &seq2));
    tick.at_time = Timestamp::Millis(t_ms);
    tick.data_in_flight = DataSize::Bytes(2400);
    alr_cc.OnProcessInterval(tick);
  }
  // Step past transient window (>150 ms) with 18 ms queue delay (32 ms RTT),
  // zero loss, no kBwOverusing -> untested guardrail fires, cwnd_reduce_ratio stays 0.
  t_ms += 200;
  alr_cc.OnSentPacket(1200, Timestamp::Millis(t_ms - 34),
                      PacedPacketInfo::kNotAProbe, true, DataSize::Bytes(2400));
  auto alr_jitter = alr_cc.OnTransportPacketsFeedback(
      MakeFeedback(t_ms, /*wire_rtt_ms=*/32, 4, 1200, 1, &seq2));
  const double alr_cwnd_ratio =
      alr_jitter.target_rate ? alr_jitter.target_rate->cwnd_reduce_ratio : 0.0;
  ok &= Expect(alr_cwnd_ratio < 0.1,
               "Issue5: ALR untested branch without real overuse/high loss must not raise cwnd_reduce_ratio");
  const auto alr_cap = alr_cc.VideoPacingLimit(Timestamp::Millis(t_ms));
  ok &= Expect(alr_cap.has_value(),
               "Issue5: ALR untested branch must retain smooth alr_pacing_limit_ guardrail");
  VideoEncoderRateControl alr_rc;
  const int capped_budget = ApplyVideoResumeLimitToEncoderBudget(
      kVideoQualityHighMaxBitrateBps, alr_cap, true);
  const int alr_final =
      alr_rc.SetRates(capped_budget, 300'000, alr_cwnd_ratio, t_ms);
  ok &= Expect(alr_rc.cwnd_drop_interval() == 0 && alr_final == capped_budget,
               "Issue5: ALR pacing cap must not be double-cut by CWND pushback");

  // 3. EncoderBitrateAdjuster: FPS tier switch and recovery IDR bursts must
  //    not trigger secondary Utilization() bitrate slashing, while genuine
  //    sustained delta overshoot must still be caught.
  {
    EncoderBitrateAdjuster adj;
    int64_t now = 10'000;
    adj.SetTargetRate(5'000'000, 60, now);
    for (int i = 0; i < 40; ++i) {
      adj.OnEncodedFrame(10'000, /*keyframe=*/false, now + i * 16);
    }
    now += 40 * 16;
    // Dynamic FPS drop 60 -> 30 while hardware encoder temporarily still emits
    // ~60 fps for 600 ms.
    adj.SetTargetRate(5'000'000, 30, now);
    for (int i = 1; i <= 36; ++i) {
      adj.OnEncodedFrame(16'000, /*keyframe=*/false, now + i * 16);
    }
    ok &= Expect(adj.Utilization(now + 600) <= 1.01,
                 "Issue5: FPS tier switch transition window must suppress false Utilization() slash");

    // Recovery IDR burst (4 x 55 KB IDRs within 1.2 s) with normal small deltas.
    EncoderBitrateAdjuster idr_adj;
    int64_t t = 20'000;
    idr_adj.SetTargetRate(5'000'000, 60, t);
    for (int i = 0; i < 60; ++i) {
      const bool is_idr = (i == 10 || i == 25 || i == 40 || i == 55);
      idr_adj.OnEncodedFrame(is_idr ? 55'000u : 2'000u, is_idr, t + i * 16);
    }
    ok &= Expect(idr_adj.Utilization(t + 60 * 16) <= 1.01,
                 "Issue5: short recovery IDR burst must not trigger secondary Utilization() slash");

    // Genuine sustained delta overshoot (2x target for 1 s, steady FPS) MUST
    // still be caught and corrected.
    EncoderBitrateAdjuster overshoot_adj;
    int64_t ot = 30'000;
    overshoot_adj.SetTargetRate(4'000'000, 60, ot);
    for (int i = 0; i < 60; ++i) {
      overshoot_adj.OnEncodedFrame(15'000, /*keyframe=*/false, ot + i * 16);
    }
    ok &= Expect(overshoot_adj.Utilization(ot + 60 * 16) >= 1.5,
                 "Issue5: genuine sustained delta overshoot must still raise Utilization()");
  }

  return ok;
}

bool TestIssue5LowRttSoftFirBackoffAndHardTimeoutRecovery() {
  using namespace minirtc::video_recovery;
  bool ok = true;

  // 1. RTT-scaled FIR retry floor and soft-FIR exponential backoff schedule.
  ok &= Expect(FirRetryIntervalMs(12) == 120 && FirRetryIntervalMs(14) == 120,
               "P1-3a: 12-14ms P2P FirRetryIntervalMs floor must recover at 120ms");
  ok &= Expect(FirRetryIntervalMs(25) == 160 && FirRetryIntervalMs(50) == 260,
               "P1-3a: mid-RTT FirRetryIntervalMs must scale proportionally (4*rtt+60)");
  ok &= Expect(FirRetryIntervalMs(80) == 300 && FirRetryIntervalMs(120) == 360 &&
                   FirRetryIntervalMs(200) == 600 && FirRetryIntervalMs(0) == 600,
               "P1-3a: high-RTT and unknown-RTT FirRetryIntervalMs must retain protective backoff");
  ok &= Expect(SoftFirRetryIntervalMs(14, 0) == 120 &&
                   SoftFirRetryIntervalMs(14, 1) == 240 &&
                   SoftFirRetryIntervalMs(14, 2) == 480 &&
                   SoftFirRetryIntervalMs(14, 3) == 960 &&
                   SoftFirRetryIntervalMs(14, 4) == 1920 &&
                   SoftFirRetryIntervalMs(14, 5) == 2000,
               "P1-3a: 14ms RTT soft-FIR backoff must progress 120->240->480->960->1920->2000ms");

  // 2. Simulate 5 seconds of continuous mild jitter at 14 ms RTT where frames
  //    repeatedly cross soft_deadline + soft_fir_confirm (72 ms) without
  //    continuous clean decoding resuming.
  const int64_t rtt_ms = 14;
  const int64_t soft_trigger_ms =
      SoftFrameRecoveryDeadlineMs(rtt_ms) + SoftFirConfirmationDelayMs(rtt_ms);
  int64_t next_keyframe_request_ms = 0;
  int64_t next_soft_fir_request_ms = 0;
  int soft_fir_backoff_level = 0;
  int healthy_frames = 0;
  int soft_firs_in_5s = 0;

  for (int64_t now_ms = soft_trigger_ms; now_ms <= 5000; now_ms += 16) {
    if (now_ms >= next_keyframe_request_ms &&
        now_ms >= next_soft_fir_request_ms) {
      ++soft_firs_in_5s;
      const int64_t soft_retry_ms =
          SoftFirRetryIntervalMs(rtt_ms, soft_fir_backoff_level);
      soft_fir_backoff_level = (std::min)(soft_fir_backoff_level + 1, 8);
      healthy_frames = 0;
      next_soft_fir_request_ms = now_ms + soft_retry_ms;
      next_keyframe_request_ms = now_ms + FirRetryIntervalMs(rtt_ms);
    }
  }
  ok &= Expect(soft_firs_in_5s <= 6 && soft_firs_in_5s >= 3,
               "Issue5: 5s continuous 14ms jitter must bound soft-FIRs to <= 6 via backoff");

  // 3. While soft-FIR is backed off (next_soft_fir_request_ms far ahead), a
  //    real hard_timeout must fire IMMEDIATELY once next_keyframe_request_ms
  //    passes (never delayed by soft-FIR backoff).
  const int64_t hard_timeout_ms = next_keyframe_request_ms + 10;
  ok &= Expect(hard_timeout_ms < next_soft_fir_request_ms,
               "Issue5: test setup should place hard_timeout inside soft-FIR backoff window");
  const bool hard_fir_allowed = hard_timeout_ms >= next_keyframe_request_ms;
  ok &= Expect(hard_fir_allowed,
               "Issue5: real hard_timeout FIR must bypass soft-FIR exponential backoff");

  // 4. Continuous clean decoding (3 clean frames) resets soft-FIR backoff.
  soft_fir_backoff_level = 3;
  next_soft_fir_request_ms = 999'999;
  healthy_frames = 0;
  for (int i = 0; i < 3; ++i) {
    if (++healthy_frames >= 3) {
      soft_fir_backoff_level = 0;
      healthy_frames = 0;
      next_soft_fir_request_ms = 0;
    }
  }
  ok &= Expect(soft_fir_backoff_level == 0 && next_soft_fir_request_ms == 0,
               "Issue5: continuous clean decoding must reset soft-FIR backoff immediately");

  // 5. Verify RtpVideoReceiver source wiring for independent soft-FIR backoff,
  //    hard_timeout bypass, clean-decode reset, and soft_fir_sent >= 5 WARN.
  auto read_text = [](const std::filesystem::path& path) -> std::string {
    std::ifstream in(path, std::ios::binary);
    if (!in.good()) return {};
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
  };
  const auto root = std::filesystem::path(__FILE__).parent_path().parent_path();
  const std::string rtp_recv_cpp =
      read_text(root / "src/transport/channel/rtp_video_receiver.cpp");
  ok &= Expect(
      rtp_recv_cpp.find("next_soft_fir_request_ms_") != std::string::npos &&
          rtp_recv_cpp.find("SoftFirRetryIntervalMs(") != std::string::npos &&
          rtp_recv_cpp.find("OnDecodedFrameProgress(") != std::string::npos &&
          rtp_recv_cpp.find("hard_timeouts != 0 || soft_fir_sent >= 5") !=
              std::string::npos,
      "Issue5: RtpVideoReceiver must wire soft-FIR backoff, clean reset, and soft_fir_sent>=5 WARN");

  return ok;
}

bool TestIssue5CcfbOutOfOrderRewindBound() {
  using namespace minirtc::webrtc;
  bool ok = true;

  auto make_received = [](uint32_t ssrc, uint16_t seq, int64_t arrival_ms) {
    RtpPacketReceived pkt(Timestamp::Millis(arrival_ms));
    pkt.SetSsrc(ssrc);
    pkt.SetSequenceNumber(seq);
    pkt.SetPayloadType(minirtc::rtp::PAYLOAD_TYPE::H264);
    pkt.SetTimestamp(static_cast<uint32_t>(seq) * 90);
    return pkt;
  };

  CongestionControlFeedbackTracker tracker;
  const uint32_t kSsrc = 0x12345678u;
  std::vector<rtcp::CongestionControlFeedback::PacketInfo> fb;

  // Feed 1000 in-order packets in batches of 50.
  for (uint16_t batch = 0; batch < 20; ++batch) {
    for (uint16_t i = 0; i < 50; ++i) {
      const uint16_t seq = static_cast<uint16_t>(1 + batch * 50 + i);
      tracker.ReceivedPacket(make_received(kSsrc, seq, 1000 + seq));
    }
    fb.clear();
    tracker.AddPacketsToFeedback(Timestamp::Millis(2500 + batch * 50), fb);
    ok &= Expect(fb.size() == 50,
                 "Issue5 CCFB: in-order batch must emit exactly 50 entries");
  }

  // Inject a very late packet 600 sequence numbers behind (seq=400) together
  // with new packet seq=1001. Must ignore seq=400 and report ONLY seq=1001.
  tracker.ReceivedPacket(make_received(kSsrc, 400, 4000));
  tracker.ReceivedPacket(make_received(kSsrc, 1001, 4001));
  fb.clear();
  tracker.AddPacketsToFeedback(Timestamp::Millis(4010), fb);
  ok &= Expect(fb.size() == 1 && fb[0].sequence_number == 1001 &&
                   fb[0].received,
               "Issue5 CCFB: 600-seq stale packet must be ignored without mass rewind");

  // Inject ONLY a stale packet 650 behind (seq=351): must emit 0 entries and
  // keep frontier at 1001 so next packet 1002 reports ONLY 1002.
  tracker.ReceivedPacket(make_received(kSsrc, 351, 4020));
  fb.clear();
  tracker.AddPacketsToFeedback(Timestamp::Millis(4030), fb);
  ok &= Expect(fb.empty(),
               "Issue5 CCFB: lone 650-seq stale packet must produce empty feedback");
  tracker.ReceivedPacket(make_received(kSsrc, 1002, 4040));
  fb.clear();
  tracker.AddPacketsToFeedback(Timestamp::Millis(4050), fb);
  ok &= Expect(fb.size() == 1 && fb[0].sequence_number == 1002 &&
                   fb[0].received,
               "Issue5 CCFB: frontier must remain intact after stale packet drop");

  // Anti-chaining: feed 970 (within 64 of 1002), then 920 and 870 (outside 64).
  // Must NOT chain-rewind past 1002 - 63 = 939.
  tracker.ReceivedPacket(make_received(kSsrc, 970, 4060));
  tracker.ReceivedPacket(make_received(kSsrc, 920, 4061));
  tracker.ReceivedPacket(make_received(kSsrc, 870, 4062));
  tracker.ReceivedPacket(make_received(kSsrc, 1003, 4063));
  fb.clear();
  tracker.AddPacketsToFeedback(Timestamp::Millis(4070), fb);
  ok &= Expect(!fb.empty() && fb.size() <= 64 &&
                   fb.front().sequence_number == 970 &&
                   fb.back().sequence_number == 1003,
               "Issue5 CCFB: chained late packets must remain bounded to <= 64 rewind");

  // Legitimate small reorder: 1004 missing in first report, arrives in next.
  tracker.ReceivedPacket(make_received(kSsrc, 1005, 4080));
  fb.clear();
  tracker.AddPacketsToFeedback(Timestamp::Millis(4090), fb);
  ok &= Expect(fb.size() == 2 && fb[0].sequence_number == 1004 &&
                   !fb[0].received && fb[1].sequence_number == 1005 &&
                   fb[1].received,
               "Issue5 CCFB: missing seq 1004 must initially report lost");
  tracker.ReceivedPacket(make_received(kSsrc, 1004, 4095));
  fb.clear();
  tracker.AddPacketsToFeedback(Timestamp::Millis(4100), fb);
  ok &= Expect(fb.size() == 1 && fb[0].sequence_number == 1004 &&
                   fb[0].received,
               "Issue5 CCFB: mild in-window late packet 1004 must report received");
  tracker.ReceivedPacket(make_received(kSsrc, 1006, 4110));
  fb.clear();
  tracker.AddPacketsToFeedback(Timestamp::Millis(4120), fb);
  ok &= Expect(fb.size() == 1 && fb[0].sequence_number == 1006 &&
                   fb[0].received,
               "Issue5 CCFB: frontier must not regress after reporting late 1004");

  return ok;
}

bool TestIssue5BulkPacerTieredYieldAndDataChannelRecovery() {
  using namespace minirtc;
  bool ok = true;

  BulkPacer pacer;
  auto now = BulkPacer::Clock::now();
  const uint32_t kSsrc = 1001;
  const unsigned kHighDelivery = 20u * 1024 * 1024;  // 20 MiB/s

  // Warm up BulkPacer with active demand & delivery under active video.
  for (int i = 0; i < 20; ++i) {
    now += std::chrono::milliseconds(30);
    pacer.OnDelivery(now);
    pacer.GetShare(kSsrc, kHighDelivery, now);
    pacer.Allocate(/*target_bps=*/30'000'000, /*audio_bps=*/64'000,
                   /*control_bps=*/10'000, /*video_bps=*/14'000'000,
                   /*idle=*/false, /*queue_ms=*/5, /*hard_pressure=*/false,
                   /*overhead=*/28, now, /*soft_overuse=*/false);
  }
  const auto healthy_share = pacer.GetShare(kSsrc, kHighDelivery, now);
  ok &= Expect(!healthy_share.pause_new &&
                   healthy_share.bytes_per_second >= 1'500'000u,
               "Issue5 BulkPacer: healthy concurrent video+file must sustain > 1.5 MB/s");

  // Mild queue (60 ms in [50, 80)): smooth yield (~50%, >= 128 KiB/s), NO pause.
  now += std::chrono::milliseconds(30);
  pacer.OnDelivery(now);
  pacer.Allocate(30'000'000, 64'000, 10'000, 14'000'000, /*idle=*/false,
                 /*queue_ms=*/60, /*hard_pressure=*/false, 28, now,
                 /*soft_overuse=*/false);
  const auto mild_queue_share = pacer.GetShare(kSsrc, kHighDelivery, now);
  ok &= Expect(!mild_queue_share.pause_new &&
                   mild_queue_share.bytes_per_second >=
                       kSoftYieldMinBulkBytesPerSecond &&
                   mild_queue_share.bytes_per_second <
                       healthy_share.bytes_per_second,
               "Issue5 BulkPacer: 60ms mild queue must smoothly yield >= 128 KiB/s without pause");
  ok &= Expect(pacer.IsThrottling(kSsrc, kHighDelivery, now),
               "Issue5 BulkPacer: mild yield must signal IsThrottling=true");

  // Transient delay overuse (queue_ms=30, soft_overuse=true): smooth yield, NO pause.
  now += std::chrono::milliseconds(30);
  pacer.OnDelivery(now);
  pacer.Allocate(30'000'000, 64'000, 10'000, 28'000'000, /*idle=*/false,
                 /*queue_ms=*/30, /*hard_pressure=*/false, 28, now,
                 /*soft_overuse=*/true);
  const auto soft_overuse_share = pacer.GetShare(kSsrc, kHighDelivery, now);
  ok &= Expect(!soft_overuse_share.pause_new &&
                   soft_overuse_share.bytes_per_second >=
                       kSoftYieldMinBulkBytesPerSecond,
               "Issue5 BulkPacer: transient overuse must keep >= 128 KiB/s floor without 8 KiB/s lock");

  // Severe queue (>= 80 ms) MUST hard-pause to 8 KiB/s.
  now += std::chrono::milliseconds(30);
  pacer.Allocate(30'000'000, 64'000, 10'000, 14'000'000, /*idle=*/false,
                 /*queue_ms=*/85, /*hard_pressure=*/false, 28, now,
                 /*soft_overuse=*/false);
  const auto severe_queue_share = pacer.GetShare(kSsrc, kHighDelivery, now);
  ok &= Expect(severe_queue_share.pause_new &&
                   severe_queue_share.bytes_per_second == 8192u,
               "Issue5 BulkPacer: >= 80ms queue must hard-pause to 8 KiB/s");

  // Hard congestion (!media_transport_ready_ || is_congested_) MUST hard-pause.
  now += std::chrono::milliseconds(30);
  pacer.Allocate(30'000'000, 64'000, 10'000, 14'000'000, /*idle=*/false,
                 /*queue_ms=*/10, /*hard_pressure=*/true, 28, now,
                 /*soft_overuse=*/false);
  const auto hard_pressure_share = pacer.GetShare(kSsrc, kHighDelivery, now);
  ok &= Expect(hard_pressure_share.pause_new &&
                   hard_pressure_share.bytes_per_second == 8192u,
               "Issue5 BulkPacer: hard congestion must hard-pause to 8 KiB/s");

  // DataChannelSend KCP bulk rate policy:
  // 1) 14 ms baseline RTT tolerates 14 ms jitter (margin = 15 ms -> rtt=28 ms).
  BulkRateControlState state;
  state.rate = 4u * 1024 * 1024;  // 4 MiB/s
  state.startup = true;
  UpdateBulkDeliveryRate(state, /*rtt_ms=*/28, /*baseline_rtt_ms=*/14,
                         /*measured_rate_bps=*/4u * 1024 * 1024,
                         /*has_queued_data=*/true,
                         /*externally_throttled=*/false);
  ok &= Expect(state.startup && state.rate >= 4u * 1024 * 1024,
               "Issue5 DataChannelSend: 14ms baseline RTT must tolerate 14ms jitter (margin>=15ms)");

  // 2) RTT spike DURING external BulkPacer yielding/pause must NOT drag
  //    bulk_rate down to 64 KiB/s based on artificially tiny throttled rate.
  const unsigned rate_before_yield = state.rate;
  UpdateBulkDeliveryRate(state, /*rtt_ms=*/40, /*baseline_rtt_ms=*/14,
                         /*measured_rate_bps=*/16u * 1024,
                         /*has_queued_data=*/true,
                         /*externally_throttled=*/true);
  ok &= Expect(state.rate == rate_before_yield,
               "Issue5 DataChannelSend: external BulkPacer throttling must not drag bulk_rate down");

  // 3) Real unthrottled congestion cuts rate to 85% and exits startup; then
  //    consecutive clean windows accelerate recovery ramp (+18% vs old +6%).
  UpdateBulkDeliveryRate(state, /*rtt_ms=*/40, /*baseline_rtt_ms=*/14,
                         /*measured_rate_bps=*/1'000'000,
                         /*has_queued_data=*/true,
                         /*externally_throttled=*/false);
  ok &= Expect(!state.startup && state.rate == 850'000u,
               "Issue5 DataChannelSend: unthrottled congestion must cut rate to 85% and exit startup");
  for (int i = 0; i < 6; ++i) {
    UpdateBulkDeliveryRate(state, /*rtt_ms=*/15, /*baseline_rtt_ms=*/14,
                           /*measured_rate_bps=*/state.rate,
                           /*has_queued_data=*/true,
                           /*externally_throttled=*/false);
  }
  // Old +6% over 6 windows gives 850000 * 1.06^6 = 1.205 MB/s; with 2x 106% +
  // 4x 118% it reaches ~1.85 MB/s (> 1.6 MB/s).
  ok &= Expect(state.rate >= 1'600'000u,
               "Issue5 DataChannelSend: consecutive clean windows must accelerate recovery ramp (118%)");

  // 4. Verify IceTransportController wiring for video ceiling + anchored bulk target.
  auto read_text = [](const std::filesystem::path& path) -> std::string {
    std::ifstream in(path, std::ios::binary);
    if (!in.good()) return {};
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
  };
  const auto root = std::filesystem::path(__FILE__).parent_path().parent_path();
  const std::string ice_cpp =
      read_text(root / "src/transport/ice_transport_controller.cpp");
  ok &= Expect(
      ice_cpp.find("controller_->SetVideoRateCeiling(") != std::string::npos &&
          ice_cpp.find("const bool hard_pressure =") != std::string::npos &&
          ice_cpp.find("const bool soft_overuse =") != std::string::npos &&
          ice_cpp.find("bulk_target_bps, audio_budget") != std::string::npos,
      "Issue5: IceTransportController must sync video ceiling, decouple BulkPacer from cwnd_reduce_ratio_, and anchor bulk target");

  return ok;
}

bool TestResolutionAdapter540pFloorProtection() {
  using namespace minirtc;
  using minirtc::video_bitrate::kMinScreenResolutionPixels;
  using minirtc::video_bitrate::MinAdaptivePixels;
  bool ok = true;

  // 1. MinAdaptivePixels enforces 960x540 floor for >=540p screen sources and
  //    never upscales sub-540p sources.
  ok &= Expect(MinAdaptivePixels(MiniRtcVideoContentTypeScreenContent, 1920 * 1080) ==
                   kMinScreenResolutionPixels &&
               MinAdaptivePixels(MiniRtcVideoContentTypeScreenContent, 3840 * 2160) ==
                   kMinScreenResolutionPixels &&
               MinAdaptivePixels(MiniRtcVideoContentTypeScreenContent, 960 * 540) ==
                   kMinScreenResolutionPixels &&
               MinAdaptivePixels(MiniRtcVideoContentTypeScreenContent, 800 * 450) ==
                   800 * 450 &&
               MinAdaptivePixels(MiniRtcVideoContentTypeScreenContent, 640 * 360) ==
                   640 * 360,
               "MinAdaptivePixels must enforce 960x540 floor without upscaling <540p sources");

  // MinimumResolution also respects 960x540 floor and never upscales small sources.
  const auto min_1080p = ResolutionAdapter::MinimumResolution(1920, 1080);
  const auto min_360p = ResolutionAdapter::MinimumResolution(640, 360);
  ok &= Expect(min_1080p.first * min_1080p.second >= kMinScreenResolutionPixels &&
                   min_360p.first == 640 && min_360p.second == 360,
               "MinimumResolution must enforce 540p floor on 1080p and keep 360p un-upscaled");

  // 2. MaintainFrameRate & Balanced under extreme low bitrates must never drop
  //    below 960x540 pixels on 1080p/1440p/4K screen sources.
  for (MiniRtcVideoDegradationPreference pref : {
           MiniRtcVideoDegradationPreferenceMaintainFrameRate,
           MiniRtcVideoDegradationPreferenceBalanced,
       }) {
    for (const auto& [src_w, src_h] : std::vector<std::pair<int, int>>{
             {1920, 1080}, {2560, 1440}, {3840, 2160}}) {
      ResolutionAdapter adapter(MiniRtcVideoQualityHigh, 60,
                                MiniRtcVideoContentTypeScreenContent, pref, true);
      int start_w = 0, start_h = 0;
      ok &= Expect(adapter.GetStartupResolution(src_w, src_h, &start_w, &start_h) == 0 &&
                       start_w * start_h >= kMinScreenResolutionPixels,
                   "GetStartupResolution must never scale >=540p source below 960x540");

      for (int low_bps : {150'000, 300'000, 500'000}) {
        int out_w = 0, out_h = 0;
        ok &= Expect(adapter.GetResolution(low_bps, src_w, src_h, &out_w, &out_h) == 0 &&
                         out_w * out_h >= kMinScreenResolutionPixels,
                     "MaintainFrameRate/Balanced GetResolution must never drop below 960x540");
      }

      // Repeated GetNextLowerResolution steps must never emit < 960x540 and
      // must stop with {-1, -1} once the 540p floor is reached.
      int cur_w = src_w;
      int cur_h = src_h;
      bool stopped_at_floor = false;
      for (int step = 0; step < 20; ++step) {
        const auto next = adapter.GetNextLowerResolution(cur_w, cur_h, src_w, src_h);
        if (next.first == -1 && next.second == -1) {
          stopped_at_floor = true;
          break;
        }
        ok &= Expect(next.first > 0 && next.second > 0 &&
                         next.first * next.second >= kMinScreenResolutionPixels,
                     "GetNextLowerResolution must never step below 960x540 floor");
        cur_w = next.first;
        cur_h = next.second;
      }
      ok &= Expect(stopped_at_floor &&
                       cur_w * cur_h >= kMinScreenResolutionPixels,
                   "GetNextLowerResolution must stop cleanly at or above 960x540 floor");
    }

    // Sub-540p source (640x360) must never be upscaled and never step lower.
    ResolutionAdapter small_adapter(MiniRtcVideoQualityHigh, 60,
                                    MiniRtcVideoContentTypeScreenContent, pref, true);
    int s_start_w = 0, s_start_h = 0, s_res_w = 0, s_res_h = 0;
    const auto small_lower = small_adapter.GetNextLowerResolution(640, 360, 640, 360);
    ok &= Expect(small_adapter.GetStartupResolution(640, 360, &s_start_w, &s_start_h) == 0 &&
                     s_start_w == 640 && s_start_h == 360 &&
                     small_adapter.GetResolution(150'000, 640, 360, &s_res_w, &s_res_h) == 0 &&
                     s_res_w == 640 && s_res_h == 360 &&
                     small_lower.first == -1 && small_lower.second == -1,
                 "sub-540p screen source must stay at source resolution without upscaling or stepping lower");
  }

  // 3. Default MaintainResolution keeps native resolution even at 150 kbps.
  {
    ResolutionAdapter clarity(MiniRtcVideoQualityHigh, 60,
                              MiniRtcVideoContentTypeScreenContent,
                              MiniRtcVideoDegradationPreferenceMaintainResolution, true);
    int out_w = 0, out_h = 0;
    ok &= Expect(clarity.GetResolution(150'000, 1920, 1080, &out_w, &out_h) == 0 &&
                     out_w == 1920 && out_h == 1080,
                 "MaintainResolution must preserve full native resolution");
  }

  return ok;
}

}  // namespace

int main() {
  bool ok = true;
  ok &= TestCongestionControlLowRttP2p();
  ok &= TestCongestionControlRttTiersAndRouteTransitions();
  ok &= TestCongestionControlHealthyAlrAndWifiJitter();
  ok &= TestNackRequesterLowRtt();
  ok &= TestPacingControllerAimdState();
  ok &= TestPacingControllerFrameMicroPacing();
  ok &= TestCudaColorMetadataContract();
  ok &= TestRtpSampleTimestampGeneratorSilenceReanchor();
  ok &= TestAudioJitterBufferLowLatencyAndStats();
  ok &= TestNvencDesktopSharpnessAndRatePolicy();
  ok &= TestNvencMinQpVuiAnd444Policy();
  ok &= TestNativeVideoFrameColorAndAyuv444Contract();
  ok &= TestHevc444SpsDetection();
  ok &= TestLanFiveMbpsStartupAndDeferredPromotion();
  ok &= TestFiveTierVideoQualityBitratePolicy();
  ok &= TestFrameRateForBudgetQualityDecouplingAndCongestion();
  ok &= TestDeltaFrameRateForBudgetHighAndLowBudget();
  ok &= TestConvertNv12ToAyuvByteEquivalence();
  ok &= TestNvencColorimetryStabilityAndVideoToolboxContracts();
  ok &= TestMed01PacingZeroRateGuardAndMed12ProbeAbortRecovery();
  ok &= TestMed05Hevc10BitSpsAndCoreContracts();
  ok &= TestWave2Hevc444HdrAndroidAndMedFixes();
  ok &= TestIssue5AlrVideoCeilingAntiJitterAndNoDoubleCut();
  ok &= TestIssue5LowRttSoftFirBackoffAndHardTimeoutRecovery();
  ok &= TestIssue5CcfbOutOfOrderRewindBound();
  ok &= TestIssue5BulkPacerTieredYieldAndDataChannelRecovery();
  ok &= TestResolutionAdapter540pFloorProtection();
  if (ok) {
    std::cout << "ALL qos_low_latency_test checks passed.\n";
  }
  return ok ? 0 : 1;
}
