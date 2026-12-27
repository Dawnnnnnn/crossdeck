#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

#include "audio_decoder.h"
#include "audio_encoder.h"
#include "audio_jitter_buffer.h"
#include "audio_output_channel_policy.h"
#include "features/devices/mac_audio_unit_output.h"
#include "features/devices/peer_audio_stream.h"
#include "opus_red.h"
#include "rtp_packet.h"
#include "stream_names.h"

namespace {

constexpr int kSampleRate = 48000;
constexpr int kFrameSamples = 480;  // 10 ms @ 48 kHz
constexpr double kPi = 3.14159265358979323846;

bool Expect(bool condition, const char* message) {
  if (condition) return true;
  std::cerr << "FAIL: " << message << '\n';
  return false;
}

std::string ReadTextFile(const std::filesystem::path& path) {
  std::ifstream in(path, std::ios::binary);
  if (!in.good()) return {};
  std::ostringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

// Build a standard 12-byte RTP packet carrying an Opus payload.
bool BuildOpusRtpPacket(const uint8_t* payload, size_t payload_size,
                        uint16_t seq, uint32_t ts, uint32_t ssrc,
                        minirtc::RtpPacket& out_pkt) {
  std::vector<uint8_t> raw(12 + payload_size, 0);
  raw[0] = 0x80;  // V=2, P=0, X=0, CC=0
  raw[1] = static_cast<uint8_t>(minirtc::rtp::OPUS & 0x7Fu);
  raw[2] = static_cast<uint8_t>((seq >> 8) & 0xFFu);
  raw[3] = static_cast<uint8_t>(seq & 0xFFu);
  raw[4] = static_cast<uint8_t>((ts >> 24) & 0xFFu);
  raw[5] = static_cast<uint8_t>((ts >> 16) & 0xFFu);
  raw[6] = static_cast<uint8_t>((ts >> 8) & 0xFFu);
  raw[7] = static_cast<uint8_t>(ts & 0xFFu);
  raw[8] = static_cast<uint8_t>((ssrc >> 24) & 0xFFu);
  raw[9] = static_cast<uint8_t>((ssrc >> 16) & 0xFFu);
  raw[10] = static_cast<uint8_t>((ssrc >> 8) & 0xFFu);
  raw[11] = static_cast<uint8_t>(ssrc & 0xFFu);
  std::memcpy(raw.data() + 12, payload, payload_size);
  return out_pkt.Build(raw.data(), static_cast<uint32_t>(raw.size()));
}

// Estimate fundamental frequency using hysteresis-guarded rising zero-crossings
// so low-level codec quantization ripple near zero never double-counts edges.
double MeasureChannelFreqHz(const std::vector<int16_t>& interleaved,
                            int channels, int ch_index, size_t start_frame,
                            size_t frame_count) {
  if (frame_count < 2) return 0.0;
  constexpr int16_t kHysteresis = 500;
  int state = 0;  // -1 = below -kHysteresis, +1 = above +kHysteresis
  size_t crossings = 0;
  size_t first_cross = 0;
  size_t last_cross = 0;

  for (size_t i = 0; i < frame_count; ++i) {
    const int16_t v = interleaved[(start_frame + i) * channels + ch_index];
    if (state <= 0 && v > kHysteresis) {
      if (state < 0) {
        if (crossings == 0) first_cross = i;
        last_cross = i;
        ++crossings;
      }
      state = 1;
    } else if (state >= 0 && v < -kHysteresis) {
      state = -1;
    }
  }
  if (crossings < 2 || last_cross <= first_cross) return 0.0;
  const double span_sec =
      static_cast<double>(last_cross - first_cross) / kSampleRate;
  return static_cast<double>(crossings - 1) / span_sec;
}

double MeasureChannelRms(const std::vector<int16_t>& interleaved, int channels,
                         int ch_index, size_t start_frame, size_t frame_count) {
  if (frame_count == 0) return 0.0;
  double sum_sq = 0.0;
  for (size_t i = 0; i < frame_count; ++i) {
    const double v =
        static_cast<double>(interleaved[(start_frame + i) * channels + ch_index]);
    sum_sq += v * v;
  }
  return std::sqrt(sum_sq / static_cast<double>(frame_count));
}

double MeasureStereoCorrelation(const std::vector<int16_t>& stereo,
                                size_t start_frame, size_t frame_count) {
  double dot = 0.0;
  double norm_l = 0.0;
  double norm_r = 0.0;
  for (size_t i = 0; i < frame_count; ++i) {
    const double l = static_cast<double>(stereo[(start_frame + i) * 2]);
    const double r = static_cast<double>(stereo[(start_frame + i) * 2 + 1]);
    dot += l * r;
    norm_l += l * l;
    norm_r += r * r;
  }
  if (norm_l <= 0.0 || norm_r <= 0.0) return 0.0;
  return dot / std::sqrt(norm_l * norm_r);
}

// Test 1: Stream-name channel resolution and 1ch isolation.
bool TestStreamChannelMappingAndIsolation() {
  bool ok = true;

  // Wire stream name constants must preserve legacy "audio" compatibility.
  ok &= Expect(std::string(crossdesk::kHostAudioStream) == "audio",
               "kHostAudioStream must stay \"audio\" for legacy compatibility");
  ok &= Expect(std::string(crossdesk::kAudioStream) == "control_audio",
               "kAudioStream must stay \"control_audio\"");
  ok &= Expect(std::string(crossdesk::kMicrophoneStream) == "microphone",
               "kMicrophoneStream must stay \"microphone\"");

  // Pre-fix reproduction: configuring only "control_audio" misses host "audio".
  {
    minirtc::AudioOutputChannelPolicy legacy_bug;
    ok &= Expect(legacy_bug.Set(crossdesk::kAudioStream, 2) == 0,
                 "setting kAudioStream to 2ch must succeed");
    ok &= Expect(legacy_bug.Resolve(crossdesk::kHostAudioStream) == 1,
                 "omitting kHostAudioStream must reproduce 1ch fallback");
  }

  // Fixed Desktop/Android call sequence: both "audio" and "control_audio" -> 2ch,
  // while "microphone" and unregistered streams stay isolated at 1ch.
  {
    minirtc::AudioOutputChannelPolicy policy;
    ok &= Expect(policy.Set(crossdesk::kHostAudioStream, 2) == 0,
                 "setting kHostAudioStream to 2ch must succeed");
    ok &= Expect(policy.Set(crossdesk::kAudioStream, 2) == 0,
                 "setting kAudioStream to 2ch must succeed");

    ok &= Expect(policy.Resolve("audio") == 2,
                 "host system audio stream \"audio\" must resolve to 2ch");
    ok &= Expect(policy.Resolve("control_audio") == 2,
                 "controller audio stream \"control_audio\" must resolve to 2ch");
    ok &= Expect(policy.Resolve("microphone") == 1,
                 "microphone stream must stay isolated at 1ch");
    ok &= Expect(policy.Resolve("unregistered_stream") == 1,
                 "unregistered stream must default to 1ch (iOS/Harmony/MCP safety)");

    // Invalid inputs must be rejected without mutating valid entries.
    ok &= Expect(policy.Set("", 2) == -1, "empty stream name must be rejected");
    ok &= Expect(policy.Set("audio", 0) == -1, "0ch must be rejected");
    ok &= Expect(policy.Set("audio", 3) == -1, "3ch must be rejected");
    ok &= Expect(policy.Resolve("audio") == 2,
                 "valid 2ch entry must survive rejected updates");
  }

  // Verify IceTransportController delegates to AudioOutputChannelPolicy and
  // logs channel name + output channel count per audio receive channel.
  const auto minirtc_root =
      std::filesystem::path(__FILE__).parent_path().parent_path();
  const std::string ctrl_src = ReadTextFile(
      minirtc_root / "src/transport/ice_transport_controller.cpp");
  ok &= Expect(!ctrl_src.empty(),
               "ice_transport_controller.cpp must be readable");
  ok &= Expect(
      ctrl_src.find("return audio_output_channels_.Resolve(channel_name);") !=
          std::string::npos,
      "IceTransportController::OutputChannelsForStreamLocked must delegate to AudioOutputChannelPolicy::Resolve");
  ok &= Expect(
      ctrl_src.find("Create audio decoder [{}] for channel [{}] ({}ch)") !=
          std::string::npos,
      "IceTransportController must log decoder name, channel name, and channel count");
  ok &= Expect(
      ctrl_src.find("audio_receiver_init_first_time") == std::string::npos,
      "audio decoder creation log must emit for every audio receive channel");

  return ok;
}

// Test 2: Real libopus 2ch (L=440Hz, R=880Hz) E2E pipeline:
//   AudioEncoder(2ch) -> opus_red -> AudioJitterBuffer -> AudioDecoder -> SpscAudioRingBuffer
// Positive check (2ch decoder) + Negative control (1ch decoder reproducing Issue #5).
bool TestStereoE2eWaveformAndUnderrunControl() {
  bool ok = true;
  constexpr int kTotalFrames = 200;  // 2.0 s @ 10 ms/frame
  constexpr size_t kRenderBlock = 256;
  constexpr int kTotalCallbacks =
      (kTotalFrames * kFrameSamples) / static_cast<int>(kRenderBlock);  // 375
  constexpr double kLeftFreqHz = 440.0;
  constexpr double kRightFreqHz = 880.0;
  constexpr double kAmp = 16000.0;

  // 1. Encode 2.0 s of 48 kHz 2ch stereo sine wave with real libopus + RED.
  minirtc::AudioEncoder encoder(kSampleRate, 2, kFrameSamples,
                                MiniRtcAudioContentTypeSystemAudio);
  minirtc::MediaCodecConfig cfg;
  ok &= Expect(encoder.Init(cfg) == 0, "2ch AudioEncoder::Init must succeed");

  minirtc::opus_red::Encoder red_encoder;
  std::vector<minirtc::RtpPacket> wire_packets;
  wire_packets.reserve(kTotalFrames);
  int red_wrapped_count = 0;

  uint16_t seq = 1000;
  uint32_t ts = 48000;
  constexpr uint32_t kSsrc = 0x12345678u;

  std::vector<int16_t> pcm_in(static_cast<size_t>(kFrameSamples) * 2);
  for (int f = 0; f < kTotalFrames; ++f) {
    for (int i = 0; i < kFrameSamples; ++i) {
      const double t =
          static_cast<double>(f * kFrameSamples + i) / kSampleRate;
      pcm_in[static_cast<size_t>(i) * 2] =
          static_cast<int16_t>(std::lround(kAmp * std::sin(2.0 * kPi * kLeftFreqHz * t)));
      pcm_in[static_cast<size_t>(i) * 2 + 1] =
          static_cast<int16_t>(std::lround(kAmp * std::sin(2.0 * kPi * kRightFreqHz * t)));
    }

    std::vector<uint8_t> opus_bytes;
    const int enc_ret = encoder.Encode(
        reinterpret_cast<const uint8_t*>(pcm_in.data()),
        pcm_in.size() * sizeof(int16_t),
        [&](char* buf, size_t sz, uint32_t samples_per_ch) -> int {
          if (samples_per_ch != kFrameSamples || sz == 0) return -1;
          opus_bytes.assign(reinterpret_cast<const uint8_t*>(buf),
                            reinterpret_cast<const uint8_t*>(buf) + sz);
          return 0;
        });
    ok &= Expect(enc_ret == 0 && !opus_bytes.empty(),
                 "2ch Opus frame encoding must succeed");

    minirtc::RtpPacket pkt;
    ok &= Expect(BuildOpusRtpPacket(opus_bytes.data(), opus_bytes.size(),
                                    seq, ts, kSsrc, pkt),
                 "BuildOpusRtpPacket must succeed");
    red_encoder.Protect(pkt, static_cast<int64_t>(f) * 10, /*distance=*/1);
    if (pkt.PayloadType() == minirtc::opus_red::kPayloadType) {
      ++red_wrapped_count;
    }
    wire_packets.push_back(std::move(pkt));
    ++seq;
    ts += kFrameSamples;
  }
  ok &= Expect(red_wrapped_count > 0,
               "opus_red::Encoder must emit RED-protected packets during 2s stream");

  // Helper to unpack RED + jitter-buffer + decode all 200 packets with a given
  // decoder channel count.
  auto decode_stream = [&](int decoder_channels,
                           std::vector<std::vector<uint8_t>>& decoded_frames,
                           int& red_unpacked_count) -> bool {
    bool local_ok = true;
    minirtc::AudioJitterBuffer jb;
    jb.SetLowLatencyMode(true);
    minirtc::AudioDecoder decoder(kSampleRate, decoder_channels, kFrameSamples);
    local_ok &= Expect(decoder.Init() == 0, "AudioDecoder::Init must succeed");
    decoded_frames.clear();
    decoded_frames.reserve(kTotalFrames);
    red_unpacked_count = 0;

    for (int f = 0; f < kTotalFrames; ++f) {
      auto& pkt = wire_packets[static_cast<size_t>(f)];
      const int64_t now_us = 1'000'000 + static_cast<int64_t>(f) * 10'000;
      const uint16_t pseq = pkt.SequenceNumber();
      const uint32_t pts = pkt.Timestamp();
      const uint8_t* data = pkt.Payload();
      size_t size = pkt.PayloadSize();

      if (pkt.PayloadType() == minirtc::opus_red::kPayloadType) {
        const auto block = minirtc::opus_red::Parse(data, size);
        local_ok &= Expect(block.bytes > 0 && block.distance == 1,
                           "opus_red::Parse must decode redundant block cleanly");
        ++red_unpacked_count;
        const uint8_t* red_payload = data + minirtc::opus_red::kHeaderBytes;
        jb.Insert(red_payload, block.bytes,
                  static_cast<uint16_t>(pseq - block.distance),
                  pts - static_cast<uint32_t>(block.distance) *
                            minirtc::opus_red::kFrameTicks,
                  now_us, block.distance);
        const uint8_t* primary = red_payload + block.bytes;
        const size_t primary_size =
            size - minirtc::opus_red::kHeaderBytes - block.bytes;
        jb.Insert(primary, primary_size, pseq, pts, now_us, 0);
      } else {
        local_ok &= Expect(pkt.PayloadType() == minirtc::rtp::OPUS,
                           "non-RED audio RTP packet must carry OPUS payload type");
        jb.Insert(data, size, pseq, pts, now_us, 0);
      }

      while (true) {
        int64_t delay_us = 0;
        auto popped = jb.Pop(now_us, &delay_us);
        if (!popped) break;
        local_ok &= Expect(!popped->recovery,
                           "0-loss stream must pop without PLC recovery");
        const int dec_ret = decoder.DecodePacket(
            popped->payload.data(), popped->payload.size(), popped->sequence,
            popped->timestamp, [&](uint8_t* pcm, int bytes) {
              decoded_frames.emplace_back(pcm, pcm + bytes);
            });
        local_ok &= Expect(dec_ret == 0, "AudioDecoder::DecodePacket must succeed");
      }
    }
    local_ok &= Expect(static_cast<int>(decoded_frames.size()) == kTotalFrames,
                       "jitter buffer + decoder must yield all 200 audio frames");
    return local_ok;
  };

  // 2. POSITIVE PATH: 2ch decoder -> 2ch SpscAudioRingBuffer (10 ms write / 256-frame render).
  std::vector<std::vector<uint8_t>> stereo_frames;
  int stereo_red_unpacked = 0;
  ok &= decode_stream(2, stereo_frames, stereo_red_unpacked);
  ok &= Expect(stereo_red_unpacked == red_wrapped_count,
               "all RED-protected packets must be unpacked on receiver");
  for (const auto& frame : stereo_frames) {
    ok &= Expect(frame.size() == 1920u,
                 "2ch decoded 10 ms 48 kHz S16 frame must be strictly 1920 bytes");
  }

  crossdesk::SpscAudioRingBuffer pos_ring;
  pos_ring.Reset(/*min_start_samples=*/528);  // 11 ms prebuffer
  std::vector<int16_t> rendered_stereo;
  rendered_stereo.reserve(static_cast<size_t>(kTotalCallbacks) * kRenderBlock * 2);
  std::vector<int16_t> block_buf(kRenderBlock * 2, 0);

  int p_idx = 0;
  int c_idx = 0;
  double pos_max_queued_ms = 0.0;
  size_t pos_active_frames = 0;
  while (p_idx < kTotalFrames || c_idx < kTotalCallbacks) {
    const int64_t prod_us =
        p_idx < kTotalFrames ? static_cast<int64_t>(p_idx) * 10'000 : INT64_MAX;
    const int64_t cons_us =
        c_idx < kTotalCallbacks
            ? (static_cast<int64_t>(c_idx + 1) * static_cast<int64_t>(kRenderBlock) *
               1'000'000LL) /
                  kSampleRate
            : INT64_MAX;
    if (prod_us <= cons_us) {
      const auto& frame = stereo_frames[static_cast<size_t>(p_idx)];
      const size_t stereo_samples = frame.size() / 4;
      ok &= Expect(
          pos_ring.Write(reinterpret_cast<const int16_t*>(frame.data()),
                         stereo_samples) == stereo_samples,
          "positive ring write must accept full 480 stereo frames");
      pos_max_queued_ms =
          std::max(pos_max_queued_ms,
                   static_cast<double>(pos_ring.QueuedSamples()) / 48.0);
      ++p_idx;
    } else {
      const size_t got = pos_ring.Render(block_buf.data(), kRenderBlock);
      pos_active_frames += got;
      rendered_stereo.insert(rendered_stereo.end(), block_buf.begin(),
                             block_buf.end());
      ++c_idx;
    }
  }

  const size_t total_rendered_frames = rendered_stereo.size() / 2;
  const size_t skip_frames = 7200;   // Skip initial 150 ms warm-up/priming
  const size_t measure_frames = 72000;  // Measure 1.5 s steady-state window
  ok &= Expect(total_rendered_frames >= skip_frames + measure_frames,
               "rendered stereo output must cover measurement window");

  const double left_hz = MeasureChannelFreqHz(
      rendered_stereo, 2, 0, skip_frames, measure_frames);
  const double right_hz = MeasureChannelFreqHz(
      rendered_stereo, 2, 1, skip_frames, measure_frames);
  const double left_rms =
      MeasureChannelRms(rendered_stereo, 2, 0, skip_frames, measure_frames);
  const double right_rms =
      MeasureChannelRms(rendered_stereo, 2, 1, skip_frames, measure_frames);
  const double lr_corr =
      MeasureStereoCorrelation(rendered_stereo, skip_frames, measure_frames);

  ok &= Expect(std::fabs(left_hz - kLeftFreqHz) <= 25.0,
               "rendered left channel frequency must match 440 Hz (+/-25 Hz)");
  ok &= Expect(std::fabs(right_hz - kRightFreqHz) <= 40.0,
               "rendered right channel frequency must match 880 Hz (+/-40 Hz)");
  ok &= Expect(left_rms > 6000.0 && right_rms > 6000.0,
               "rendered L/R stereo channels must carry full-strength signal");
  ok &= Expect(std::fabs(lr_corr) < 0.2,
               "rendered L/R channels must preserve independent stereo separation");
  ok &= Expect(pos_ring.UnderrunEvents() == 0,
               "2ch decoded stereo playback must have 0 underruns");

  // 3. NEGATIVE CONTROL (Issue #5 reproduction):
  //    1ch decoder emits 960 B/10 ms into 2ch SpscAudioRingBuffer (240 stereo frames/10 ms).
  std::vector<std::vector<uint8_t>> mono_bug_frames;
  int mono_bug_red_unpacked = 0;
  ok &= decode_stream(1, mono_bug_frames, mono_bug_red_unpacked);
  for (const auto& frame : mono_bug_frames) {
    ok &= Expect(frame.size() == 960u,
                 "misconfigured 1ch decoder must emit 960 bytes/10 ms");
  }

  crossdesk::SpscAudioRingBuffer neg_ring;
  crossdesk::PeerAudioStream::AdaptivePrebufferController neg_prebuffer;
  neg_ring.Reset(static_cast<size_t>(neg_prebuffer.TargetMs()) * 48u);
  std::vector<int16_t> neg_rendered;
  neg_rendered.reserve(static_cast<size_t>(kTotalCallbacks) * kRenderBlock * 2);

  p_idx = 0;
  c_idx = 0;
  uint64_t last_seen_underruns = 0;
  double neg_steady_max_queued_ms = 0.0;
  size_t neg_active_frames = 0;
  while (p_idx < kTotalFrames || c_idx < kTotalCallbacks) {
    const int64_t prod_us =
        p_idx < kTotalFrames ? static_cast<int64_t>(p_idx) * 10'000 : INT64_MAX;
    const int64_t cons_us =
        c_idx < kTotalCallbacks
            ? (static_cast<int64_t>(c_idx + 1) * static_cast<int64_t>(kRenderBlock) *
               1'000'000LL) /
                  kSampleRate
            : INT64_MAX;
    if (prod_us <= cons_us) {
      const uint64_t cur_underruns = neg_ring.UnderrunEvents();
      const bool had_underrun = cur_underruns > last_seen_underruns;
      last_seen_underruns = cur_underruns;
      neg_prebuffer.ObservePacket(1'000'000 + prod_us, had_underrun);
      neg_ring.SetMinStartSamples(
          static_cast<size_t>(neg_prebuffer.TargetMs()) * 48u);

      const auto& frame = mono_bug_frames[static_cast<size_t>(p_idx)];
      // Matches SessionDeviceManager::PushAudio interpreting size/4 stereo frames.
      const size_t misinterpreted_stereo_frames = frame.size() / 4;
      neg_ring.Write(reinterpret_cast<const int16_t*>(frame.data()),
                     misinterpreted_stereo_frames);
      if (prod_us >= 500'000) {
        neg_steady_max_queued_ms =
            std::max(neg_steady_max_queued_ms,
                     static_cast<double>(neg_ring.QueuedSamples()) / 48.0);
      }
      ++p_idx;
    } else {
      const size_t got = neg_ring.Render(block_buf.data(), kRenderBlock);
      neg_active_frames += got;
      neg_rendered.insert(neg_rendered.end(), block_buf.begin(),
                          block_buf.end());
      ++c_idx;
    }
  }

  const double neg_active_ratio =
      static_cast<double>(neg_active_frames) /
      static_cast<double>(static_cast<size_t>(kTotalCallbacks) * kRenderBlock);
  ok &= Expect(neg_ring.UnderrunEvents() > 20,
               "Issue #5 negative control (1ch->2ch) must trigger >20 underruns in 2s");
  ok &= Expect(neg_prebuffer.TargetMs() == crossdesk::PeerAudioStream::kMaxPrebufferMs,
               "Issue #5 negative control must saturate adaptive prebuffer at 30 ms");
  ok &= Expect(neg_steady_max_queued_ms <
                       static_cast<double>(neg_prebuffer.TargetMs()) &&
                   neg_steady_max_queued_ms <= 20.5,
               "Issue #5 negative control queue must stay starved below 30 ms prebuffer (<=20.5 ms)");
  ok &= Expect(neg_active_ratio >= 0.40 && neg_active_ratio <= 0.60,
               "Issue #5 negative control must reproduce ~50% starvation dropout");

  std::cout << std::fixed << std::setprecision(2)
            << "[audio_e2e_stereo] positive: L=" << left_hz << "Hz (rms="
            << left_rms << "), R=" << right_hz << "Hz (rms=" << right_rms
            << "), corr=" << lr_corr << ", underruns=" << pos_ring.UnderrunEvents()
            << ", max_q=" << pos_max_queued_ms << "ms, red_pkts=" << red_wrapped_count
            << "\n"
            << "[audio_e2e_stereo] negative(1ch->2ch): underruns="
            << neg_ring.UnderrunEvents() << ", prebuffer=" << neg_prebuffer.TargetMs()
            << "ms, steady_max_q=" << neg_steady_max_queued_ms
            << "ms, active_ratio=" << neg_active_ratio << '\n';

  return ok;
}

// Test 3: Backward compatibility with legacy 1ch hosts + 1ch microphone isolation.
bool TestLegacyMonoHostAndMicrophoneIsolation() {
  bool ok = true;
  constexpr double kToneHz = 440.0;
  constexpr double kAmp = 16000.0;

  // 3a. Legacy 1ch host (960 B/10 ms) decoded by 2ch controller AudioDecoder ->
  //     must output 1920 B/10 ms with L==R and 0 underruns in SpscAudioRingBuffer.
  {
    constexpr int kFrames = 100;  // 1.0 s
    constexpr size_t kRenderBlock = 256;
    constexpr int kCallbacks =
        (kFrames * kFrameSamples) / static_cast<int>(kRenderBlock);

    minirtc::AudioEncoder mono_enc(kSampleRate, 1, kFrameSamples,
                                   MiniRtcAudioContentTypeSystemAudio);
    minirtc::MediaCodecConfig cfg;
    ok &= Expect(mono_enc.Init(cfg) == 0, "1ch legacy host encoder init must succeed");

    minirtc::AudioDecoder stereo_dec(kSampleRate, 2, kFrameSamples);
    ok &= Expect(stereo_dec.Init() == 0, "2ch controller decoder init must succeed");

    std::vector<std::vector<uint8_t>> decoded_stereo;
    decoded_stereo.reserve(kFrames);
    std::vector<int16_t> mono_pcm(kFrameSamples);

    uint16_t seq = 1;
    uint32_t ts = 480;
    for (int f = 0; f < kFrames; ++f) {
      for (int i = 0; i < kFrameSamples; ++i) {
        const double t =
            static_cast<double>(f * kFrameSamples + i) / kSampleRate;
        mono_pcm[static_cast<size_t>(i)] =
            static_cast<int16_t>(std::lround(kAmp * std::sin(2.0 * kPi * kToneHz * t)));
      }
      std::vector<uint8_t> opus_pkt;
      ok &= Expect(
          mono_enc.Encode(reinterpret_cast<const uint8_t*>(mono_pcm.data()),
                          mono_pcm.size() * sizeof(int16_t),
                          [&](char* buf, size_t sz, uint32_t) -> int {
                            opus_pkt.assign(reinterpret_cast<const uint8_t*>(buf),
                                            reinterpret_cast<const uint8_t*>(buf) + sz);
                            return 0;
                          }) == 0 &&
              !opus_pkt.empty(),
          "legacy 1ch host encode must succeed");

      ok &= Expect(
          stereo_dec.DecodePacket(
              opus_pkt.data(), opus_pkt.size(), seq++, ts,
              [&](uint8_t* pcm, int bytes) {
                decoded_stereo.emplace_back(pcm, pcm + bytes);
              }) == 0,
          "2ch decoder must decode legacy 1ch Opus packet");
      ts += kFrameSamples;
    }

    ok &= Expect(static_cast<int>(decoded_stereo.size()) == kFrames,
                 "legacy 1ch->2ch decode must produce all 100 frames");
    int max_lr_diff = 0;
    for (const auto& frame : decoded_stereo) {
      ok &= Expect(frame.size() == 1920u,
                   "2ch decoder decoding 1ch host must strictly output 1920 bytes");
      const auto* s = reinterpret_cast<const int16_t*>(frame.data());
      for (int i = 0; i < kFrameSamples; ++i) {
        max_lr_diff = std::max(max_lr_diff, std::abs(s[i * 2] - s[i * 2 + 1]));
      }
    }
    ok &= Expect(max_lr_diff == 0,
                 "2ch decoder upmixing 1ch Opus stream must keep L == R");

    crossdesk::SpscAudioRingBuffer ring;
    ring.Reset(/*min_start_samples=*/528);
    std::vector<int16_t> rendered;
    std::vector<int16_t> block_buf(kRenderBlock * 2, 0);
    int p_idx = 0;
    int c_idx = 0;
    while (p_idx < kFrames || c_idx < kCallbacks) {
      const int64_t prod_us =
          p_idx < kFrames ? static_cast<int64_t>(p_idx) * 10'000 : INT64_MAX;
      const int64_t cons_us =
          c_idx < kCallbacks
              ? (static_cast<int64_t>(c_idx + 1) * static_cast<int64_t>(kRenderBlock) *
                 1'000'000LL) /
                    kSampleRate
              : INT64_MAX;
      if (prod_us <= cons_us) {
        const auto& frame = decoded_stereo[static_cast<size_t>(p_idx)];
        ring.Write(reinterpret_cast<const int16_t*>(frame.data()), frame.size() / 4);
        ++p_idx;
      } else {
        ring.Render(block_buf.data(), kRenderBlock);
        rendered.insert(rendered.end(), block_buf.begin(), block_buf.end());
        ++c_idx;
      }
    }
    const double l_hz = MeasureChannelFreqHz(rendered, 2, 0, 4800, 36000);
    const double r_hz = MeasureChannelFreqHz(rendered, 2, 1, 4800, 36000);
    ok &= Expect(ring.UnderrunEvents() == 0,
                 "legacy 1ch host upmixed to 2ch must have 0 underruns");
    ok &= Expect(std::fabs(l_hz - kToneHz) <= 25.0 &&
                     std::fabs(r_hz - kToneHz) <= 25.0,
                 "legacy 1ch host upmixed L/R must both preserve 440 Hz");
    std::cout << std::fixed << std::setprecision(2)
              << "[audio_e2e_stereo] legacy_1ch->2ch: L=" << l_hz
              << "Hz, R=" << r_hz << "Hz, max_lr_diff=" << max_lr_diff
              << ", underruns=" << ring.UnderrunEvents() << '\n';
  }

  // 3b. Microphone stream isolation: policy resolves kMicrophoneStream -> 1ch,
  //     decoder strictly emits 960 B/10 ms.
  {
    minirtc::AudioOutputChannelPolicy policy;
    policy.Set(crossdesk::kHostAudioStream, 2);
    policy.Set(crossdesk::kAudioStream, 2);
    const int mic_channels = policy.Resolve(crossdesk::kMicrophoneStream);
    ok &= Expect(mic_channels == 1,
                 "microphone stream must resolve strictly to 1ch");

    minirtc::AudioEncoder mic_enc(kSampleRate, 1, kFrameSamples,
                                  MiniRtcAudioContentTypeSpeech);
    minirtc::MediaCodecConfig speech_cfg;
    speech_cfg.audio_fec_enabled = true;
    ok &= Expect(mic_enc.Init(speech_cfg) == 0, "1ch microphone encoder init must succeed");

    minirtc::AudioDecoder mic_dec(kSampleRate, mic_channels, kFrameSamples);
    ok &= Expect(mic_dec.Init() == 0, "1ch microphone decoder init must succeed");

    constexpr int kMicFrames = 60;  // 0.6 s
    std::vector<int16_t> mic_in(kFrameSamples);
    std::vector<int16_t> mic_out;
    mic_out.reserve(static_cast<size_t>(kMicFrames) * kFrameSamples);

    uint16_t seq = 1;
    uint32_t ts = 480;
    for (int f = 0; f < kMicFrames; ++f) {
      for (int i = 0; i < kFrameSamples; ++i) {
        const double t =
            static_cast<double>(f * kFrameSamples + i) / kSampleRate;
        mic_in[static_cast<size_t>(i)] =
            static_cast<int16_t>(std::lround(kAmp * std::sin(2.0 * kPi * kToneHz * t)));
      }
      std::vector<uint8_t> opus_pkt;
      ok &= Expect(
          mic_enc.Encode(reinterpret_cast<const uint8_t*>(mic_in.data()),
                         mic_in.size() * sizeof(int16_t),
                         [&](char* buf, size_t sz, uint32_t) -> int {
                           opus_pkt.assign(reinterpret_cast<const uint8_t*>(buf),
                                           reinterpret_cast<const uint8_t*>(buf) + sz);
                           return 0;
                         }) == 0 &&
              !opus_pkt.empty(),
          "1ch microphone encode must succeed");

      int decoded_bytes = 0;
      ok &= Expect(
          mic_dec.DecodePacket(
              opus_pkt.data(), opus_pkt.size(), seq++, ts,
              [&](uint8_t* pcm, int bytes) {
                decoded_bytes = bytes;
                const auto* samples = reinterpret_cast<const int16_t*>(pcm);
                mic_out.insert(mic_out.end(), samples,
                               samples + static_cast<size_t>(bytes) / sizeof(int16_t));
              }) == 0,
          "1ch microphone decode must succeed");
      ok &= Expect(decoded_bytes == 960,
                   "1ch microphone decoded frame must be strictly 960 bytes");
      ts += kFrameSamples;
    }

    const double mic_hz = MeasureChannelFreqHz(mic_out, 1, 0, 4800, 19200);
    ok &= Expect(std::fabs(mic_hz - kToneHz) <= 25.0,
                 "1ch microphone decoded waveform must preserve 440 Hz");
    std::cout << std::fixed << std::setprecision(2)
              << "[audio_e2e_stereo] mic_1ch: freq=" << mic_hz
              << "Hz, channels=" << mic_channels << ", frame_bytes=960\n";
  }

  return ok;
}

}  // namespace

int main() {
  bool ok = true;
  ok &= TestStreamChannelMappingAndIsolation();
  ok &= TestStereoE2eWaveformAndUnderrunControl();
  ok &= TestLegacyMonoHostAndMicrophoneIsolation();
  if (!ok) {
    std::cerr << "audio_e2e_stereo_test FAILED\n";
    return 1;
  }
  std::cout << "ALL audio_e2e_stereo_test checks passed.\n";
  return 0;
}
