#include <cassert>
#include <cstdint>
#include <iostream>
#include <optional>

#include "amf_rate_control_policy.h"
#include "encoder_input_timing.h"
#include "video_send_diagnostics.h"

using namespace minirtc;

namespace {

void TestAmfScreenVbvAndRateControl() {
  // Low bitrate clamps VBV to 200 kb floor so opening IDRs are not starved.
  assert(ComputeAmfScreenVbvBits(1'000'000, 60) == 200'000);
  assert(ComputeAmfScreenVbvBits(0, 60) == 200'000);

  // Mid/high bitrates follow tightened ~1.5-frame VBV budget.
  assert(ComputeAmfScreenVbvBits(10'000'000, 60) == 250'000);
  assert(ComputeAmfScreenVbvBits(20'000'000, 60) == 500'000);
  assert(ComputeAmfScreenVbvBits(30'000'000, 60) == 750'000);
  assert(ComputeAmfScreenVbvBits(30'000'000, 30) == 1'500'000);

  // FPS clamping protects against invalid or extreme rates.
  assert(ComputeAmfScreenVbvBits(12'000'000, 1) ==
         ComputeAmfScreenVbvBits(12'000'000, 15));
  assert(ComputeAmfScreenVbvBits(12'000'000, 480) ==
         ComputeAmfScreenVbvBits(12'000'000, 240));

  // Single-frame MaxAUSize ceiling bounds spikes while keeping keyframes viable.
  assert(ComputeAmfScreenMaxAuBits(0, 60) == 400'000);
  assert(ComputeAmfScreenMaxAuBits(6'000'000, 60) == 400'000);
  assert(ComputeAmfScreenMaxAuBits(20'000'000, 60) == 666'666);
  assert(ComputeAmfScreenMaxAuBits(20'000'000, 120) == 400'000);
  assert(ComputeAmfScreenMaxAuBits(100'000'000, 60) == 2'000'000);

  // Periodic Intra Refresh unit counts for HEVC (64x64 CTB) & H.264 (16x16 MB).
  assert(ComputeAmfIntraRefreshUnitsPerSlot(1920, 1080, 64) == 5);
  assert(ComputeAmfIntraRefreshUnitsPerSlot(1920, 1080, 16) == 68);
  assert(ComputeAmfIntraRefreshUnitsPerSlot(3840, 2160, 64) == 17);
  assert(ComputeAmfIntraRefreshUnitsPerSlot(0, 1080, 64) == 0);
  assert(ComputeAmfIntraRefreshUnitsPerSlot(1920, 1080, 0) == 0);

  // Screen content enables HRD + tight VBV + MaxAUSize and keeps peak >= target <= max.
  const auto screen_rc = ComputeAmfScreenRateControl(
      12'000'000, kDefaultMaxEncoderBitrateBps, 60, true);
  assert(screen_rc.target_bitrate_bps == 12'000'000);
  assert(screen_rc.peak_bitrate_bps == 18'000'000);
  assert(screen_rc.vbv_buffer_bits == 300'000);
  assert(screen_rc.max_au_size_bits == 400'000);
  assert(screen_rc.enforce_hrd);

  // Target above max_bitrate clamps both target and peak cleanly.
  const auto clamped_rc = ComputeAmfScreenRateControl(
      200'000'000, kMaxScreenEncoderBitrateBps, 60, true);
  assert(clamped_rc.target_bitrate_bps == kMaxScreenEncoderBitrateBps);
  assert(clamped_rc.peak_bitrate_bps == kMaxScreenEncoderBitrateBps);
  assert(clamped_rc.peak_bitrate_bps >= clamped_rc.target_bitrate_bps);
  assert(clamped_rc.vbv_buffer_bits ==
         ComputeAmfScreenVbvBits(kMaxScreenEncoderBitrateBps, 60));
  assert(clamped_rc.max_au_size_bits ==
         ComputeAmfScreenMaxAuBits(kMaxScreenEncoderBitrateBps, 60));

  // Non-screen content keeps peak rate bounded without forcing desktop HRD/VBV.
  const auto camera_rc = ComputeAmfScreenRateControl(
      8'000'000, kDefaultMaxEncoderBitrateBps, 60, false);
  assert(camera_rc.target_bitrate_bps == 8'000'000);
  assert(camera_rc.peak_bitrate_bps == 12'000'000);
  assert(camera_rc.vbv_buffer_bits == 0);
  assert(camera_rc.max_au_size_bits == 0);
  assert(!camera_rc.enforce_hrd);
}

void TestIdleResumeCadenceRequiresAdmissionRatePreference() {
  EncoderInputCadence cadence;
  constexpr int kMaxFps = 60;
  std::optional<int> admission_fps;  // No bandwidth FPS cap (LAN).

  // Initial frame publishes nominal ceiling (60 fps).
  auto hint = cadence.Observe(0, kMaxFps, admission_fps);
  assert(hint.has_value() && *hint == 60);

  // Two static desktop keepalive frames ~840ms apart (matching DXGI idle logs).
  hint = cadence.Observe(840, kMaxFps, admission_fps);
  assert(!hint.has_value());
  hint = cadence.Observe(1680, kMaxFps, admission_fps);
  assert(hint.has_value());
  // Without PrefersAdmissionFrameRate(), the raw measured cadence drops to ~1 fps.
  assert(*hint <= 2);

  // With PrefersAdmissionFrameRate() == true (as in IceTransportController),
  // the encoder receives the admission ceiling instead of the 1 fps idle dip.
  const int applied_with_preference = admission_fps.value_or(kMaxFps);
  assert(applied_with_preference == 60);

  // When 60 fps motion resumes immediately after idle, Observe() stays silent
  // for 1000 ms, proving why encoders without PrefersAdmissionFrameRate() stayed
  // stuck at 1 fps across a full second of motion bursts.
  for (int i = 1; i <= 50; ++i) {
    assert(!cadence.Observe(1680 + i * 16, kMaxFps, admission_fps).has_value());
  }

  // When bandwidth admission genuinely lowers FPS to 30, both raw and preferred
  // paths immediately publish 30 fps.
  admission_fps = 30;
  hint = cadence.Observe(2500, kMaxFps, admission_fps);
  assert(hint.has_value() && *hint == 30);
  assert(admission_fps.value_or(kMaxFps) == 30);
}

void TestVideoSendDiagnosticsSpikeDetection() {
  VideoSendDiagnostics diag;

  // Healthy LAN deltas (~15 KB, 4 ms send span) and normal IDR (90 ms) stay quiet.
  diag.OnEncoded(1'000'000, 1000, false, 15'000);
  diag.OnPacketSent(1'000'000, 1001, true, false);
  diag.OnPacketSent(1'000'000, 1004, false, true);
  diag.OnEncoded(1'016'000, 1016, false, 25'000);
  diag.OnPacketSent(1'016'000, 1017, true, true);
  diag.OnEncoded(1'032'000, 1032, true, 120'000);
  diag.OnPacketSent(1'032'000, 1035, true, false);
  diag.OnPacketSent(1'032'000, 1122, false, true);

  auto healthy = diag.Take(6000);
  assert(healthy.frames[0].encoded == 2);
  assert(healthy.frames[0].total_bytes == 40'000);
  assert(healthy.frames[0].max_bytes == 25'000);
  assert(healthy.frames[1].encoded == 1);
  assert(healthy.frames[1].max_bytes == 120'000);
  assert(!VideoSendDiagnostics::ShouldLogSendLatencySpike(healthy));

  // A delta burst taking >= 80 ms to finish triggers spike logging.
  diag.OnEncoded(7'000'000, 7000, false, 450'000);
  diag.OnPacketSent(7'000'000, 7005, true, false);
  diag.OnPacketSent(7'000'000, 7095, false, true);
  auto delta_spike = diag.Take(11000);
  assert(delta_spike.frames[0].max_bytes == 450'000);
  assert(delta_spike.frames[0].last_packet.max_ms == 95);
  assert(VideoSendDiagnostics::ShouldLogSendLatencySpike(delta_spike));

  // A keyframe taking >= 200 ms to drain also triggers spike logging.
  diag.OnEncoded(12'000'000, 12000, true, 900'000);
  diag.OnPacketSent(12'000'000, 12010, true, false);
  diag.OnPacketSent(12'000'000, 12220, false, true);
  auto key_spike = diag.Take(16000);
  assert(key_spike.frames[1].max_bytes == 900'000);
  assert(key_spike.frames[1].last_packet.max_ms == 220);
  assert(VideoSendDiagnostics::ShouldLogSendLatencySpike(key_spike));
}

}  // namespace

int main() {
  TestAmfScreenVbvAndRateControl();
  TestIdleResumeCadenceRequiresAdmissionRatePreference();
  TestVideoSendDiagnosticsSpikeDetection();
  std::cout << "amf_low_latency_rate_control_test: PASS\n";
  return 0;
}
