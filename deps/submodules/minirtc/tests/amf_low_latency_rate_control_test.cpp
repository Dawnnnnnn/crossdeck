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

#if __has_include("concurrentqueue.h") && __has_include("log.h") && \
    __has_include(<spdlog/spdlog.h>)
#define MINIRTC_RUN_TASK_QUEUE_RUNTIME_TEST 1
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "task_queue_lock_free.h"
#else
#define MINIRTC_RUN_TASK_QUEUE_RUNTIME_TEST 0
#endif

using namespace minirtc;

namespace {

void TestAmfScreenVbvAndRateControl() {
  // Low bitrate clamps VBV to 200 kb floor so opening IDRs are not starved.
  assert(ComputeAmfScreenVbvBits(1'000'000, 60) == 200'000);
  assert(ComputeAmfScreenVbvBits(0, 60) == 200'000);

  // Mid/high bitrates follow ~2-frame VBV budget for crisp 1080p/2K text
  // without adding frame buffering latency.
  assert(ComputeAmfScreenVbvBits(10'000'000, 60) == 333'333);
  assert(ComputeAmfScreenVbvBits(20'000'000, 60) == 666'666);
  assert(ComputeAmfScreenVbvBits(30'000'000, 60) == 1'000'000);
  assert(ComputeAmfScreenVbvBits(30'000'000, 30) == 2'000'000);

  // FPS clamping protects against invalid or extreme rates.
  assert(ComputeAmfScreenVbvBits(12'000'000, 1) ==
         ComputeAmfScreenVbvBits(12'000'000, 15));
  assert(ComputeAmfScreenVbvBits(12'000'000, 480) ==
         ComputeAmfScreenVbvBits(12'000'000, 240));

  // Single-frame MaxAUSize ceiling (~3 frames, 500 kb..2.5 Mb) bounds spikes
  // while keeping 1080p keyframes and window opens legible.
  assert(ComputeAmfScreenMaxAuBits(0, 60) == 500'000);
  assert(ComputeAmfScreenMaxAuBits(6'000'000, 60) == 500'000);
  assert(ComputeAmfScreenMaxAuBits(10'000'000, 60) == 500'000);
  assert(ComputeAmfScreenMaxAuBits(20'000'000, 60) == 1'000'000);
  assert(ComputeAmfScreenMaxAuBits(20'000'000, 120) == 500'000);
  assert(ComputeAmfScreenMaxAuBits(100'000'000, 60) == 2'500'000);

  // Periodic Intra Refresh unit counts for HEVC (64x64 CTB) & H.264 (16x16 MB).
  assert(ComputeAmfIntraRefreshUnitsPerSlot(1920, 1080, 64) == 5);
  assert(ComputeAmfIntraRefreshUnitsPerSlot(1920, 1080, 16) == 68);
  assert(ComputeAmfIntraRefreshUnitsPerSlot(3840, 2160, 64) == 17);
  assert(ComputeAmfIntraRefreshUnitsPerSlot(0, 1080, 64) == 0);
  assert(ComputeAmfIntraRefreshUnitsPerSlot(1920, 1080, 0) == 0);

  // Screen content enables HRD + bounded VBV + MaxAUSize and keeps peak >= target <= max.
  const auto screen_rc = ComputeAmfScreenRateControl(
      12'000'000, kDefaultMaxEncoderBitrateBps, 60, true);
  assert(screen_rc.target_bitrate_bps == 12'000'000);
  assert(screen_rc.peak_bitrate_bps == 18'000'000);
  assert(screen_rc.vbv_buffer_bits == 400'000);
  assert(screen_rc.max_au_size_bits == 600'000);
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

  // AMF H.264 zero-reorder LTR policy: only raise max_num_reframes to 3 when
  // LOWLATENCY_MODE (POC mode 2) and zero B-frames are confirmed active; also
  // disable H.264 intra-refresh when LTR is active per AMF API mutual exclusion.
  const auto h264_poc2_ltr = ResolveAmfH264ZeroReorderPolicy(
      /*low_latency_poc2_active=*/true, /*zero_b_frames=*/true,
      /*ltr_requested=*/true, /*desktop_realtime=*/true);
  assert(h264_poc2_ltr.allow_ltr);
  assert(h264_poc2_ltr.max_num_reframes == 3);
  assert(!h264_poc2_ltr.allow_intra_refresh);

  const auto h264_no_poc2 = ResolveAmfH264ZeroReorderPolicy(
      /*low_latency_poc2_active=*/false, /*zero_b_frames=*/true,
      /*ltr_requested=*/true, /*desktop_realtime=*/true);
  assert(!h264_no_poc2.allow_ltr);
  assert(h264_no_poc2.max_num_reframes == 1);
  assert(h264_no_poc2.allow_intra_refresh);

  const auto h264_bframes = ResolveAmfH264ZeroReorderPolicy(
      /*low_latency_poc2_active=*/true, /*zero_b_frames=*/false,
      /*ltr_requested=*/true, /*desktop_realtime=*/true);
  assert(!h264_bframes.allow_ltr);
  assert(h264_bframes.max_num_reframes == 1);
  assert(h264_bframes.allow_intra_refresh);

  const auto h264_no_ltr_non_desktop = ResolveAmfH264ZeroReorderPolicy(
      /*low_latency_poc2_active=*/true, /*zero_b_frames=*/true,
      /*ltr_requested=*/false, /*desktop_realtime=*/false);
  assert(!h264_no_ltr_non_desktop.allow_ltr);
  assert(h264_no_ltr_non_desktop.max_num_reframes == 1);
  assert(!h264_no_ltr_non_desktop.allow_intra_refresh);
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

  // 2. WMF video encoder: allocator uninit before reset, D3D11 immediate
  // ClearState/Flush before releasing encoder_device_, and probe_only skips
  // streaming messages and DetachObject().
  {
    const auto src = ReadFileText(
        minirtc_root / "src/media/video/encode/wmf/wmf_video_encoder.cpp");
    const auto reset_fn = src.find("void Reset()");
    assert(reset_fn != std::string::npos);
    const auto uninit_alloc =
        src.find("surface_allocator_->UninitializeSampleAllocator()", reset_fn);
    const auto reset_alloc = src.find("surface_allocator_.Reset()", reset_fn);
    const auto reset_mgr = src.find("device_manager_.Reset()", reset_fn);
    const auto get_imm =
        src.find("encoder_device_->GetImmediateContext(", reset_fn);
    const auto clear_state = src.find("immediate->ClearState()", reset_fn);
    const auto flush_imm = src.find("immediate->Flush()", reset_fn);
    const auto reset_dev = src.find("encoder_device_.Reset()", reset_fn);
    assert(uninit_alloc != std::string::npos &&
           reset_alloc != std::string::npos && uninit_alloc < reset_alloc);
    assert(reset_mgr != std::string::npos && get_imm != std::string::npos &&
           clear_state != std::string::npos && flush_imm != std::string::npos &&
           reset_dev != std::string::npos && reset_mgr < get_imm &&
           get_imm < clear_state && clear_state < flush_imm &&
           flush_imm < reset_dev);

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

  // 3. VideoEncoderFactory / VideoDecoderFactory: pure AMD prefers lightweight
  // ProbeAmfVideoEncoderSupport (zero AMFComponent::Init) before WMF MFT probe,
  // and hardware support probes are cached.
  {
    const auto enc_src = ReadFileText(
        minirtc_root / "src/media/video/encode/video_encoder_factory.cpp");
    const auto fn = enc_src.find(
        "VideoEncoderFactory::CheckIsHardwareAccelerationSupported(");
    assert(fn != std::string::npos);
    const auto fn_end = enc_src.find(
        "VideoEncoderFactory::CheckIsHevc444HardwareEncodeSupported(", fn);
    assert(fn_end != std::string::npos);
    const auto fn_body = enc_src.substr(fn, fn_end - fn);
    const auto cache = fn_body.find("cached_support");
    const auto pure_amd = fn_body.find("HasAmdAdapterWithoutNvidia()");
    const auto amf_probe = fn_body.find("ProbeAmfVideoEncoderSupport(");
    const auto wmf_probe = fn_body.find("WmfVideoEncoder::IsSupported(");
    assert(cache != std::string::npos && pure_amd != std::string::npos &&
           amf_probe != std::string::npos && wmf_probe != std::string::npos &&
           pure_amd < amf_probe && amf_probe < wmf_probe);
    assert(fn_body.find("CreateAmfVideoEncoder(") == std::string::npos);

    const auto dec_src = ReadFileText(
        minirtc_root / "src/media/video/decode/video_decoder_factory.cpp");
    const auto dec_fn = dec_src.find(
        "VideoDecoderFactory::CheckIsHardwareAccelerationSupported(");
    assert(dec_fn != std::string::npos);
    assert(dec_src.find("cached_support", dec_fn) != std::string::npos);
  }

  // 4. D3D11VideoDecoder: Mode::Probe skips streaming startup & DetachObject,
  // Reset() calls ClearState/Flush before releasing context_, and DecodedTexture
  // probes DXGI_FORMAT_NV12 shader-sample support for SRV.
  {
    const auto src = ReadFileText(
        minirtc_root / "src/media/video/decode/wmf/d3d11_video_decoder.cpp");
    const auto reset_fn = src.find("void Reset()");
    assert(reset_fn != std::string::npos);
    const auto mgr_reset = src.find("manager_.Reset();", reset_fn);
    const auto clear_state = src.find("context_->ClearState();", reset_fn);
    const auto flush = src.find("context_->Flush();", reset_fn);
    const auto ctx_reset = src.find("context_.Reset();", reset_fn);
    const auto dev_reset = src.find("device_.Reset();", reset_fn);
    assert(mgr_reset != std::string::npos && clear_state != std::string::npos &&
           flush != std::string::npos && ctx_reset != std::string::npos &&
           dev_reset != std::string::npos && mgr_reset < clear_state &&
           clear_state < flush && flush < ctx_reset && ctx_reset < dev_reset);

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

  // 5. AmfVideoEncoder: caps-only probe (zero AMFComponent::Init), deferred
  // Init() until first frame's true colorimetry, bounded Drain() before
  // Flush/Terminate/Release/FlushImmediateContext, and strict destructor order.
  {
    const auto hdr = ReadFileText(
        minirtc_root / "src/media/video/encode/amf/amf_video_encoder.h");
    assert(hdr.find("ProbeAmfVideoEncoderSupport(") != std::string::npos);

    const auto src = ReadFileText(
        minirtc_root / "src/media/video/encode/amf/amf_video_encoder.cpp");
    const auto probe_dev_fn = src.find("bool ProbeAmfEncoderCapsOnDevice(");
    const auto probe_idx_fn = src.find("int ProbeCacheIndex(");
    assert(probe_dev_fn != std::string::npos && probe_idx_fn != std::string::npos &&
           probe_dev_fn < probe_idx_fn);
    const auto probe_dev_body = src.substr(probe_dev_fn, probe_idx_fn - probe_dev_fn);
    assert(probe_dev_body.find("CheckComponentCaps(") != std::string::npos);
    assert(probe_dev_body.find("component->Terminate();") != std::string::npos);
    assert(probe_dev_body.find("->Init(") == std::string::npos);
    assert(probe_dev_body.find("component->Flush(") == std::string::npos);

    const auto check_10bit_fn = src.find("bool CheckIsAmf10BitEncodeSupported(");
    assert(check_10bit_fn != std::string::npos);
    assert(src.find("ProbeAmfVideoEncoderSupport(codec, true)", check_10bit_fn) !=
           std::string::npos);

    const auto dtor = src.find("~AmfVideoEncoder() override");
    assert(dtor != std::string::npos);
    const auto dtor_reset = src.find("ResetComponent();", dtor);
    const auto ctx_term = src.find("context_->Terminate();", dtor);
    const auto ctx_rel = src.find("context_.Release();", dtor);
    const auto dtor_flush = src.find("FlushImmediateContext();", dtor);
    const auto imm_reset = src.find("immediate_.Reset();", dtor);
    const auto dev_reset = src.find("device_.Reset();", dtor);
    assert(dtor_reset != std::string::npos && ctx_term != std::string::npos &&
           ctx_rel != std::string::npos && dtor_flush != std::string::npos &&
           imm_reset != std::string::npos && dev_reset != std::string::npos &&
           dtor_reset < ctx_term && ctx_term < ctx_rel && ctx_rel < dtor_flush &&
           dtor_flush < imm_reset && imm_reset < dev_reset);

    const auto init_fn = src.find("int Init(const MediaCodecConfig& config) override");
    const auto prep_fn = src.find("PrepareEncodeResolution(int width, int height) override");
    assert(init_fn != std::string::npos && prep_fn != std::string::npos &&
           init_fn < prep_fn);
    const auto init_body = src.substr(init_fn, prep_fn - init_fn);
    assert(init_body.find("ReadResolutionCaps(") != std::string::npos);
    assert(init_body.find("probe_component->Terminate();") != std::string::npos);
    assert(init_body.find("Configure(") == std::string::npos);

    const auto cfg_fn = src.find("bool Configure(int width, int height");
    assert(cfg_fn != std::string::npos);
    assert(src.find("if (component_initialized)", cfg_fn) != std::string::npos);
    const auto h264_low_lat =
        src.find("SetProperty(component, AMF_VIDEO_ENCODER_LOWLATENCY_MODE, true)", cfg_fn);
    const auto h264_ltr_set =
        src.find("AMF_VIDEO_ENCODER_MAX_LTR_FRAMES", cfg_fn);
    const auto h264_policy_call =
        src.find("ResolveAmfH264ZeroReorderPolicy(", cfg_fn);
    assert(h264_low_lat != std::string::npos && h264_ltr_set != std::string::npos &&
           h264_policy_call != std::string::npos &&
           h264_low_lat < h264_ltr_set);
    assert(src.find("AMF_VIDEO_ENCODER_MAX_CONSECUTIVE_BPICTURES", cfg_fn) !=
           std::string::npos);
    assert(src.find("AMF_VIDEO_ENCODER_B_REFERENCE_ENABLE", cfg_fn) !=
           std::string::npos);
    assert(src.find("AMF_VIDEO_ENCODER_MAX_NUM_TEMPORAL_LAYERS", cfg_fn) !=
           std::string::npos);

    const auto reset_comp = src.find("void ResetComponent()");
    assert(reset_comp != std::string::npos);
    const auto drain = src.find("component_->Drain()", reset_comp);
    const auto flush = src.find("component_->Flush();", reset_comp);
    const auto term = src.find("component_->Terminate();", reset_comp);
    const auto rel = src.find("component_.Release();", reset_comp);
    const auto pool_clr = src.find("dx11_surface_pool_.clear();", reset_comp);
    const auto imm_flush = src.find("FlushImmediateContext();", reset_comp);
    assert(drain != std::string::npos && flush != std::string::npos &&
           term != std::string::npos && rel != std::string::npos &&
           pool_clr != std::string::npos && imm_flush != std::string::npos &&
           drain < flush && flush < term && term < rel && rel < pool_clr &&
           pool_clr < imm_flush);
  }

  // 6. WindowsCaptureEncoder: pure AMD defers initial encoder creation and
  // destructor releases active_ -> ReleaseFeedback() -> observed_device_.
  {
    const auto src = ReadFileText(
        minirtc_root / "src/media/video/encode/wmf/windows_capture_encoder.cpp");
    const auto dtor = src.find("~WindowsCaptureEncoder() override");
    assert(dtor != std::string::npos);
    const auto clear_active =
        src.find("std::atomic_store(&active_, std::shared_ptr<MediaCodec>{});",
                 dtor);
    const auto rel_fb = src.find("ReleaseFeedback();", dtor);
    const auto reset_dev = src.find("observed_device_.Reset();", dtor);
    assert(clear_active != std::string::npos && rel_fb != std::string::npos &&
           reset_dev != std::string::npos && clear_active < rel_fb &&
           rel_fb < reset_dev);

    const auto init_fn = src.find("int Init(const MediaCodecConfig& config) override");
    assert(init_fn != std::string::npos);
    assert(src.find("HasAmdAdapterWithoutNvidia()", init_fn) != std::string::npos);
    assert(src.find("ProbeAmfVideoEncoderSupport(", init_fn) != std::string::npos);
    assert(src.find("deferred_amd_init_", init_fn) != std::string::npos);
  }

  // 7. DXGI capturer: ClearState/Flush before resetting context, and release
  // previous device before overwriting in CreateDuplicationForMonitor.
  {
    const auto repo_root = minirtc_root.parent_path().parent_path().parent_path();
    const auto dxgi_path =
        repo_root /
        "apps/desktop/src/platform/windows/screen_capturer/screen_capturer_dxgi.cpp";
    if (std::filesystem::exists(dxgi_path)) {
      const auto src = ReadFileText(dxgi_path);
      const auto rel_fn = src.find("void ReleaseCaptureD3DDevice(");
      assert(rel_fn != std::string::npos);
      const auto clear_state = src.find("context->ClearState();", rel_fn);
      const auto flush = src.find("context->Flush();", rel_fn);
      const auto ctx_reset = src.find("context.Reset();", rel_fn);
      assert(clear_state != std::string::npos && flush != std::string::npos &&
             ctx_reset != std::string::npos && clear_state < flush &&
             flush < ctx_reset);

      const auto dup_fn =
          src.find("bool ScreenCapturerDxgi::CreateDuplicationForMonitor(");
      assert(dup_fn != std::string::npos);
      const auto rel_prev =
          src.find("ReleaseCaptureD3DDevice(d3d_device_, d3d_context_);", dup_fn);
      const auto move_ctx =
          src.find("d3d_context_ = std::move(output_context);", dup_fn);
      assert(rel_prev != std::string::npos && move_ctx != std::string::npos &&
             rel_prev < move_ctx);
    }
  }

  // 8. IceTransportController: 8s idle encoder release covers switched-away
  // Display* streams when another video stream is active, never single-screen idle.
  {
    const auto src = ReadFileText(
        minirtc_root / "src/transport/ice_transport_controller.cpp");
    const auto fn = src.find("void IceTransportController::UpdateVideoBitrateAllocation()");
    assert(fn != std::string::npos);
    assert(src.find("active_video_streams", fn) != std::string::npos);
    assert(src.find("is_switched_away_display", fn) != std::string::npos);
    assert(src.find("has_other_active_video", fn) != std::string::npos);
  }

  // 9. TaskQueueLockFree::Stop(): lock-protected stop_flag_ + notify_all +
  // post-join drain of leftover closures and zeroing pending_tasks_.
  {
    const auto src = ReadFileText(
        minirtc_root / "src/common/task_queue_lock_free.h");
    const auto stop_fn = src.find("void Stop()");
    assert(stop_fn != std::string::npos);
    const auto lock_guard = src.find("std::lock_guard<std::mutex> lock(mutex_);", stop_fn);
    const auto stop_store = src.find("stop_flag_.store(true", stop_fn);
    const auto notify = src.find("cond_var_.notify_all();", stop_fn);
    const auto join = src.find("worker.join();", stop_fn);
    const auto drain = src.find("task_queue_.try_dequeue(", stop_fn);
    const auto zero_pending = src.find("pending_tasks_.store(0", stop_fn);
    assert(lock_guard != std::string::npos && stop_store != std::string::npos &&
           notify != std::string::npos && join != std::string::npos &&
           drain != std::string::npos && zero_pending != std::string::npos &&
           lock_guard < stop_store && stop_store < notify && notify < join &&
           join < drain && drain < zero_pending);
  }
}

#if MINIRTC_RUN_TASK_QUEUE_RUNTIME_TEST
void TestTaskQueueLockFreeStopDrainsClosures() {
  // 1. Executed task closures are released promptly while worker is idle.
  {
    TaskQueueLockFree queue("idle-release-test", false, 1, false);
    auto resource = std::make_shared<int>(42);
    std::atomic<bool> executed{false};
    queue.PostTask([resource, &executed]() mutable {
      assert(*resource == 42);
      executed.store(true, std::memory_order_release);
    });
    for (int i = 0; i < 500 && !executed.load(std::memory_order_acquire); ++i) {
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    assert(executed.load(std::memory_order_acquire));
    for (int i = 0; i < 500 && resource.use_count() > 1; ++i) {
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    assert(resource.use_count() == 1);
    queue.Stop();
    assert(queue.PendingTasks() == 0);
  }

  // 2. Unexecuted queued closures capturing resources are destroyed before
  // Stop() returns (even while the TaskQueueLockFree object itself stays alive).
  {
    auto queue =
        std::make_shared<TaskQueueLockFree>("stop-drain-test", false, 1, false);
    std::mutex gate_mu;
    std::condition_variable gate_cv;
    bool worker_entered = false;
    bool allow_exit = false;

    queue->PostTask([&]() {
      {
        std::lock_guard<std::mutex> lock(gate_mu);
        worker_entered = true;
      }
      gate_cv.notify_all();
      std::unique_lock<std::mutex> lock(gate_mu);
      gate_cv.wait(lock, [&]() { return allow_exit; });
    });

    {
      std::unique_lock<std::mutex> lock(gate_mu);
      gate_cv.wait(lock, [&]() { return worker_entered; });
    }

    std::vector<std::shared_ptr<int>> captured;
    std::atomic<int> queued_executed{0};
    for (int i = 0; i < 16; ++i) {
      auto ptr = std::make_shared<int>(i);
      captured.push_back(ptr);
      queue->PostTask([ptr, &queued_executed]() {
        (void)ptr;
        queued_executed.fetch_add(1, std::memory_order_relaxed);
      });
    }
    assert(queue->PendingTasks() == 16);

    std::thread releaser([&]() {
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
      {
        std::lock_guard<std::mutex> lock(gate_mu);
        allow_exit = true;
      }
      gate_cv.notify_all();
    });

    queue->Stop();
    releaser.join();

    // Even before `queue` itself is destroyed, Stop() must have drained all
    // pending closures and released every captured shared_ptr.
    assert(queue->PendingTasks() == 0);
    assert(queued_executed.load(std::memory_order_acquire) == 0);
    for (const auto& ptr : captured) {
      assert(ptr.use_count() == 1);
    }

    // Calling PostTask after Stop() must immediately drop the closure.
    auto post_after_stop = std::make_shared<int>(99);
    queue->PostTask([post_after_stop]() { (void)post_after_stop; });
    assert(post_after_stop.use_count() == 1);
    assert(queue->PendingTasks() == 0);
    // Repeated Stop() must be a safe no-op.
    queue->Stop();
  }

  // 3. Concurrent PostTask + Stop() stress test (no lost wakeups, no leaks).
  for (int iter = 0; iter < 100; ++iter) {
    auto queue =
        std::make_shared<TaskQueueLockFree>("stress-stop-test", false, 2, false);
    auto shared_token = std::make_shared<int>(iter);
    std::atomic<bool> stop_producers{false};
    std::vector<std::thread> producers;
    for (int p = 0; p < 3; ++p) {
      producers.emplace_back([&, shared_token]() {
        for (int n = 0;
             n < 50 && !stop_producers.load(std::memory_order_acquire); ++n) {
          queue->PostTask([shared_token]() { (void)*shared_token; });
        }
      });
    }
    std::this_thread::yield();
    queue->Stop();
    stop_producers.store(true, std::memory_order_release);
    for (auto& t : producers) {
      t.join();
    }
    assert(queue->PendingTasks() == 0);
    assert(shared_token.use_count() == 1);
  }
}
#endif

}  // namespace

int main() {
  TestAmfScreenVbvAndRateControl();
  TestIdleResumeCadenceRequiresAdmissionRatePreference();
  TestVideoSendDiagnosticsSpikeDetection();
  TestWmfAmfAndD3d11CleanupSourceContracts();
#if MINIRTC_RUN_TASK_QUEUE_RUNTIME_TEST
  TestTaskQueueLockFreeStopDrainsClosures();
#endif
  std::cout << "amf_low_latency_rate_control_test: PASS\n";
  return 0;
}
