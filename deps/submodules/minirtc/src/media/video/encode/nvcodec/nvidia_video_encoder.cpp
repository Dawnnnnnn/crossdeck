#include "nvidia_video_encoder.h"

#include <algorithm>
#include <chrono>

#include "log.h"
#include "../h26x_bitstream.h"
#include "video_encoder_factory.h"
#ifdef _WIN32
#include "nv_encoder_d3d11.h"
#endif

// #define SAVE_RECEIVED_NV12_STREAM
// #define SAVE_ENCODED_H264_STREAM

namespace minirtc {
namespace {

static_assert(kDesktopRefineMinBitrateBps == MINIRTC_MIN_BITRATE,
              "Desktop refinement bitrate floor must match MINIRTC_MIN_BITRATE");

NvencDesktopCodec ToDesktopCodec(VideoCodecType codec) {
  switch (codec) {
    case VideoCodecType::H264:
      return NvencDesktopCodec::kH264;
    case VideoCodecType::H265:
      return NvencDesktopCodec::kH265;
    case VideoCodecType::AV1:
      return NvencDesktopCodec::kAv1;
  }
  return NvencDesktopCodec::kH264;
}

void ConfigureVuiColorimetry(NV_ENC_CONFIG_H264_VUI_PARAMETERS& vui,
                             const VideoColorInfo& color) {
  const auto spec =
      ComputeNvencVuiColorSpec(color.matrix, color.range, color.transfer);
  vui.videoSignalTypePresentFlag = 1;
  vui.videoFormat = NV_ENC_VUI_VIDEO_FORMAT_UNSPECIFIED;
  vui.videoFullRangeFlag = spec.full_range_flag;
  vui.colourDescriptionPresentFlag = 1;
  vui.colourPrimaries =
      static_cast<NV_ENC_VUI_COLOR_PRIMARIES>(spec.color_primaries);
  vui.transferCharacteristics =
      static_cast<NV_ENC_VUI_TRANSFER_CHARACTERISTIC>(
          spec.transfer_characteristics);
  vui.colourMatrix =
      static_cast<NV_ENC_VUI_MATRIX_COEFFS>(spec.matrix_coeffs);
}

void ConfigureAv1Colorimetry(NV_ENC_CONFIG_AV1& av1,
                             const VideoColorInfo& color) {
  const auto spec =
      ComputeNvencVuiColorSpec(color.matrix, color.range, color.transfer);
  av1.colorPrimaries =
      static_cast<NV_ENC_VUI_COLOR_PRIMARIES>(spec.color_primaries);
  av1.transferCharacteristics =
      static_cast<NV_ENC_VUI_TRANSFER_CHARACTERISTIC>(
          spec.transfer_characteristics);
  av1.matrixCoefficients =
      static_cast<NV_ENC_VUI_MATRIX_COEFFS>(spec.matrix_coeffs);
  av1.colorRange = spec.full_range_flag;
}

const char* MatrixLabel(MiniRtcColorMatrix matrix) {
  if (matrix == MiniRtcColorMatrixBt2020) return "BT.2020";
  if (matrix == MiniRtcColorMatrixBt709) return "BT.709";
  return "BT.601";
}

const char* TransferLabel(MiniRtcColorTransfer transfer) {
  if (transfer == MiniRtcColorTransferPqSt2084) return "PQ-ST2084";
  if (transfer == MiniRtcColorTransferHlg) return "HLG";
  return "SDR";
}

void ConfigureDesktopBuffer(NV_ENC_RC_PARAMS& rc, uint32_t fps,
                            MiniRtcVideoDegradationPreference preference) {
  // Keep VBV tight (1.5 frames default, 2.5 frames in MaintainResolution) with
  // a 25 KB floor and 1/6 s ceiling so interactive text stays crisp during
  // scrolls/window opens without bursting the pacer. NVENC uses bits.
  rc.vbvBufferSize = ComputeDesktopVbvBits(rc.averageBitRate, fps, preference);
  rc.vbvInitialDelay = rc.vbvBufferSize;
}

// Only sampled at idle cadence. A change vetoes refinement before the first
// scroll after a pause. Never read back a GPU surface for this hint.
uint64_t IdleSignature(const RawFrame& frame) {
  const uint8_t* y = frame.Buffer();
  size_t stride = frame.Width();
  if (const auto* native = frame.NativeFrame()) {
    if (native->type != MiniRtcNativeVideoFrameCpuNv12)
      return reinterpret_cast<uintptr_t>(native->owner);
    y = native->payload.cpu_nv12.y_plane;
    stride = native->payload.cpu_nv12.y_stride;
  }
  if (!y || frame.Width() == 0 || frame.Height() == 0) return 0;
  uint64_t hash = 0;
  for (int row = 0; row < 18; ++row) {
    const auto* line = y + (row * frame.Height() / 18) * stride;
    for (int col = 0; col < 32; ++col)
      hash = hash * 131 + line[col * frame.Width() / 32];
  }
  return hash;
}

}  // namespace

NvidiaVideoEncoder::NvidiaVideoEncoder(std::shared_ptr<SystemClock> clock,
                                     VideoCodecType codec)
    : clock_(std::move(clock)),
      codec_(codec), codec_guid_(NvEncoderGuid(codec)) {}
NvidiaVideoEncoder::~NvidiaVideoEncoder() {
#ifdef SAVE_RECEIVED_NV12_STREAM
  if (file_nv12_) {
    fflush(file_nv12_);
    fclose(file_nv12_);
    file_nv12_ = nullptr;
  }
#endif

#ifdef SAVE_ENCODED_H264_STREAM
  if (file_h264_) {
    fflush(file_h264_);
    fclose(file_h264_);
    file_h264_ = nullptr;
  }
#endif

  if (nv12_data_) {
    free(nv12_data_);
    nv12_data_ = nullptr;
  }

  ReleaseEncoderResources();
}

void NvidiaVideoEncoder::ReleaseEncoderResources() {
#if SPDLOG_ACTIVE_LEVEL <= SPDLOG_LEVEL_DEBUG
  last_upload_us_.store(-1, std::memory_order_relaxed);
#endif
  if (encoder_) {
    encoder_->DestroyEncoder();
    delete encoder_;
    encoder_ = nullptr;
#ifdef _WIN32
    directx_ = nullptr;
#endif
  }

  if (cuda_context_) {
    cuCtxDestroy_ld(cuda_context_);
    cuda_context_ = nullptr;
  }
  active_chroma_444_.store(false, std::memory_order_release);
  active_hdr_10bit_.store(false, std::memory_order_release);
  ltr_enabled_.store(false, std::memory_order_release);
  qp_delta_map_enabled_ = false;
  {
    std::lock_guard<std::mutex> lk(ltr_mutex_);
    ltr_controller_.SetEnabled(false);
  }
  buffer_format_ = NV_ENC_BUFFER_FORMAT::NV_ENC_BUFFER_FORMAT_NV12;
}

int NvidiaVideoEncoder::Init(const MediaCodecConfig& config) {
  initial_config_ = config;
  active_color_ = {};
  chroma_444_disabled_ = false;
  hdr_10bit_disabled_ = false;
#ifdef _WIN32
  if (InitBackend(config, true) == 0) return 0;
#endif
  return InitBackend(config, false);
}

bool NvidiaVideoEncoder::UsesDesktopFrameBudget() const {
  return (codec_ == VideoCodecType::H264 || codec_ == VideoCodecType::H265) &&
         initial_config_.video_content_type == MiniRtcVideoContentTypeScreenContent;
}

int NvidiaVideoEncoder::InitBackend(const MediaCodecConfig& config,
                                    [[maybe_unused]] bool use_directx,
                                    bool allow_444, bool allow_10bit,
                                    bool allow_aq, bool allow_ltr,
                                    bool allow_qp_map) {
  frame_width_ = config.init_width;
  frame_height_ = config.init_height;
  key_frame_interval_ = config.key_frame_interval;
  max_bitrate_ = config.max_bitrate;
  average_bitrate_ = ClampEncoderTargetBitrate(
      config.average_bitrate, static_cast<int>(max_bitrate_));
  admission_fps_ = max_fps_ = config.max_frame_rate;
  max_delta_qp_ = ComputeDesktopMotionDeltaQp(
      config.video_degradation_preference, average_bitrate_);
  detail_state_.Reset();
  active_chroma_444_.store(false, std::memory_order_release);
  active_hdr_10bit_.store(false, std::memory_order_release);
  buffer_format_ = NV_ENC_BUFFER_FORMAT::NV_ENC_BUFFER_FORMAT_NV12;

  const NvencDesktopCodec desktop_codec = ToDesktopCodec(codec_);
  const bool want_hdr_10bit =
      allow_10bit && !hdr_10bit_disabled_ && config.video_hdr_10bit;
  const bool attempt_10bit =
      want_hdr_10bit &&
      (codec_ == VideoCodecType::H265 || codec_ == VideoCodecType::AV1);
  if (want_hdr_10bit && !attempt_10bit) {
    hdr_10bit_disabled_ = true;
    ResetHdrColorToSdr(active_color_);
    LOG_WARN("NVENC HDR 10-bit requested for unsupported codec {}; falling back to 8-bit SDR",
             GetEncoderName());
  }

  // HDR 10-bit and 4:4:4 chroma are mutually exclusive.
  const MiniRtcVideoChromaFormat requested_chroma =
      (!attempt_10bit && allow_444 && !chroma_444_disabled_)
          ? config.video_chroma_format
          : static_cast<MiniRtcVideoChromaFormat>(MiniRtcVideoChroma420);
  const bool attempt_444 =
      requested_chroma == MiniRtcVideoChroma444 &&
      codec_ == VideoCodecType::H265 && use_directx;
  if (requested_chroma == MiniRtcVideoChroma444 && !attempt_444) {
    chroma_444_disabled_ = true;
    LOG_WARN(
        "NVENC 4:4:4 chroma requested for {} (directx={}); falling back to "
        "4:2:0 NV12",
        GetEncoderName(), use_directx);
  }

  // P2 preserves sharper scrolling text for desktop H.264 (<= 60 fps). Keep
  // H.265, AV1, and high refresh rates (> 60 fps) on P1 for minimum encode
  // latency and jitter.
  const bool use_p2 = ShouldUseDesktopP2Preset(
      desktop_codec, config.UseDesktopRealtimeRateControl(), max_fps_);
  preset_guid_ = use_p2 ? NV_ENC_PRESET_P2_GUID : NV_ENC_PRESET_P1_GUID;
  tuning_info_ = NV_ENC_TUNING_INFO::NV_ENC_TUNING_INFO_ULTRA_LOW_LATENCY;

  try {
    if (LoadNvEncodeApi() != 0) return -1;
#ifdef _WIN32
    if (use_directx) {
      const NV_ENC_BUFFER_FORMAT d3d11_format =
          attempt_10bit ? NV_ENC_BUFFER_FORMAT_YUV420_10BIT
                        : (attempt_444 ? NV_ENC_BUFFER_FORMAT_AYUV
                                       : NV_ENC_BUFFER_FORMAT_NV12);
      directx_ =
          NvEncoderD3D11::Create(frame_width_, frame_height_, d3d11_format)
              .release();
      if (!directx_) {
        if (attempt_10bit) {
          hdr_10bit_disabled_ = true;
          ResetHdrColorToSdr(active_color_);
          LOG_WARN(
              "NVENC D3D11 P010 10-bit session open failed; falling back to "
              "8-bit NV12");
          return InitBackend(config, use_directx, allow_444, false, allow_aq);
        }
        if (attempt_444) {
          chroma_444_disabled_ = true;
          LOG_WARN(
              "NVENC D3D11 AYUV 4:4:4 session open failed; falling back to "
              "4:2:0 NV12");
          return InitBackend(config, use_directx, false, allow_10bit, allow_aq);
        }
        return -1;
      }
      encoder_ = directx_;
      if (attempt_10bit) {
        const bool hw_10bit =
            encoder_->GetCapabilityValue(codec_guid_,
                                         NV_ENC_CAPS_SUPPORT_10BIT_ENCODE) != 0;
        const bool hw_p010 = encoder_->SupportsCodec(
            codec_guid_, NV_ENC_BUFFER_FORMAT_YUV420_10BIT);
        const auto bit_decision = ResolveNvenc10BitMode(
            desktop_codec, true, hw_10bit, hw_p010);
        if (!bit_decision.use_10bit) {
          hdr_10bit_disabled_ = true;
          ResetHdrColorToSdr(active_color_);
          LOG_WARN(
              "NVENC GPU lacks {} 10-bit support (cap={}, p010={}); falling "
              "back to 8-bit NV12",
              VideoCodecMime(codec_), hw_10bit, hw_p010);
          ReleaseEncoderResources();
          return InitBackend(config, use_directx, allow_444, false, allow_aq);
        }
        active_hdr_10bit_.store(true, std::memory_order_release);
        buffer_format_ = NV_ENC_BUFFER_FORMAT_YUV420_10BIT;
        if (!active_color_.IsHdr()) {
          active_color_ = VideoColorInfo::Hdr10Default(false);
        }
      } else if (attempt_444) {
        const bool hw_yuv444 =
            encoder_->GetCapabilityValue(NV_ENC_CODEC_HEVC_GUID,
                                         NV_ENC_CAPS_SUPPORT_YUV444_ENCODE) !=
            0;
        const bool hw_ayuv = encoder_->SupportsCodec(NV_ENC_CODEC_HEVC_GUID,
                                                     NV_ENC_BUFFER_FORMAT_AYUV);
        const auto chroma_decision = ResolveNvencHevcChromaMode(
            desktop_codec, requested_chroma, true, hw_yuv444, hw_ayuv);
        if (!chroma_decision.use_444) {
          chroma_444_disabled_ = true;
          LOG_WARN(
              "NVENC GPU lacks HEVC 4:4:4 support (yuv444_cap={}, ayuv={}); "
              "falling back to 4:2:0 NV12",
              hw_yuv444, hw_ayuv);
          ReleaseEncoderResources();
          return InitBackend(config, use_directx, false, allow_10bit, allow_aq);
        }
        active_chroma_444_.store(true, std::memory_order_release);
        buffer_format_ = NV_ENC_BUFFER_FORMAT_AYUV;
      }
    } else
#endif
    {
      if (!CudaInitializer::Init()) return -1;
      int num_of_gpu = 0;
      if (cuDeviceGetCount_ld(&num_of_gpu) != CUDA_SUCCESS) return -1;
      if (index_of_gpu_ < 0 || index_of_gpu_ >= num_of_gpu) {
        LOG_ERROR("CUDA device {} unavailable ({} devices)", index_of_gpu_, num_of_gpu);
        return -1;
      }

      if (cuDeviceGet_ld(&cuda_device_, index_of_gpu_) != CUDA_SUCCESS) return -1;
      char device_name[80]{};
      cuDeviceGetName_ld(device_name, sizeof(device_name), cuda_device_);
      LOG_INFO("{} using [{}], preset {}, ultra-low latency", GetEncoderName(),
               device_name, use_p2 ? "P2" : "P1");
      if (cuCtxCreate_ld(&cuda_context_, 0, cuda_device_) != CUDA_SUCCESS) return -1;

      const NV_ENC_BUFFER_FORMAT cuda_format =
          attempt_10bit ? NV_ENC_BUFFER_FORMAT_YUV420_10BIT
                        : NV_ENC_BUFFER_FORMAT_NV12;
      encoder_ = new NvEncoderCuda(cuda_context_, frame_width_, frame_height_,
                                   cuda_format, 0, false, false);
      if (attempt_10bit) {
        const bool hw_10bit =
            encoder_->GetCapabilityValue(codec_guid_,
                                         NV_ENC_CAPS_SUPPORT_10BIT_ENCODE) != 0;
        const bool hw_p010 = encoder_->SupportsCodec(
            codec_guid_, NV_ENC_BUFFER_FORMAT_YUV420_10BIT);
        const auto bit_decision = ResolveNvenc10BitMode(
            desktop_codec, true, hw_10bit, hw_p010);
        if (!bit_decision.use_10bit) {
          hdr_10bit_disabled_ = true;
          ResetHdrColorToSdr(active_color_);
          ReleaseEncoderResources();
          return InitBackend(config, use_directx, allow_444, false, allow_aq);
        }
        active_hdr_10bit_.store(true, std::memory_order_release);
        buffer_format_ = NV_ENC_BUFFER_FORMAT_YUV420_10BIT;
        if (!active_color_.IsHdr()) {
          active_color_ = VideoColorInfo::Hdr10Default(false);
        }
      }
    }

    NV_ENC_INITIALIZE_PARAMS init_params = {NV_ENC_INITIALIZE_PARAMS_VER};
    NV_ENC_CONFIG encodeConfig = {NV_ENC_CONFIG_VER};
    init_params.encodeConfig = &encodeConfig;
    encoder_->CreateDefaultEncoderParams(&init_params, codec_guid_,
                                         preset_guid_, tuning_info_);

    const VideoResolutionLimits limits{
        encoder_->GetCapabilityValue(codec_guid_, NV_ENC_CAPS_WIDTH_MAX),
        encoder_->GetCapabilityValue(codec_guid_, NV_ENC_CAPS_HEIGHT_MAX)};
    const auto [width, height] =
        FitVideoResolution(config.init_width, config.init_height, 0, 0, limits);
    if (width == 0 || height == 0)
      NVENC_THROW_ERROR("Invalid NVENC resolution limits or input size",
                        NV_ENC_ERR_UNSUPPORTED_PARAM);
    resolution_limits_ = limits;
    frame_width_ = width;
    frame_height_ = height;
    // frame_width_min_ = encoder_->GetCapabilityValue(codec_guid_,
    //                                                 NV_ENC_CAPS_WIDTH_MIN);
    // frame_height_min_ = encoder_->GetCapabilityValue(codec_guid_,
    //                                                  NV_ENC_CAPS_HEIGHT_MIN);
    encode_level_max_ = encoder_->GetCapabilityValue(codec_guid_,
                                                     NV_ENC_CAPS_LEVEL_MAX);
    encode_level_min_ = encoder_->GetCapabilityValue(codec_guid_,
                                                     NV_ENC_CAPS_LEVEL_MIN);
    support_dynamic_resolution_ = encoder_->GetCapabilityValue(
        codec_guid_, NV_ENC_CAPS_SUPPORT_DYN_RES_CHANGE);
    support_dynamic_bitrate_ = encoder_->GetCapabilityValue(
        codec_guid_, NV_ENC_CAPS_SUPPORT_DYN_BITRATE_CHANGE);

    init_params.darWidth = init_params.encodeWidth = frame_width_;
    init_params.darHeight = init_params.encodeHeight = frame_height_;
    init_params.frameRateNum = max_fps_;
    init_params.frameRateDen = 1;
    // must set max encode width and height otherwise will get crash when try to
    // reconfigure the resolution
    init_params.maxEncodeWidth = limits.max_width;
    init_params.maxEncodeHeight = limits.max_height;
#ifdef _WIN32
    if (directx_) {
      // NVENC reserves driver surfaces for this envelope, irrespective of the
      // size of the registered input texture. Grow it only for a larger source.
      init_params.maxEncodeWidth = frame_width_;
      init_params.maxEncodeHeight = frame_height_;
    }
#endif
    const bool desktop = initial_config_.video_content_type ==
                         MiniRtcVideoContentTypeScreenContent;
    const bool single_pass = initial_config_.UseDesktopRealtimeRateControl();
    // On desktop realtime streams, use infinite GOP plus Periodic Intra Refresh
    // (when supported by the GPU) so steady-state streaming never stalls on
    // periodic unrequested giant IDRs, while ForceIdr() still emits immediate
    // recovery keyframes on FIR or resolution change.
    encodeConfig.gopLength =
        single_pass ? NVENC_INFINITE_GOPLENGTH : key_frame_interval_;
    encodeConfig.frameIntervalP = 1;
    encodeConfig.rcParams.rateControlMode = NV_ENC_PARAMS_RC_CBR;
    // encodeConfig.rcParams.constQP.qpIntra = 20;
    // encodeConfig.rcParams.constQP.qpInterP = 23;
    // encodeConfig.rcParams.constQP.qpInterB = 25;
    const auto aq_config =
        ComputeNvencAqConfig(desktop_codec, single_pass, allow_aq);
    if (desktop) {
      encodeConfig.rcParams.multiPass = single_pass ? NV_ENC_MULTI_PASS_DISABLED
                                                   : NV_ENC_TWO_PASS_QUARTER_RESOLUTION;
      LOG_INFO("{}: {} for desktop {}x{} at {} fps, preset {}, spatial AQ {} (strength={})",
               GetEncoderName(),
               single_pass ? "single-pass CBR" : "two-pass CBR (quarter resolution)",
               frame_width_, frame_height_, max_fps_, use_p2 ? "P2" : "P1",
               aq_config.enable_aq ? "on" : "off", aq_config.aq_strength);
    }
    encodeConfig.rcParams.enableAQ = aq_config.enable_aq;
    encodeConfig.rcParams.aqStrength = aq_config.aq_strength;
    encodeConfig.rcParams.enableTemporalAQ =
        aq_config.allow_temporal_aq &&
        encoder_->GetCapabilityValue(codec_guid_, NV_ENC_CAPS_SUPPORT_TEMPORAL_AQ) != 0;
    encodeConfig.rcParams.enableMinQP = 1;
    encodeConfig.rcParams.enableMaxQP = 1;
    const auto min_qp = ComputeDesktopMinQp(
        initial_config_.video_degradation_preference, desktop);
    encodeConfig.rcParams.minQP.qpIntra = min_qp.qp_intra;
    encodeConfig.rcParams.minQP.qpInterP = min_qp.qp_inter_p;
    encodeConfig.rcParams.minQP.qpInterB = min_qp.qp_inter_b;
    encodeConfig.rcParams.maxQP.qpIntra = 35;
    encodeConfig.rcParams.maxQP.qpInterP = 37;
    encodeConfig.rcParams.maxQP.qpInterB = 40;

    encodeConfig.rcParams.averageBitRate = average_bitrate_;
    encodeConfig.rcParams.vbvBufferSize = 0;
    encodeConfig.rcParams.maxBitRate = average_bitrate_;
    encodeConfig.rcParams.vbvInitialDelay = 0;
    if (UsesDesktopFrameBudget()) {
      // At 4K the normal 35/37 caps force even CBR to spend hundreds of
      // milliseconds on a single refresh or scroll. Below 4K (e.g. 1080p/1440p),
      // MaintainResolution tightens Intra/Inter maxQP at healthy bitrates for
      // crisp text while smoothly relaxing back at low bitrates to avoid stalls.
      encodeConfig.rcParams.maxQP.qpIntra = ComputeDesktopMaxIntraQp(
          desktop_codec, frame_width_, frame_height_,
          initial_config_.video_degradation_preference, average_bitrate_);
      encodeConfig.rcParams.maxQP.qpInterP = max_delta_qp_;
      ConfigureDesktopBuffer(encodeConfig.rcParams, max_fps_,
                             initial_config_.video_degradation_preference);
    }
    encodeConfig.rcParams.enableLookahead = 0;
    encodeConfig.rcParams.lookaheadDepth = 0;
    if (codec_ != VideoCodecType::AV1) {
      // Signal zero reordering delay (num_reorder_frames=0) in VUI so decoders
      // emit frames immediately without DPB reordering delay.
      encodeConfig.rcParams.zeroReorderDelay = 1;
    }
    const bool enable_intra_refresh =
        single_pass &&
        encoder_->GetCapabilityValue(codec_guid_,
                                     NV_ENC_CAPS_SUPPORT_INTRA_REFRESH) != 0;
    const uint32_t intra_refresh_period = std::max<uint32_t>(max_fps_ * 5u, 300u);
    const uint32_t intra_refresh_cnt =
        std::min(intra_refresh_period - 1u, std::max<uint32_t>(max_fps_ / 2u, 30u));
    const bool enable_ltr_rpi =
        allow_ltr &&
        (codec_ == VideoCodecType::H264 || codec_ == VideoCodecType::H265) &&
        encoder_->GetCapabilityValue(
            codec_guid_, NV_ENC_CAPS_SUPPORT_REF_PIC_INVALIDATION) != 0 &&
        encoder_->GetCapabilityValue(
            codec_guid_, NV_ENC_CAPS_NUM_MAX_LTR_FRAMES) >= 2;
    const bool enable_qp_delta_map = allow_qp_map;
    if (enable_qp_delta_map) {
      encodeConfig.rcParams.qpMapMode = NV_ENC_QP_MAP_DELTA;
    } else {
      encodeConfig.rcParams.qpMapMode = NV_ENC_QP_MAP_DISABLED;
    }
    // Tag VUI / sequence-header colorimetry explicitly from the active frame
    // color metadata (BT.709 full-range for upgraded GPU capture, BT.601
    // limited-range by default for legacy/CPU NV12 inputs) so decoders never
    // guess matrix coefficients from resolution alone.
    if (codec_ == VideoCodecType::AV1) {
      // Bound the sequence's advertised maximum dimensions and level to this
      // stream. A resize creates a new sequence and starts with a key frame.
      init_params.maxEncodeWidth = frame_width_;
      init_params.maxEncodeHeight = frame_height_;
      const auto& level = config.av1_level;
      max_fps_ = level.FrameRate(frame_width_, frame_height_, max_fps_);
      init_params.frameRateNum = max_fps_;
      auto& av1 = encodeConfig.encodeCodecConfig.av1Config;
      const bool use_10bit = active_hdr_10bit_.load(std::memory_order_acquire);
      encodeConfig.profileGUID = NV_ENC_AV1_PROFILE_MAIN_GUID;
      av1.chromaFormatIDC = 1;
      av1.inputPixelBitDepthMinus8 = use_10bit ? 2 : 0;
      av1.pixelBitDepthMinus8 = use_10bit ? 2 : 0;
      av1.outputAnnexBFormat = 0;
      av1.disableSeqHdr = 0;
      av1.repeatSeqHdr = 1;
      av1.idrPeriod = encodeConfig.gopLength;
      ConfigureAv1Colorimetry(av1, active_color_);
      if (enable_intra_refresh) {
        av1.enableIntraRefresh = 1;
        av1.intraRefreshPeriod = intra_refresh_period;
        av1.intraRefreshCnt = intra_refresh_cnt;
      }
      av1.tier = NV_ENC_TIER_AV1_0;
      av1.level = level.number ? level.Index() : NV_ENC_LEVEL_AV1_AUTOSELECT;
      // Low-latency AV1: single reference frame, no CBR padding, uniform tiles
      // for parallel zero-delay software/hardware decoding, and tight VBV.
      av1.maxNumRefFramesInDPB = 1;
      av1.numFwdRefs = NV_ENC_NUM_REF_FRAMES_1;
      av1.enableBitstreamPadding = 0;
      av1.enableCustomTileConfig = 0;
      av1.numTileColumns = frame_width_ >= 1280 ? 2 : 1;
      av1.numTileRows = frame_height_ >= 720 ? 2 : 1;
      encodeConfig.rcParams.enableMinQP = encodeConfig.rcParams.enableMaxQP = 0;
      if (desktop) {
        ConfigureDesktopBuffer(encodeConfig.rcParams, max_fps_,
                               initial_config_.video_degradation_preference);
      }
      av1_sequence_ = {};
    } else if (codec_ == VideoCodecType::H265) {
      const bool use_10bit = active_hdr_10bit_.load(std::memory_order_acquire);
      const bool use_444 =
          !use_10bit && active_chroma_444_.load(std::memory_order_acquire);
      auto& hevc = encodeConfig.encodeCodecConfig.hevcConfig;
      encodeConfig.profileGUID =
          use_10bit ? NV_ENC_HEVC_PROFILE_MAIN10_GUID
                    : (use_444 ? NV_ENC_HEVC_PROFILE_FREXT_GUID
                               : NV_ENC_HEVC_PROFILE_MAIN_GUID);
      hevc.chromaFormatIDC = use_444 ? 3 : 1;
      hevc.pixelBitDepthMinus8 = use_10bit ? 2 : 0;
      hevc.idrPeriod = encodeConfig.gopLength;
      hevc.disableSPSPPS = 0;
      hevc.repeatSPSPPS = 1;
      hevc.outputAUD = 1;
      hevc.enableFillerDataInsertion = 0;
      ConfigureVuiColorimetry(hevc.hevcVUIParameters, active_color_);
      if (enable_intra_refresh) {
        hevc.enableIntraRefresh = 1;
        hevc.intraRefreshPeriod = intra_refresh_period;
        hevc.intraRefreshCnt = intra_refresh_cnt;
      }
      if (enable_ltr_rpi) {
        hevc.enableLTR = 1;
        hevc.ltrTrustMode = 0;  // Per-picture LTR marking/use
        hevc.ltrNumFrames = 2;
        if (hevc.maxNumRefFramesInDPB < 4) hevc.maxNumRefFramesInDPB = 4;
      }
    } else {
      auto& h264 = encodeConfig.encodeCodecConfig.h264Config;
      h264.idrPeriod = encodeConfig.gopLength;
      h264.level = max_fps_ > 60 ? NV_ENC_LEVEL_AUTOSELECT : NV_ENC_LEVEL_H264_52;
      h264.disableSPSPPS = 0;
      h264.repeatSPSPPS = 1;
      h264.enableFillerDataInsertion = 0;
      ConfigureVuiColorimetry(h264.h264VUIParameters, active_color_);
      if (enable_intra_refresh) {
        h264.enableIntraRefresh = 1;
        h264.intraRefreshPeriod = intra_refresh_period;
        h264.intraRefreshCnt = intra_refresh_cnt;
      }
      if (enable_ltr_rpi) {
        h264.enableLTR = 1;
        h264.ltrTrustMode = 0;  // Per-picture LTR marking/use
        h264.ltrNumFrames = 2;
        if (h264.maxNumRefFrames < 4) h264.maxNumRefFrames = 4;
      }
    }

    encoder_->CreateEncoder(&init_params);
    qp_delta_map_enabled_ = enable_qp_delta_map;
    ltr_enabled_.store(enable_ltr_rpi, std::memory_order_release);
    {
      std::lock_guard<std::mutex> lk(ltr_mutex_);
      ltr_controller_.SetEnabled(enable_ltr_rpi);
    }
    if (enable_ltr_rpi) {
      LOG_INFO("{}: hardware LTR + RPI enabled (slots=2, qpMapDelta={})",
               GetEncoderName(), qp_delta_map_enabled_ ? "on" : "off");
    }
    if (active_hdr_10bit_.load(std::memory_order_acquire)) {
      LOG_INFO(
          "{}: initialized 10-bit HDR ({}, P010) {}x{} @ {} fps, color={}/{}/{}",
          GetEncoderName(), codec_ == VideoCodecType::AV1 ? "AV1 Main" : "HEVC Main10",
          frame_width_, frame_height_, max_fps_,
          MatrixLabel(active_color_.matrix), TransferLabel(active_color_.transfer),
          active_color_.IsFullRange() ? "full" : "limited");
    } else if (active_chroma_444_.load(std::memory_order_acquire)) {
      LOG_INFO(
          "{}: initialized HEVC 4:4:4 (FREXT, AYUV) {}x{} @ {} fps, "
          "minQP={}/{}, color={}/{}",
          GetEncoderName(), frame_width_, frame_height_, max_fps_,
          min_qp.qp_intra, min_qp.qp_inter_p,
          MatrixLabel(active_color_.matrix),
          active_color_.IsFullRange() ? "full" : "limited");
    }
  } catch (const NVENCException& exception) {
    const bool was_10bit = active_hdr_10bit_.load(std::memory_order_acquire);
    const bool was_444 = active_chroma_444_.load(std::memory_order_acquire);
    const auto aq_cfg = ComputeNvencAqConfig(
        desktop_codec, initial_config_.UseDesktopRealtimeRateControl(),
        allow_aq);
    ReleaseEncoderResources();
    if (allow_qp_map) {
      LOG_WARN(
          "NVENC init with qpDeltaMap failed (status={}: {}); retrying without "
          "qpDeltaMap",
          static_cast<int>(exception.getErrorCode()), exception.what());
      return InitBackend(config, use_directx, allow_444, allow_10bit, allow_aq,
                         allow_ltr, false);
    }
    if (allow_ltr &&
        (codec_ == VideoCodecType::H264 || codec_ == VideoCodecType::H265)) {
      LOG_WARN(
          "NVENC init with LTR/RPI failed (status={}: {}); retrying without LTR",
          static_cast<int>(exception.getErrorCode()), exception.what());
      return InitBackend(config, use_directx, allow_444, allow_10bit, allow_aq,
                         false, allow_qp_map);
    }
    if (aq_cfg.retry_without_aq_on_init_error && allow_aq) {
      LOG_WARN(
          "NVENC init with Spatial AQ failed (status={}: {}); retrying without "
          "Spatial AQ",
          static_cast<int>(exception.getErrorCode()), exception.what());
      return InitBackend(config, use_directx, allow_444, allow_10bit, false,
                         allow_ltr, allow_qp_map);
    }
    if (was_10bit) {
      hdr_10bit_disabled_ = true;
      ResetHdrColorToSdr(active_color_);
      LOG_WARN(
          "NVENC 10-bit HDR initialization failed (status={}: {}); falling "
          "back to 8-bit NV12",
          static_cast<int>(exception.getErrorCode()), exception.what());
      return InitBackend(config, use_directx, allow_444, false, allow_aq);
    }
    if (was_444) {
      chroma_444_disabled_ = true;
      LOG_WARN(
          "NVENC HEVC 4:4:4 initialization failed (status={}: {}); falling "
          "back to 4:2:0 NV12",
          static_cast<int>(exception.getErrorCode()), exception.what());
      return InitBackend(config, use_directx, false, allow_10bit, allow_aq);
    }
    LOG_ERROR("NVENC encoder init failed, status=[{}]: {}",
              static_cast<int>(exception.getErrorCode()), exception.what());
    return -1;
  } catch (const std::exception& exception) {
    const bool was_10bit = active_hdr_10bit_.load(std::memory_order_acquire);
    const bool was_444 = active_chroma_444_.load(std::memory_order_acquire);
    ReleaseEncoderResources();
    if (was_10bit) {
      hdr_10bit_disabled_ = true;
      ResetHdrColorToSdr(active_color_);
      LOG_WARN(
          "NVENC 10-bit HDR initialization failed ({}); falling back to 8-bit "
          "NV12",
          exception.what());
      return InitBackend(config, use_directx, allow_444, false, allow_aq);
    }
    if (was_444) {
      chroma_444_disabled_ = true;
      LOG_WARN(
          "NVENC HEVC 4:4:4 initialization failed ({}); falling back to 4:2:0 "
          "NV12",
          exception.what());
      return InitBackend(config, use_directx, false, allow_10bit, allow_aq);
    }
    LOG_ERROR("NVENC encoder init failed: {}", exception.what());
    return -1;
  } catch (...) {
    const bool was_10bit = active_hdr_10bit_.load(std::memory_order_acquire);
    const bool was_444 = active_chroma_444_.load(std::memory_order_acquire);
    ReleaseEncoderResources();
    if (was_10bit) {
      hdr_10bit_disabled_ = true;
      ResetHdrColorToSdr(active_color_);
      LOG_WARN(
          "NVENC 10-bit HDR initialization failed with an unknown exception; "
          "falling back to 8-bit NV12");
      return InitBackend(config, use_directx, allow_444, false, allow_aq);
    }
    if (was_444) {
      chroma_444_disabled_ = true;
      LOG_WARN(
          "NVENC HEVC 4:4:4 initialization failed with an unknown exception; "
          "falling back to 4:2:0 NV12");
      return InitBackend(config, use_directx, false, allow_10bit, allow_aq);
    }
    LOG_ERROR("NVENC encoder init failed with an unknown exception");
    return -1;
  }

#ifdef SAVE_RECEIVED_NV12_STREAM
  nv12_file_name_ = "received_nv12_stream_" +
                    std::to_string(reinterpret_cast<uintptr_t>(this)) + ".yuv";
  file_nv12_ = fopen(nv12_file_name_.c_str(), "w+b");
  if (!file_nv12_) {
    LOG_WARN("Fail to open {}", nv12_file_name_.c_str());
  }

#endif

#ifdef SAVE_ENCODED_H264_STREAM
  h264_file_name_ = "encoded_h264_stream_" +
                    std::to_string(reinterpret_cast<uintptr_t>(this)) + ".h264";
  file_h264_ = fopen(h264_file_name_.c_str(), "w+b");
  if (!file_h264_) {
    LOG_WARN("Fail to open {}", h264_file_name_.c_str());
  }
#endif

  return 0;
}

int NvidiaVideoEncoder::Encode(
    const RawFrame& raw_frame,
    std::function<int(const EncodedFrame& encoded_frame)> on_encoded_image) {
  // The encode queue owns backend transitions. Only complete, initialized
  // replacements are published to the statistics reader.
  if (const auto* native = raw_frame.NativeFrame();
      native && !SupportsNativeFrameInput(native->type)) {
    const bool directx_accepts_cpu_nv12 =
#ifdef _WIN32
        encoder_ != nullptr && directx_ != nullptr &&
        native->type == MiniRtcNativeVideoFrameCpuNv12;
#else
        false;
#endif
    if (!directx_accepts_cpu_nv12) {
      RawFrame cpu(*native);
      cpu.SetCapturedTimestamp(raw_frame.CapturedTimestamp());
      if (!cpu.MaterializeNativeFrame()) return -1;
      return Encode(cpu, std::move(on_encoded_image));
    }
  }
  if (encoder_) {
#ifdef _WIN32
    struct ReleaseTexture {
      NvEncoderD3D11*& encoder;
      ~ReleaseTexture() { if (encoder) encoder->Finish(); }
    } release_texture{directx_};
    const bool was_directx = directx_ != nullptr;
#endif
    try {
      return EncodeHardware(raw_frame, on_encoded_image);
    } catch (const NVENCException& error) {
      LOG_WARN("NVENC failed while encoding {}x{}: {}", raw_frame.Width(),
               raw_frame.Height(), error.what());
#ifdef _WIN32
      const auto config = CurrentConfig(raw_frame.Width(), raw_frame.Height());
      ReleaseEncoderResources();
      seq_ = 0;
      next_frame_is_key_ = true;
      if (was_directx && InitBackend(config, false) == 0)
        return Encode(raw_frame, std::move(on_encoded_image));
#else
      if (codec_ != VideoCodecType::AV1) return -1;
      ReleaseEncoderResources();
#endif
    }
  }
  if (!fallback_) {
    const auto config = CurrentConfig(raw_frame.Width(), raw_frame.Height());
#ifdef _WIN32
    if (clock_->CurrentTimeMs() < retry_backend_at_ms_) return -1;
    std::shared_ptr<MediaCodec> replacement =
        VideoEncoderFactory::CreateWindowsFallbackEncoder(clock_, config, codec_);
    if (!replacement) {
      // A device reset can temporarily take down both NVENC and Media Foundation.
      const bool retry_hardware = retry_backend_at_ms_ != 0;
      retry_backend_at_ms_ = clock_->CurrentTimeMs() + 1000;
      if (retry_hardware && Init(config) == 0)
        return Encode(raw_frame, std::move(on_encoded_image));
      return -1;
    }
#else
    if (codec_ != VideoCodecType::AV1) return -1;
    std::shared_ptr<MediaCodec> replacement =
        VideoEncoderFactory::CreateInitializedVideoEncoder(clock_, config, false, codec_);
    if (!replacement) return -1;
#endif
    LOG_WARN("NVENC unavailable; continuing with {}",
             replacement->GetEncoderName());
    std::atomic_store(&fallback_, std::move(replacement));
    const auto size = fallback_->PrepareEncodeResolution(raw_frame.Width(), raw_frame.Height());
    if (size.first != int(raw_frame.Width()) || size.second != int(raw_frame.Height()))
      return -1;  // The next input is scaled for the replacement backend.
    // Re-enter to materialize the failed hardware input for the new encoder.
    return Encode(raw_frame, std::move(on_encoded_image));
  }
  return fallback_->Encode(raw_frame, std::move(on_encoded_image));
}

int NvidiaVideoEncoder::EncodeHardware(
    const RawFrame& raw_frame,
    const std::function<int(const EncodedFrame&)>& on_encoded_image) {

#ifdef SAVE_RECEIVED_NV12_STREAM
  if (const auto* native = raw_frame.NativeFrame()) {
    std::vector<uint8_t> packed(raw_frame.Size());
    if (native->copy_to_nv12(native->owner, packed.data(), packed.size()) == 0)
      fwrite(packed.data(), 1, packed.size(), file_nv12_);
  } else {
    fwrite(raw_frame.Buffer(), 1, raw_frame.Size(), file_nv12_);
  }
#endif

  if (raw_frame.Width() != frame_width_ ||
      raw_frame.Height() != frame_height_) {
    if (ResetEncodeResolution(raw_frame.Width(), raw_frame.Height()) != 0) return -1;
  }

  const bool hdr10_active = active_hdr_10bit_.load(std::memory_order_acquire);
  VideoColorInfo frame_color = GetNativeVideoFrameVideoColor(raw_frame.NativeFrame());
  frame_color = ResolveNvencInputColorimetry(
      raw_frame.NativeFrame(), frame_color, active_color_, hdr10_active);
  if (!frame_color.SameSignaling(active_color_)) {
    if (UpdateColorimetry(frame_color) != 0) return -1;
  } else if (frame_color.hdr_metadata.valid) {
    active_color_.hdr_metadata = frame_color.hdr_metadata;
  }

  const bool periodic_idr =
      !initial_config_.UseDesktopRealtimeRateControl() &&
      key_frame_interval_ > 0 &&
      seq_ % key_frame_interval_ == 0;
  const bool requested_key_frame =
      next_frame_is_key_ || seq_ == 0 || periodic_idr;
  LtrFramePlan ltr_plan;
  {
    std::lock_guard<std::mutex> lk(ltr_mutex_);
    ltr_plan = ltr_controller_.PlanNextFrame(requested_key_frame,
                                             clock_->CurrentTimeMs());
  }
  const bool key_frame = requested_key_frame || ltr_plan.force_idr;
  if (UsesDesktopFrameBudget()) UpdateDesktopDetail(raw_frame, key_frame);
  const VideoFrameType frame_type =
      key_frame ? VideoFrameType::kVideoFrameKey : VideoFrameType::kVideoFrameDelta;

#ifdef SHOW_SUBMODULE_TIME_COST
  auto start = std::chrono::steady_clock::now();
#endif

  const MiniRtcNativeVideoFrame* native_frame = raw_frame.NativeFrame();
#if SPDLOG_ACTIVE_LEVEL <= SPDLOG_LEVEL_DEBUG
  using StageClock = std::chrono::steady_clock;
  const bool sample_timings = get_logger()->should_log(spdlog::level::debug);
  const auto upload_start = sample_timings ? StageClock::now() : StageClock::time_point{};
#endif
#ifdef _WIN32
  if (directx_) {
    // An unreadable capture surface is a dropped input, not a failed encoder.
    if (!directx_->Prepare(raw_frame, active_color_.IsFullRange())) return -1;
  } else
#endif
  {
    const NvEncInputFrame* encoder_inputframe = encoder_->GetNextInputFrame();
    if (hdr10_active) {
      const uint32_t w = static_cast<uint32_t>(encoder_->GetEncodeWidth());
      const uint32_t h = static_cast<uint32_t>(encoder_->GetEncodeHeight());
      const size_t y_samples = static_cast<size_t>(w) * h;
      const size_t sample_count = y_samples * 3u / 2u;
      p010_upload_scratch_.resize(sample_count);
      const uint8_t* src_y = raw_frame.Buffer();
      const uint8_t* src_uv = src_y ? (src_y + y_samples) : nullptr;
      uint32_t y_stride = w;
      uint32_t uv_stride = w;
      if (native_frame && native_frame->type == MiniRtcNativeVideoFrameCpuNv12) {
        src_y = native_frame->payload.cpu_nv12.y_plane;
        src_uv = native_frame->payload.cpu_nv12.uv_plane;
        y_stride = native_frame->payload.cpu_nv12.y_stride;
        uv_stride = native_frame->payload.cpu_nv12.uv_stride;
      }
      if (!src_y || !src_uv) return -1;
      const SdrColor src_sdr = GetNativeVideoFrameColor(native_frame);
      if (!ConvertSdrNv12ToHdr10P010(
              src_y, y_stride, src_uv, uv_stride, static_cast<int>(w),
              static_cast<int>(h), src_sdr, active_color_.IsFullRange(),
              p010_upload_scratch_.data(), static_cast<size_t>(w) * 2u,
              p010_upload_scratch_.data() + y_samples,
              static_cast<size_t>(w) * 2u)) {
        return -1;
      }
      NvEncoderCuda::CopyToDeviceFrame(
          cuda_context_, p010_upload_scratch_.data(), w * 2u,
          reinterpret_cast<CUdeviceptr>(encoder_inputframe->inputPtr),
          encoder_inputframe->pitch, encoder_->GetEncodeWidth(),
          encoder_->GetEncodeHeight(), CU_MEMORYTYPE_HOST,
          encoder_inputframe->bufferFormat, encoder_inputframe->chromaOffsets,
          encoder_inputframe->numChromaPlanes);
    } else if (native_frame && native_frame->type == MiniRtcNativeVideoFrameCpuNv12) {
      const auto& nv12 = native_frame->payload.cpu_nv12;
      NvEncoderCuda::CopyHostNv12PlanesToDeviceFrame(
          cuda_context_, nv12.y_plane, nv12.y_stride, nv12.uv_plane,
          nv12.uv_stride,
          reinterpret_cast<CUdeviceptr>(encoder_inputframe->inputPtr),
          encoder_inputframe->pitch, encoder_->GetEncodeWidth(),
          encoder_->GetEncodeHeight(), encoder_inputframe->chromaOffsets);
    } else {
      NvEncoderCuda::CopyToDeviceFrame(
          cuda_context_,
          (void*)raw_frame.Buffer(),  // NOLINT
          0, reinterpret_cast<CUdeviceptr>(encoder_inputframe->inputPtr),
          encoder_inputframe->pitch, encoder_->GetEncodeWidth(),
          encoder_->GetEncodeHeight(), CU_MEMORYTYPE_HOST,
          encoder_inputframe->bufferFormat, encoder_inputframe->chromaOffsets,
          encoder_inputframe->numChromaPlanes);
    }
  }
#if SPDLOG_ACTIVE_LEVEL <= SPDLOG_LEVEL_DEBUG
  const auto submit_start = sample_timings ? StageClock::now() : StageClock::time_point{};
#endif
  NV_ENC_PIC_PARAMS picture{};
  picture.inputTimeStamp = ltr_plan.frame_id;
  std::array<uint8_t, 24> hdr_mastering_sei{};
  std::array<uint8_t, 4> hdr_cll_sei{};
  NV_ENC_SEI_PAYLOAD hdr_sei_payloads[2]{};
  if (key_frame) {
    picture.encodePicFlags = NV_ENC_PIC_FLAG_FORCEIDR | NV_ENC_PIC_FLAG_OUTPUT_SPSPPS;
    if (hdr10_active && codec_ == VideoCodecType::H265) {
      hdr_mastering_sei =
          h26x::BuildHevcMasteringDisplaySeiPayload(active_color_.hdr_metadata);
      hdr_cll_sei =
          h26x::BuildHevcContentLightLevelSeiPayload(active_color_.hdr_metadata);
      hdr_sei_payloads[0].payloadType =
          h26x::kHevcSeiTypeMasteringDisplayColourVolume;
      hdr_sei_payloads[0].payloadSize =
          static_cast<uint32_t>(hdr_mastering_sei.size());
      hdr_sei_payloads[0].payload = hdr_mastering_sei.data();
      hdr_sei_payloads[1].payloadType =
          h26x::kHevcSeiTypeContentLightLevelInfo;
      hdr_sei_payloads[1].payloadSize =
          static_cast<uint32_t>(hdr_cll_sei.size());
      hdr_sei_payloads[1].payload = hdr_cll_sei.data();
      picture.codecPicParams.hevcPicParams.seiPayloadArray = hdr_sei_payloads;
      picture.codecPicParams.hevcPicParams.seiPayloadArrayCnt = 2;
    }
  }
  if (ltr_enabled_.load(std::memory_order_acquire)) {
    if (ltr_plan.use_ltr_recovery) {
      for (uint64_t invalid_ts : ltr_plan.invalidate_frame_ids) {
        encoder_->InvalidateRefFrames(invalid_ts);
      }
      if (codec_ == VideoCodecType::H264) {
        picture.codecPicParams.h264PicParams.ltrUseFrames = 1;
        picture.codecPicParams.h264PicParams.ltrUseFrameBitmap =
            (1u << ltr_plan.ltr_use_slot);
      } else if (codec_ == VideoCodecType::H265) {
        picture.codecPicParams.hevcPicParams.ltrUseFrames = 1;
        picture.codecPicParams.hevcPicParams.ltrUseFrameBitmap =
            (1u << ltr_plan.ltr_use_slot);
      }
    }
    if (ltr_plan.mark_as_ltr) {
      if (codec_ == VideoCodecType::H264) {
        picture.codecPicParams.h264PicParams.ltrMarkFrame = 1;
        picture.codecPicParams.h264PicParams.ltrMarkFrameIdx =
            ltr_plan.ltr_mark_slot;
      } else if (codec_ == VideoCodecType::H265) {
        picture.codecPicParams.hevcPicParams.ltrMarkFrame = 1;
        picture.codecPicParams.hevcPicParams.ltrMarkFrameIdx =
            ltr_plan.ltr_mark_slot;
      }
    }
  }
  if (qp_delta_map_enabled_ && !pending_dirty_rects_.empty() && !key_frame) {
    const uint32_t block_size = NvencRoiBlockSizePixels(
        codec_ == VideoCodecType::H265, codec_ == VideoCodecType::AV1);
    const auto roi = BuildDirtyRectQpDeltaMap(
        frame_width_, frame_height_, block_size, pending_dirty_rects_.data(),
        pending_dirty_rects_.size(), &qp_delta_map_buffer_);
    if (roi.applied && !qp_delta_map_buffer_.empty()) {
      picture.qpDeltaMap = qp_delta_map_buffer_.data();
      picture.qpDeltaMapSize =
          static_cast<uint32_t>(qp_delta_map_buffer_.size());
    }
  }
  pending_dirty_rects_.clear();
  encoder_->EncodeFrame(encoded_packets_, &picture, &encoded_packet_qps_);
#ifdef _WIN32
  if (directx_) directx_->Finish();
#endif
#if SPDLOG_ACTIVE_LEVEL <= SPDLOG_LEVEL_DEBUG
  if (sample_timings) {
    const auto submit_end = StageClock::now();
    last_upload_us_.store(std::chrono::duration_cast<std::chrono::microseconds>(
                              submit_start - upload_start).count(), std::memory_order_relaxed);
    last_submit_us_.store(std::chrono::duration_cast<std::chrono::microseconds>(
                              submit_end - submit_start).count(), std::memory_order_relaxed);
  } else {
    last_upload_us_.store(-1, std::memory_order_relaxed);
  }
#endif

  if (encoded_packets_.size() < 1) {
    return -1;
  }

  next_frame_is_key_ = false;
  ++seq_;
  for (size_t packet_index = 0; packet_index < encoded_packets_.size();
       ++packet_index) {
    const auto& packet = encoded_packets_[packet_index];
    auto packet_type = frame_type;
    if (codec_ == VideoCodecType::AV1) {
      Av1TemporalUnit unit;
      if (!ReadAv1TemporalUnit(packet.data(), packet.size(), av1_sequence_, unit) ||
          !unit.has_picture || (key_frame && !unit.key_frame) ||
          (unit.key_frame && !unit.has_sequence) ||
          (unit.has_sequence && !initial_config_.av1_level.Allows(
              av1_sequence_.level_index, av1_sequence_.high_tier)))
        NVENC_THROW_ERROR("Invalid AV1 temporal unit or level", NV_ENC_ERR_GENERIC);
      packet_type = unit.key_frame ? kVideoFrameKey : kVideoFrameDelta;
    }
    if (on_encoded_image) {
      EncodedFrame encoded_frame(packet.data(), packet.size(),
                                 encoder_->GetEncodeWidth(),
                                 encoder_->GetEncodeHeight());

      encoded_frame.SetFrameType(packet_type);
      encoded_frame.SetEncodedWidth(encoder_->GetEncodeWidth());
      encoded_frame.SetEncodedHeight(encoder_->GetEncodeHeight());
      encoded_frame.SetCapturedTimestamp(raw_frame.CapturedTimestamp());
      encoded_frame.SetEncodedTimestamp(clock_->CurrentTime());
      encoded_frame.SetEncoderFrameId(ltr_plan.frame_id);
      encoded_frame.SetLtrMarked(ltr_plan.mark_as_ltr);
      encoded_frame.SetLtrRecovery(ltr_plan.use_ltr_recovery);
      if (codec_ != VideoCodecType::AV1 && packet_index < encoded_packet_qps_.size()) {
        encoded_frame.SetQp(static_cast<int>(encoded_packet_qps_[packet_index]),
                            0, 51, true);
      }
      on_encoded_image(encoded_frame);
#ifdef SAVE_ENCODED_H264_STREAM
      fwrite((unsigned char*)packet.data(), 1, packet.size(), file_h264_);
#endif
    }
  }

#ifdef SHOW_SUBMODULE_TIME_COST
  auto encode_time_cost = std::chrono::duration_cast<std::chrono::milliseconds>(
                              std::chrono::steady_clock::now() - start)
                              .count();
  LOG_DEBUG("Encode time cost {}ms", encode_time_cost);
#endif

  return 0;
}

int NvidiaVideoEncoder::ForceIdr() {
  if (fallback_) return fallback_->ForceIdr();
  next_frame_is_key_ = true;

  return 0;
}

bool NvidiaVideoEncoder::SupportsLtrRpi() const {
  if (auto fallback = std::atomic_load(&fallback_)) {
    return fallback->SupportsLtrRpi();
  }
  return ltr_enabled_.load(std::memory_order_acquire);
}

int NvidiaVideoEncoder::NotifyFrameAcknowledged(uint64_t frame_id) {
  if (auto fallback = std::atomic_load(&fallback_)) {
    return fallback->NotifyFrameAcknowledged(frame_id);
  }
  if (!ltr_enabled_.load(std::memory_order_acquire)) return -1;
  std::lock_guard<std::mutex> lk(ltr_mutex_);
  ltr_controller_.OnFrameAcknowledged(frame_id);
  return 0;
}

int NvidiaVideoEncoder::RequestLtrRecovery(uint64_t damaged_frame_id) {
  if (auto fallback = std::atomic_load(&fallback_)) {
    return fallback->RequestLtrRecovery(damaged_frame_id);
  }
  if (!ltr_enabled_.load(std::memory_order_acquire) || !clock_) return -1;
  std::lock_guard<std::mutex> lk(ltr_mutex_);
  return ltr_controller_.RequestRecovery(damaged_frame_id,
                                         clock_->CurrentTimeMs())
             ? 0
             : -1;
}

void NvidiaVideoEncoder::SetNextDirtyRects(const MiniRtcDirtyRect* rects,
                                           size_t rect_count) {
  if (auto fallback = std::atomic_load(&fallback_)) {
    fallback->SetNextDirtyRects(rects, rect_count);
    return;
  }
  pending_dirty_rects_.clear();
  if (rects && rect_count > 0) {
    const size_t clamped = (std::min)(rect_count, kMaxDirtyRectsPerFrame);
    pending_dirty_rects_.assign(rects, rects + clamped);
  }
}

int NvidiaVideoEncoder::SetTargetBitrate(int bitrate) {
  if (fallback_) return fallback_->SetTargetBitrate(bitrate);
  if (!encoder_ || bitrate <= 0) {
    return -1;
  }

  const int target_bitrate =
      ClampEncoderTargetBitrate(bitrate, static_cast<int>(max_bitrate_));
  if (target_bitrate != bitrate) {
    LOG_WARN("NVENC target bitrate clamped: requested={} max={}", bitrate,
             max_bitrate_);
  }
  if (static_cast<uint32_t>(target_bitrate) == average_bitrate_) {
    return 0;
  }
  uint32_t next_max_delta_qp = max_delta_qp_;
  if (UsesDesktopFrameBudget()) {
    const uint32_t prev_motion_qp = ComputeDesktopMotionDeltaQp(
        initial_config_.video_degradation_preference, average_bitrate_);
    const uint32_t next_motion_qp = ComputeDesktopMotionDeltaQp(
        initial_config_.video_degradation_preference,
        static_cast<uint32_t>(target_bitrate));
    if (max_delta_qp_ >= prev_motion_qp || max_delta_qp_ > next_motion_qp) {
      next_max_delta_qp = next_motion_qp;
    }
  }
  return ReconfigureRate(target_bitrate, max_fps_, next_max_delta_qp);
}

void NvidiaVideoEncoder::UpdateDesktopDetail(const RawFrame& frame, bool key_frame) {
  const int64_t now_ms = clock_->CurrentTimeMs();
  const bool has_last_packet = !encoded_packets_.empty();
  const auto* native = frame.NativeFrame();

  NvidiaDesktopDetailInput input;
  input.codec = ToDesktopCodec(codec_);
  input.degradation_preference = initial_config_.video_degradation_preference;
  input.now_ms = now_ms;
  input.key_frame = key_frame;
  input.average_bitrate_bps = average_bitrate_;
  input.min_refine_bitrate_bps = MINIRTC_MIN_BITRATE;
  input.admission_fps = admission_fps_;
  input.current_max_delta_qp = max_delta_qp_;
  input.has_last_packet = has_last_packet;
  if (has_last_packet) {
    input.last_packet_bytes = encoded_packets_.back().size();
  }
  if (!encoded_packet_qps_.empty()) {
    input.last_packet_qp = encoded_packet_qps_.back();
  }
  input.is_d3d11_native_frame =
      native != nullptr &&
      (native->type == MiniRtcNativeVideoFrameD3D11Nv12 ||
       native->type == MiniRtcNativeVideoFrameD3D11Ayuv444 ||
       native->type == MiniRtcNativeVideoFrameD3D11P010);
  if (ShouldSampleDesktopIdleSignature(detail_state_, now_ms, key_frame,
                                       average_bitrate_, has_last_packet,
                                       MINIRTC_MIN_BITRATE)) {
    input.frame_signature = IdleSignature(frame);
  }

  const auto decision = EvaluateDesktopDetail(input, detail_state_);
  if (decision.target_fps != max_fps_ || decision.max_delta_qp != max_delta_qp_)
    ReconfigureRate(average_bitrate_, decision.target_fps, decision.max_delta_qp);
}

int NvidiaVideoEncoder::UpdateColorimetry(const VideoColorInfo& color) {
  if (!encoder_) return -1;
  if (color.SameSignaling(active_color_)) {
    active_color_.hdr_metadata = color.hdr_metadata;
    return 0;
  }
  const VideoColorInfo previous_color = active_color_;
  active_color_ = color;
  if (codec_ != VideoCodecType::AV1) {
    NV_ENC_RECONFIGURE_PARAMS reconfig_params{};
    reconfig_params.version = NV_ENC_RECONFIGURE_PARAMS_VER;
    NV_ENC_INITIALIZE_PARAMS init_params = {NV_ENC_INITIALIZE_PARAMS_VER};
    NV_ENC_CONFIG encode_config = {NV_ENC_CONFIG_VER};
    init_params.encodeConfig = &encode_config;
    encoder_->GetInitializeParams(&init_params);
    if (codec_ == VideoCodecType::H265) {
      ConfigureVuiColorimetry(
          encode_config.encodeCodecConfig.hevcConfig.hevcVUIParameters, color);
    } else {
      ConfigureVuiColorimetry(
          encode_config.encodeCodecConfig.h264Config.h264VUIParameters, color);
    }
    reconfig_params.reInitEncodeParams = init_params;
    reconfig_params.forceIDR = 1;
    try {
      if (encoder_->Reconfigure(&reconfig_params)) {
        next_frame_is_key_ = true;
        LOG_INFO("{} VUI colorimetry updated: matrix={} transfer={} range={}",
                 GetEncoderName(), MatrixLabel(color.matrix),
                 TransferLabel(color.transfer),
                 color.IsFullRange() ? "full" : "limited");
        return 0;
      }
    } catch (const NVENCException& error) {
      LOG_WARN("NVENC VUI reconfigure failed ({}); rebuilding encoder session",
               error.what());
    }
  }
  const auto config = CurrentConfig(frame_width_, frame_height_);
#ifdef _WIN32
  const bool use_directx = directx_ != nullptr;
#else
  const bool use_directx = false;
#endif
  ReleaseEncoderResources();
  if (InitBackend(config, use_directx) != 0) {
    active_color_ = previous_color;
    return -1;
  }
  seq_ = 0;
  next_frame_is_key_ = true;
  LOG_INFO("{} reopened with colorimetry: matrix={} transfer={} range={}",
           GetEncoderName(), MatrixLabel(color.matrix),
           TransferLabel(color.transfer),
           color.IsFullRange() ? "full" : "limited");
  return 0;
}

int NvidiaVideoEncoder::ReconfigureRate(uint32_t bitrate, uint32_t fps,
                                        uint32_t max_delta_qp) {
  NV_ENC_RECONFIGURE_PARAMS reconfig_params;
  memset(&reconfig_params, 0, sizeof(reconfig_params));
  reconfig_params.version = NV_ENC_RECONFIGURE_PARAMS_VER;
  NV_ENC_INITIALIZE_PARAMS init_params;
  NV_ENC_CONFIG encode_config = {NV_ENC_CONFIG_VER};
  init_params.encodeConfig = &encode_config;
  encoder_->GetInitializeParams(&init_params);
  init_params.frameRateDen = 1;
  init_params.frameRateNum = fps;
  encode_config.rcParams.averageBitRate = bitrate;
  encode_config.rcParams.maxBitRate = bitrate;
  if (UsesDesktopFrameBudget()) {
    encode_config.rcParams.maxQP.qpIntra = ComputeDesktopMaxIntraQp(
        ToDesktopCodec(codec_), frame_width_, frame_height_,
        initial_config_.video_degradation_preference, bitrate);
    encode_config.rcParams.maxQP.qpInterP = max_delta_qp;
    ConfigureDesktopBuffer(encode_config.rcParams, fps,
                           initial_config_.video_degradation_preference);
  } else if (codec_ == VideoCodecType::AV1 &&
             initial_config_.video_content_type ==
                 MiniRtcVideoContentTypeScreenContent) {
    ConfigureDesktopBuffer(encode_config.rcParams, fps,
                           initial_config_.video_degradation_preference);
  }
  reconfig_params.reInitEncodeParams = init_params;
  reconfig_params.forceIDR = 0;
  try {
    if (!encoder_->Reconfigure(&reconfig_params)) return -1;
    average_bitrate_ = bitrate;
    max_fps_ = fps;
    max_delta_qp_ = max_delta_qp;
    return 0;
  } catch (const NVENCException& error) {
    LOG_WARN("NVENC rate reconfiguration failed: {}", error.what());
    return -1;
  }
}

bool NvidiaVideoEncoder::SupportsInputFrameRateUpdates() const {
  if (fallback_) return fallback_->SupportsInputFrameRateUpdates();
  return UsesDesktopFrameBudget() ||
         (codec_ == VideoCodecType::AV1 &&
          initial_config_.video_content_type ==
              MiniRtcVideoContentTypeScreenContent);
}

bool NvidiaVideoEncoder::PrefersAdmissionFrameRate() const {
  if (fallback_) return fallback_->PrefersAdmissionFrameRate();
  return UsesDesktopFrameBudget() ||
         (codec_ == VideoCodecType::AV1 &&
          initial_config_.video_content_type ==
              MiniRtcVideoContentTypeScreenContent);
}

int NvidiaVideoEncoder::SetInputFrameRate(int fps) {
  if (fallback_) return fallback_->SetInputFrameRate(fps);
  const bool desktop_av1 =
      codec_ == VideoCodecType::AV1 &&
      initial_config_.video_content_type == MiniRtcVideoContentTypeScreenContent;
  if (!encoder_ || (!UsesDesktopFrameBudget() && !desktop_av1) || fps <= 0)
    return -1;
  // A temporary admission dip must not give a single picture the budget
  // of a long idle interval when motion resumes.
  uint32_t rate = std::min(initial_config_.max_frame_rate, std::max(30, fps));
  if (codec_ == VideoCodecType::AV1) {
    rate = static_cast<uint32_t>(initial_config_.av1_level.FrameRate(
        frame_width_, frame_height_, static_cast<int>(rate)));
  }
  if (rate == admission_fps_) return 0;
  if (rate != max_fps_ && ReconfigureRate(average_bitrate_, rate, max_delta_qp_) != 0)
    return -1;
  admission_fps_ = rate;
  return 0;
}

int NvidiaVideoEncoder::DesktopDeltaFrameRate(int media_bps) const {
  // The transport checks screen content and path health before calling.
  // Read only immutable codec state and the published fallback here.
  if (media_bps <= 0 || std::atomic_load(&fallback_)) return 0;
  const int max_fps =
      initial_config_.max_frame_rate > 0 ? initial_config_.max_frame_rate : 60;
  // Reserve more bits for scrolling text in AVC. Nominal delta budgets are
  // 60 kbps/frame for AVC and 40 kbps/frame for HEVC/AV1, falling back to
  // <= 30 fps naturally when the available media budget is low.
  if (codec_ == VideoCodecType::H264) return std::min(max_fps, media_bps / 60000);
  if (codec_ == VideoCodecType::H265 || codec_ == VideoCodecType::AV1)
    return std::min(max_fps, media_bps / 40000);
  return 0;
}

#ifdef _WIN32
int NvidiaVideoEncoder::SetTargetFrameRate(int fps) {
  return fallback_ ? fallback_->SetTargetFrameRate(fps) : -1;
}
#endif

MediaCodecConfig NvidiaVideoEncoder::CurrentConfig(unsigned width, unsigned height) const {
  auto config = initial_config_;
  config.init_width = width;
  config.init_height = height;
  config.init_bitrate = config.average_bitrate = average_bitrate_;
  return config;
}

int NvidiaVideoEncoder::ResetEncodeResolution(unsigned int width,
                                              unsigned int height) {
  if (!encoder_) {
    return -1;
  }

  if (width > static_cast<unsigned>(resolution_limits_.max_width) ||
      height > static_cast<unsigned>(resolution_limits_.max_height)) {
    LOG_ERROR(
        "Target resolution is too large for this hardware encoder, which "
        "[{}x{}] and support max resolution is [{}x{}]",
        width, height, resolution_limits_.max_width, resolution_limits_.max_height);
    NVENC_THROW_ERROR("Requested resolution exceeds NVENC capabilities",
                      NV_ENC_ERR_UNSUPPORTED_PARAM);
  }

  if (codec_ == VideoCodecType::AV1) {
    auto config = CurrentConfig(width, height);
#ifdef _WIN32
    const bool prefer_directx = directx_ != nullptr;
#endif
    ReleaseEncoderResources();
    // Preserve active_color_ and capability disable flags across AV1 resizes
    // so the first post-resize frame does not trigger an immediate rebuild or
    // re-probe unsupported 10-bit modes.
    int init_ret = -1;
#ifdef _WIN32
    if (prefer_directx) {
      init_ret = InitBackend(config, true);
    }
#endif
    if (init_ret != 0) {
      init_ret = InitBackend(config, false);
    }
    if (init_ret != 0)
      NVENC_THROW_ERROR("Could not restart AV1 encoder after resize",
                        NV_ENC_ERR_ENCODER_NOT_INITIALIZED);
    seq_ = 0;
    next_frame_is_key_ = true;
    return 0;
  }
#ifdef _WIN32
  if (directx_ && (!support_dynamic_resolution_ || !directx_->Fits(width, height))) {
    auto config = CurrentConfig(width, height);
    // All DirectX submissions are synchronous. Retire the old session first
    // so a resolution switch also works at the driver's concurrent-session cap.
    ReleaseEncoderResources();
    if (InitBackend(config, true) != 0)
      NVENC_THROW_ERROR("Could not reopen Direct3D encoder at the requested size",
                        NV_ENC_ERR_ENCODER_NOT_INITIALIZED);
    seq_ = 0;
    next_frame_is_key_ = true;
    return 0;
  }
#endif

  if (!support_dynamic_resolution_)
    NVENC_THROW_ERROR("NVENC does not support dynamic resolution", NV_ENC_ERR_UNSUPPORTED_PARAM);
  NV_ENC_RECONFIGURE_PARAMS reconfig_params;
  memset(&reconfig_params, 0, sizeof(reconfig_params));
  reconfig_params.version = NV_ENC_RECONFIGURE_PARAMS_VER;
  NV_ENC_INITIALIZE_PARAMS init_params = {NV_ENC_INITIALIZE_PARAMS_VER};
  NV_ENC_CONFIG encode_config = {NV_ENC_CONFIG_VER};
  init_params.encodeConfig = &encode_config;
  encoder_->GetInitializeParams(&init_params);

  if (UsesDesktopFrameBudget()) {
    encode_config.rcParams.maxQP.qpIntra = ComputeDesktopMaxIntraQp(
        ToDesktopCodec(codec_), width, height,
        initial_config_.video_degradation_preference, average_bitrate_);
  }
  reconfig_params.reInitEncodeParams = init_params;
  reconfig_params.reInitEncodeParams.encodeWidth = width;
  reconfig_params.reInitEncodeParams.encodeHeight = height;
  reconfig_params.reInitEncodeParams.darWidth = width;
  reconfig_params.reInitEncodeParams.darHeight = height;
  reconfig_params.forceIDR = 1;

  if (!encoder_->Reconfigure(&reconfig_params)) {
    LOG_ERROR("Failed to reset resolution");
    return -1;
  }

  frame_width_ = width;
  frame_height_ = height;
  // The resolution reconfigure itself requests an IDR. Record that guarantee
  // so the first packet at the new dimensions is labelled as a key frame.
  next_frame_is_key_ = true;
  seq_ = 1;

  return 0;
}
}  // namespace minirtc
