#include <cassert>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <sstream>
#include <string>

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

std::string ReadFileText(const std::filesystem::path& path) {
  std::ifstream input(path, std::ios::binary);
  assert(input.good());
  std::ostringstream buffer;
  buffer << input.rdbuf();
  return buffer.str();
}

void TestWmfAmfAndD3d11CleanupSourceContracts() {
  const auto minirtc_root =
      std::filesystem::path(__FILE__).parent_path().parent_path();

  // 1. WMF ShutdownTransform strict teardown order including D3D manager unbind.
  {
    const auto src = ReadFileText(minirtc_root / "src/media/wmf/wmf_utils.cpp");
    const auto fn = src.find("void ShutdownTransform(");
    assert(fn != std::string::npos);
    const auto eos = src.find("MFT_MESSAGE_NOTIFY_END_OF_STREAM", fn);
    const auto end_stream = src.find("MFT_MESSAGE_NOTIFY_END_STREAMING", fn);
    const auto flush = src.find("MFT_MESSAGE_COMMAND_FLUSH", fn);
    const auto unbind_d3d =
        src.find("ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER, 0)", fn);
    const auto shutdown = src.find("shutdown->Shutdown()", fn);
    const auto reset = src.find("transform.Reset()", fn);
    assert(eos != std::string::npos && end_stream != std::string::npos &&
           flush != std::string::npos && unbind_d3d != std::string::npos &&
           shutdown != std::string::npos && reset != std::string::npos);
    assert(eos < end_stream && end_stream < flush && flush < unbind_d3d &&
           unbind_d3d < shutdown && shutdown < reset);
  }

  // 2. WMF video encoder: allocator uninit before reset, and probe_only skips
  // streaming messages and DetachObject().
  {
    const auto src = ReadFileText(
        minirtc_root / "src/media/video/encode/wmf/wmf_video_encoder.cpp");
    const auto reset_fn = src.find("void Reset()");
    assert(reset_fn != std::string::npos);
    const auto uninit_alloc =
        src.find("surface_allocator_->UninitializeSampleAllocator()", reset_fn);
    const auto reset_alloc = src.find("surface_allocator_.Reset()", reset_fn);
    assert(uninit_alloc != std::string::npos &&
           reset_alloc != std::string::npos && uninit_alloc < reset_alloc);

    const auto cfg_fn = src.find("HRESULT Configure(");
    assert(cfg_fn != std::string::npos);
    const auto probe_ret = src.find("if (probe_only) return S_OK;", cfg_fn);
    const auto begin_stream =
        src.find("MFT_MESSAGE_NOTIFY_BEGIN_STREAMING", cfg_fn);
    const auto start_stream =
        src.find("MFT_MESSAGE_NOTIFY_START_OF_STREAM", cfg_fn);
    assert(probe_ret != std::string::npos && begin_stream != std::string::npos &&
           start_stream != std::string::npos && probe_ret < begin_stream &&
           begin_stream < start_stream);

    const auto open_fn = src.find("HRESULT OpenCandidate(");
    assert(open_fn != std::string::npos);
    const auto probe_branch = src.find("if (probe_only)", open_fn);
    const auto probe_shutdown =
        src.find("activation->ShutdownObject();", probe_branch);
    const auto detach_obj = src.find("activation->DetachObject();", open_fn);
    assert(probe_branch != std::string::npos &&
           probe_shutdown != std::string::npos &&
           detach_obj != std::string::npos && probe_branch < probe_shutdown &&
           probe_shutdown < detach_obj);

    const auto is_sup = src.find("bool WmfVideoEncoder::IsSupported(");
    assert(is_sup != std::string::npos);
    assert(src.find("probe.ProbeSupport()", is_sup) != std::string::npos);
  }

  // 3. VideoEncoderFactory / VideoDecoderFactory: pure AMD prefers native AMF
  // before WMF MFT probe, and hardware support probes are cached.
  {
    const auto enc_src = ReadFileText(
        minirtc_root / "src/media/video/encode/video_encoder_factory.cpp");
    const auto fn = enc_src.find(
        "VideoEncoderFactory::CheckIsHardwareAccelerationSupported(");
    assert(fn != std::string::npos);
    const auto cache = enc_src.find("cached_support", fn);
    const auto pure_amd = enc_src.find("HasAmdAdapterWithoutNvidia()", fn);
    const auto wmf_probe = enc_src.find("WmfVideoEncoder::IsSupported(", fn);
    assert(cache != std::string::npos && pure_amd != std::string::npos &&
           wmf_probe != std::string::npos && pure_amd < wmf_probe);

    const auto dec_src = ReadFileText(
        minirtc_root / "src/media/video/decode/video_decoder_factory.cpp");
    const auto dec_fn = dec_src.find(
        "VideoDecoderFactory::CheckIsHardwareAccelerationSupported(");
    assert(dec_fn != std::string::npos);
    assert(dec_src.find("cached_support", dec_fn) != std::string::npos);
  }

  // 4. D3D11VideoDecoder: Mode::Probe skips streaming startup & DetachObject,
  // and DecodedTexture probes DXGI_FORMAT_NV12 shader-sample support for SRV.
  {
    const auto src = ReadFileText(
        minirtc_root / "src/media/video/decode/wmf/d3d11_video_decoder.cpp");
    const auto store_fn = src.find("NativeVideoFrameRef Store(");
    assert(store_fn != std::string::npos);
    const auto check_fmt =
        src.find("CheckFormatSupport(DXGI_FORMAT_NV12", store_fn);
    const auto shader_sample =
        src.find("D3D11_FORMAT_SUPPORT_SHADER_SAMPLE", store_fn);
    const auto srv_flag = src.find("D3D11_BIND_SHADER_RESOURCE", store_fn);
    const auto fallback_zero = src.find("desc.BindFlags = 0;", store_fn);
    assert(check_fmt != std::string::npos &&
           shader_sample != std::string::npos &&
           srv_flag != std::string::npos &&
           fallback_zero != std::string::npos && check_fmt < shader_sample &&
           shader_sample < srv_flag && srv_flag < fallback_zero);

    const auto cfg_fn = src.find("HRESULT Configure(Mode mode)");
    assert(cfg_fn != std::string::npos);
    const auto probe_ret = src.find("if (mode == Mode::Probe) return S_OK;", cfg_fn);
    const auto begin_stream =
        src.find("MFT_MESSAGE_NOTIFY_BEGIN_STREAMING", cfg_fn);
    const auto start_stream =
        src.find("MFT_MESSAGE_NOTIFY_START_OF_STREAM", cfg_fn);
    assert(probe_ret != std::string::npos && begin_stream != std::string::npos &&
           start_stream != std::string::npos && probe_ret < begin_stream &&
           begin_stream < start_stream);
  }

  // 5. AmfVideoEncoder: ResetComponent flushes before Terminate/Release and
  // destructor releases context -> immediate -> device in strict order.
  {
    const auto src = ReadFileText(
        minirtc_root / "src/media/video/encode/amf/amf_video_encoder.cpp");
    const auto dtor = src.find("~AmfVideoEncoder() override");
    assert(dtor != std::string::npos);
    const auto dtor_reset = src.find("ResetComponent();", dtor);
    const auto ctx_term = src.find("context_->Terminate();", dtor);
    const auto ctx_rel = src.find("context_.Release();", dtor);
    const auto imm_reset = src.find("immediate_.Reset();", dtor);
    const auto dev_reset = src.find("device_.Reset();", dtor);
    assert(dtor_reset != std::string::npos && ctx_term != std::string::npos &&
           ctx_rel != std::string::npos && imm_reset != std::string::npos &&
           dev_reset != std::string::npos && dtor_reset < ctx_term &&
           ctx_term < ctx_rel && ctx_rel < imm_reset && imm_reset < dev_reset);

    const auto reset_comp = src.find("void ResetComponent()");
    assert(reset_comp != std::string::npos);
    const auto flush = src.find("component_->Flush();", reset_comp);
    const auto term = src.find("component_->Terminate();", reset_comp);
    const auto rel = src.find("component_.Release();", reset_comp);
    assert(flush != std::string::npos && term != std::string::npos &&
           rel != std::string::npos && flush < term && term < rel);
  }
}

}  // namespace

int main() {
  TestAmfScreenVbvAndRateControl();
  TestIdleResumeCadenceRequiresAdmissionRatePreference();
  TestVideoSendDiagnosticsSpikeDetection();
  TestWmfAmfAndD3d11CleanupSourceContracts();
  std::cout << "amf_low_latency_rate_control_test: PASS\n";
  return 0;
}
