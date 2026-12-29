#include "amf_video_encoder.h"
#include "amf_rate_control_policy.h"

#include <d3d10_1.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <wrl/client.h>
#include <wrl/wrappers/corewrappers.h>
#include <libyuv.h>

#include <components/VideoEncoderAV1.h>
#include <components/VideoEncoderHEVC.h>
#include <components/VideoEncoderVCE.h>
#include <components/ColorSpace.h>
#include <core/Buffer.h>
#include <core/Factory.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstring>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

#include "av1_temporal_unit.h"
#include "d3d11_capture_feedback.h"
#include "encoder_input_timing.h"
#include "h264_bitstream_parser.h"
#include "ltr_rpi_controller.h"
#include "roi_qp_map.h"
#include "../../../../shared/sdr_color.h"
#include "wmf/wmf_utils.h"

namespace minirtc {
namespace {
using Microsoft::WRL::ComPtr;
using Clock = std::chrono::steady_clock;

amf::AMFFactory* AmfFactory() {
  static auto* const factory = []() -> amf::AMFFactory* {
    const auto library = LoadLibraryExW(AMF_DLL_NAME, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!library) {
      const DWORD error = GetLastError();
      LOG_INFO_IF_CONFIGURED("AMD AMF runtime unavailable (Windows error {})", error);
      return nullptr;
    }
    const auto init = reinterpret_cast<AMFInit_Fn>(
        GetProcAddress(library, AMF_INIT_FUNCTION_NAME));
    if (!init) {
      LOG_WARN_IF_CONFIGURED("AMD AMF runtime does not export AMFInit");
      FreeLibrary(library);
      return nullptr;
    }
    amf::AMFFactory* factory = nullptr;
    const AMF_RESULT status = init(AMF_FULL_VERSION, &factory);
    if (status == AMF_OK && factory) {
      // Keep the driver module loaded for the lifetime of its interfaces.
      return factory;
    }
    LOG_WARN_IF_CONFIGURED("AMD AMF runtime initialization failed (AMF status {})",
                           static_cast<int>(status));
    FreeLibrary(library);
    return nullptr;
  }();
  return factory;
}

struct AmfCodec {
  const wchar_t* component;
  const char* name;
  const wchar_t* usage;
  amf_int64 low_latency;
  amf_int64 ultra_low_latency;
  const wchar_t* rate_control;
  amf_int64 cbr;
  const wchar_t* bitrate;
  const wchar_t* peak_bitrate;
  const wchar_t* vbv_buffer_size;
  const wchar_t* max_au_size;
  const wchar_t* enforce_hrd;
  const wchar_t* quality_preset;
  amf_int64 speed_preset;
  const wchar_t* max_num_reframes;
  const wchar_t* skip_frame;
  const wchar_t* frame_rate;
  const wchar_t* frame_size;
  const wchar_t* input_color;
  const wchar_t* output_color;
  const wchar_t* gop;
  const wchar_t* profile;
  amf_int64 profile_value;
  const wchar_t* force_picture;
  amf_int64 key_picture;
  const wchar_t* insert_header;
  const wchar_t* query_timeout;
  const wchar_t* filler_data;
};

const AmfCodec& CodecProperties(VideoCodecType codec) {
  static constexpr AmfCodec avc{
      AMFVideoEncoderVCE_AVC, "AMD AMF (H.264)", AMF_VIDEO_ENCODER_USAGE,
      AMF_VIDEO_ENCODER_USAGE_LOW_LATENCY, AMF_VIDEO_ENCODER_USAGE_ULTRA_LOW_LATENCY,
      AMF_VIDEO_ENCODER_RATE_CONTROL_METHOD, AMF_VIDEO_ENCODER_RATE_CONTROL_METHOD_CBR,
      AMF_VIDEO_ENCODER_TARGET_BITRATE, AMF_VIDEO_ENCODER_PEAK_BITRATE,
      AMF_VIDEO_ENCODER_VBV_BUFFER_SIZE, AMF_VIDEO_ENCODER_MAX_AU_SIZE,
      AMF_VIDEO_ENCODER_ENFORCE_HRD,
      AMF_VIDEO_ENCODER_QUALITY_PRESET, AMF_VIDEO_ENCODER_QUALITY_PRESET_SPEED,
      AMF_VIDEO_ENCODER_MAX_NUM_REFRAMES, AMF_VIDEO_ENCODER_RATE_CONTROL_SKIP_FRAME_ENABLE,
      AMF_VIDEO_ENCODER_FRAMERATE,
      AMF_VIDEO_ENCODER_FRAMESIZE, AMF_VIDEO_ENCODER_INPUT_COLOR_PROFILE,
      AMF_VIDEO_ENCODER_OUTPUT_COLOR_PROFILE,
      AMF_VIDEO_ENCODER_IDR_PERIOD, AMF_VIDEO_ENCODER_PROFILE, AMF_VIDEO_ENCODER_PROFILE_HIGH,
      AMF_VIDEO_ENCODER_FORCE_PICTURE_TYPE, AMF_VIDEO_ENCODER_PICTURE_TYPE_IDR,
      AMF_VIDEO_ENCODER_INSERT_SPS, AMF_VIDEO_ENCODER_QUERY_TIMEOUT,
      AMF_VIDEO_ENCODER_FILLER_DATA_ENABLE};
  static constexpr AmfCodec hevc{
      AMFVideoEncoder_HEVC, "AMD AMF (H.265)", AMF_VIDEO_ENCODER_HEVC_USAGE,
      AMF_VIDEO_ENCODER_HEVC_USAGE_LOW_LATENCY, AMF_VIDEO_ENCODER_HEVC_USAGE_ULTRA_LOW_LATENCY,
      AMF_VIDEO_ENCODER_HEVC_RATE_CONTROL_METHOD, AMF_VIDEO_ENCODER_HEVC_RATE_CONTROL_METHOD_CBR,
      AMF_VIDEO_ENCODER_HEVC_TARGET_BITRATE, AMF_VIDEO_ENCODER_HEVC_PEAK_BITRATE,
      AMF_VIDEO_ENCODER_HEVC_VBV_BUFFER_SIZE, AMF_VIDEO_ENCODER_HEVC_MAX_AU_SIZE,
      AMF_VIDEO_ENCODER_HEVC_ENFORCE_HRD,
      AMF_VIDEO_ENCODER_HEVC_QUALITY_PRESET, AMF_VIDEO_ENCODER_HEVC_QUALITY_PRESET_SPEED,
      AMF_VIDEO_ENCODER_HEVC_MAX_NUM_REFRAMES, AMF_VIDEO_ENCODER_HEVC_RATE_CONTROL_SKIP_FRAME_ENABLE,
      AMF_VIDEO_ENCODER_HEVC_FRAMERATE,
      AMF_VIDEO_ENCODER_HEVC_FRAMESIZE, AMF_VIDEO_ENCODER_HEVC_INPUT_COLOR_PROFILE,
      AMF_VIDEO_ENCODER_HEVC_OUTPUT_COLOR_PROFILE,
      AMF_VIDEO_ENCODER_HEVC_GOP_SIZE, AMF_VIDEO_ENCODER_HEVC_PROFILE, AMF_VIDEO_ENCODER_HEVC_PROFILE_MAIN,
      AMF_VIDEO_ENCODER_HEVC_FORCE_PICTURE_TYPE, AMF_VIDEO_ENCODER_HEVC_PICTURE_TYPE_IDR,
      AMF_VIDEO_ENCODER_HEVC_INSERT_HEADER, AMF_VIDEO_ENCODER_HEVC_QUERY_TIMEOUT,
      AMF_VIDEO_ENCODER_HEVC_FILLER_DATA_ENABLE};
  static constexpr AmfCodec av1{
      AMFVideoEncoder_AV1, "AMD AMF (AV1)", AMF_VIDEO_ENCODER_AV1_USAGE,
      AMF_VIDEO_ENCODER_AV1_USAGE_LOW_LATENCY, AMF_VIDEO_ENCODER_AV1_USAGE_ULTRA_LOW_LATENCY,
      AMF_VIDEO_ENCODER_AV1_RATE_CONTROL_METHOD, AMF_VIDEO_ENCODER_AV1_RATE_CONTROL_METHOD_CBR,
      AMF_VIDEO_ENCODER_AV1_TARGET_BITRATE, AMF_VIDEO_ENCODER_AV1_PEAK_BITRATE,
      AMF_VIDEO_ENCODER_AV1_VBV_BUFFER_SIZE, nullptr,
      AMF_VIDEO_ENCODER_AV1_ENFORCE_HRD,
      AMF_VIDEO_ENCODER_AV1_QUALITY_PRESET, AMF_VIDEO_ENCODER_AV1_QUALITY_PRESET_SPEED,
      AMF_VIDEO_ENCODER_AV1_MAX_NUM_REFRAMES, AMF_VIDEO_ENCODER_AV1_RATE_CONTROL_SKIP_FRAME,
      AMF_VIDEO_ENCODER_AV1_FRAMERATE,
      AMF_VIDEO_ENCODER_AV1_FRAMESIZE, AMF_VIDEO_ENCODER_AV1_INPUT_COLOR_PROFILE,
      AMF_VIDEO_ENCODER_AV1_OUTPUT_COLOR_PROFILE,
      AMF_VIDEO_ENCODER_AV1_GOP_SIZE, AMF_VIDEO_ENCODER_AV1_PROFILE, AMF_VIDEO_ENCODER_AV1_PROFILE_MAIN,
      AMF_VIDEO_ENCODER_AV1_FORCE_FRAME_TYPE, AMF_VIDEO_ENCODER_AV1_FORCE_FRAME_TYPE_KEY,
      AMF_VIDEO_ENCODER_AV1_FORCE_INSERT_SEQUENCE_HEADER, AMF_VIDEO_ENCODER_AV1_QUERY_TIMEOUT,
      AMF_VIDEO_ENCODER_AV1_FILLER_DATA};
  if (codec == VideoCodecType::AV1) return av1;
  return codec == VideoCodecType::H265 ? hevc : avc;
}

// Accept standard H.264 profiles (Baseline, Constrained Baseline, Main, High,
// Extended) emitted by AMF when CABAC/High or Main/Baseline fallback is active.
bool IsSupportedAvcSpsProfile(const uint8_t* nalu, size_t size) {
  if (size < 4) return false;  // NAL header, profile_idc, constraint flags, level_idc.
  switch (nalu[1]) {
    case 0x42:  // Baseline / Constrained Baseline
    case 0x4d:  // Main
    case 0x58:  // Extended
    case 0x64:  // High
      return true;
    default:
      return false;
  }
}

bool CheckComponentCaps(amf::AMFComponent* component, VideoCodecType codec,
                        bool hdr_10bit,
                        VideoResolutionLimits* out_limits = nullptr,
                        std::pair<int, int>* out_min_size = nullptr) {
  if (!component) return false;
  if (hdr_10bit && codec != VideoCodecType::H265 && codec != VideoCodecType::AV1) {
    return false;
  }
  amf::AMFCapsPtr caps;
  if (component->GetCaps(&caps) != AMF_OK || !caps) return false;
  const amf::AMF_ACCELERATION_TYPE accel = caps->GetAccelerationType();
  if (accel != amf::AMF_ACCEL_HARDWARE && accel != amf::AMF_ACCEL_GPU) {
    return false;
  }
  amf::AMFIOCapsPtr input;
  if (caps->GetInputCaps(&input) != AMF_OK || !input) return false;
  amf_int32 min_width = 0, max_width = 0, min_height = 0, max_height = 0;
  input->GetWidthRange(&min_width, &max_width);
  input->GetHeightRange(&min_height, &max_height);
  if (max_width < 2 || max_height < 2 || min_width > max_width ||
      min_height > max_height) {
    return false;
  }
  const amf::AMF_SURFACE_FORMAT required_format =
      hdr_10bit ? amf::AMF_SURFACE_P010 : amf::AMF_SURFACE_NV12;
  bool format_supported = false;
  const amf_int32 num_formats = input->GetNumOfFormats();
  for (amf_int32 i = 0; i < num_formats; ++i) {
    amf::AMF_SURFACE_FORMAT format = amf::AMF_SURFACE_UNKNOWN;
    amf_bool native = false;
    if (input->GetFormatAt(i, &format, &native) == AMF_OK &&
        format == required_format) {
      format_supported = true;
      break;
    }
  }
  if (!format_supported) return false;
  if (hdr_10bit && codec == VideoCodecType::H265) {
#ifdef AMF_VIDEO_ENCODER_HEVC_CAP_MAX_PROFILE
    amf_int64 max_profile = 0;
    if (caps->GetProperty(AMF_VIDEO_ENCODER_HEVC_CAP_MAX_PROFILE,
                          &max_profile) != AMF_OK ||
        max_profile < amf_int64(AMF_VIDEO_ENCODER_HEVC_PROFILE_MAIN_10)) {
      return false;
    }
#endif
  }
  if (out_limits) {
    *out_limits = {static_cast<int>(max_width), static_cast<int>(max_height)};
  }
  if (out_min_size) {
    *out_min_size = {std::max(2, static_cast<int>(min_width)),
                     std::max(2, static_cast<int>(min_height))};
  }
  return true;
}

bool ProbeAmfEncoderCapsOnDevice(amf::AMFFactory* factory, ID3D11Device* device,
                                 ID3D11DeviceContext* immediate,
                                 bool own_device, VideoCodecType codec,
                                 bool hdr_10bit) {
  if (!factory || !device ||
      (device->GetCreationFlags() & D3D11_CREATE_DEVICE_SINGLETHREADED)) {
    return false;
  }
  ComPtr<ID3D11DeviceContext> local_immediate;
  if (!immediate) {
    device->GetImmediateContext(&local_immediate);
    immediate = local_immediate.Get();
  }
  ComPtr<ID3D10Multithread> multithread;
  if (!immediate ||
      FAILED(immediate->QueryInterface(IID_PPV_ARGS(&multithread)))) {
    return false;
  }
  multithread->SetMultithreadProtected(TRUE);

  bool supported = false;
  amf::AMFContextPtr context;
  if (factory->CreateContext(&context) == AMF_OK && context &&
      context->InitDX11(device) == AMF_OK &&
      context->GetDX11Device() == device) {
    amf::AMFComponentPtr component;
    const auto& props = CodecProperties(codec);
    if (factory->CreateComponent(context, props.component, &component) ==
            AMF_OK &&
        component) {
      supported = CheckComponentCaps(component.GetPtr(), codec, hdr_10bit);
      // Never call Flush() on an uninitialized component; Terminate() only.
      component->Terminate();
      component.Release();
    }
    context->Terminate();
    context.Release();
  } else if (context) {
    context->Terminate();
    context.Release();
  }
  if (immediate) {
    if (own_device) {
      immediate->ClearState();
    }
    immediate->Flush();
  }
  return supported;
}

int ProbeCacheIndex(VideoCodecType codec, bool hdr_10bit) {
  int base = -1;
  switch (codec) {
    case VideoCodecType::H264:
      base = 0;
      break;
    case VideoCodecType::H265:
      base = 1;
      break;
    case VideoCodecType::AV1:
      base = 2;
      break;
    default:
      return -1;
  }
  return base * 2 + (hdr_10bit ? 1 : 0);
}

class AmfVideoEncoder final : public MediaCodec {
 public:
  AmfVideoEncoder(std::shared_ptr<SystemClock> clock, VideoCodecType codec, ID3D11Device* device,
                  bool capture_device)
      : clock_(std::move(clock)), codec_(codec), properties_(CodecProperties(codec)),
        device_(device), capture_device_(capture_device) {}

  ~AmfVideoEncoder() override {
    ResetComponent();
    if (context_) {
      context_->Terminate();
      context_.Release();
    }
    FlushImmediateContext();
    immediate_.Reset();
    device_.Reset();
  }

  int Init(const MediaCodecConfig& config) override {
    std::lock_guard lock(mutex_);
    initialized_ = false;
    color_initialized_ = false;
    consecutive_failures_ = 0;
    active_color_ = {};
    hdr_10bit_disabled_ = false;
    active_hdr_10bit_.store(false, std::memory_order_release);
    config_ = config;
    input_frame_rate_ = config.max_frame_rate;
    if (config.init_width < 2 || config.init_height < 2 ||
        config.key_frame_interval <= 0 ||
        config.max_frame_rate <= 0 || config.max_frame_rate > 240) {
      return -1;
    }
    if (!BindDevice(device_.Get())) {
      LOG_WARN("{} could not bind the {} D3D11 device", properties_.name,
               capture_device_ ? "capture" : "CPU upload");
      return -1;
    }
    amf::AMFComponentPtr probe_component;
    const auto result = AmfFactory()->CreateComponent(
        context_, properties_.component, &probe_component);
    if (result != AMF_OK || !probe_component) {
      LOG_WARN("{} unavailable (AMF status {})", properties_.name,
               static_cast<int>(result));
      return -1;
    }
    // Query hardware caps and resolution limits without calling
    // probe_component->Init(); the actual VCN encode session is initialized
    // once on the first frame after its true colorimetry is known.
    ReadResolutionCaps(probe_component.GetPtr());
    const bool want_10bit =
        config_.video_hdr_10bit &&
        (codec_ == VideoCodecType::H265 || codec_ == VideoCodecType::AV1);
    bool caps_ok = false;
    bool use_10bit = false;
    VideoResolutionLimits limits = resolution_limits_;
    std::pair<int, int> min_size = minimum_size_;
    if (want_10bit &&
        CheckComponentCaps(probe_component.GetPtr(), codec_, true, &limits,
                           &min_size)) {
      caps_ok = true;
      use_10bit = true;
    } else {
      if (want_10bit) {
        hdr_10bit_disabled_ = true;
        LOG_WARN("{} 10-bit HDR P010 unavailable in caps; falling back to 8-bit NV12",
                 properties_.name);
      }
      caps_ok = CheckComponentCaps(probe_component.GetPtr(), codec_, false,
                                   &limits, &min_size);
    }
    probe_component->Terminate();
    probe_component.Release();
    if (!caps_ok) {
      LOG_WARN("{} hardware capabilities unavailable on this adapter",
               properties_.name);
      return -1;
    }
    resolution_limits_ = limits;
    minimum_size_ = min_size;
    const auto fitted = FitToCaps(config.init_width, config.init_height);
    size_t bytes = 0;
    if (fitted.first < minimum_size_.first || fitted.second < minimum_size_.second ||
        fitted.first > resolution_limits_.max_width ||
        fitted.second > resolution_limits_.max_height ||
        !GetNv12FrameSize(fitted.first, fitted.second, &bytes)) {
      return -1;
    }
    active_hdr_10bit_.store(use_10bit, std::memory_order_release);
    config_.init_bitrate =
        ClampEncoderTargetBitrate(config_.init_bitrate, config_.max_bitrate);
    frame_rate_ = config_.av1_level.FrameRate(
        fitted.first, fitted.second, config_.max_frame_rate);
    size_ = {};
    force_idr_ = true;
    initialized_ = true;
    return 0;
  }

  std::pair<int, int> PrepareEncodeResolution(int width, int height) override {
    std::lock_guard lock(mutex_);
    if (!initialized_ || HasPersistentHevcTimeout()) return {};
    const auto size = FitToCaps(width, height);
    size_t bytes = 0;
    if (size.first < minimum_size_.first || size.second < minimum_size_.second ||
        size.first > resolution_limits_.max_width ||
        size.second > resolution_limits_.max_height ||
        !GetNv12FrameSize(size.first, size.second, &bytes)) {
      return {};
    }
    if (!component_) {
      const bool device_lost = FAILED(device_->GetDeviceRemovedReason());
      if (device_lost && (capture_device_ || !RecreateCpuDevice())) {
        FailEncoder("D3D11 device unavailable");
        return {};
      }
      return size;
    }
    return EnsureConfigured(size.first, size.second) ? size_ : std::pair<int, int>{};
  }

  bool SupportsNativeFrameInput(MiniRtcNativeVideoFrameType type) const override {
    if (!capture_device_) return false;
    return active_hdr_10bit_.load(std::memory_order_acquire)
               ? (type == MiniRtcNativeVideoFrameD3D11P010)
               : (type == MiniRtcNativeVideoFrameD3D11Nv12);
  }

  bool IsVideoHdr10Active() const override {
    return active_hdr_10bit_.load(std::memory_order_acquire);
  }

  VideoResolutionLimits GetEncoderResolutionLimits() const override {
    std::lock_guard lock(mutex_);
    return resolution_limits_;
  }

  std::string GetEncoderName() const override {
    if (active_hdr_10bit_.load(std::memory_order_acquire)) {
      if (codec_ == VideoCodecType::H265) return "AMD AMF (H.265 10-bit)";
      if (codec_ == VideoCodecType::AV1) return "AMD AMF (AV1 10-bit)";
    }
    return properties_.name;
  }

  bool HasPersistentHevcTimeout() const override {
    // The capture-adapter selector can still try WMF. Only the final HEVC
    // fallback needs to tell the transport that the stream cannot progress.
    return !capture_device_ && codec_ == VideoCodecType::H265 && consecutive_failures_ >= 2;
  }

  int ForceIdr() override {
    std::lock_guard lock(mutex_);
    force_idr_ = true;
    return 0;
  }

  bool SupportsLtrRpi() const override {
    return ltr_enabled_.load(std::memory_order_acquire);
  }

  int NotifyFrameAcknowledged(uint64_t frame_id) override {
    if (!ltr_enabled_.load(std::memory_order_acquire)) return -1;
    std::lock_guard lock(ltr_mutex_);
    ltr_controller_.OnFrameAcknowledged(frame_id);
    return 0;
  }

  int RequestLtrRecovery(uint64_t damaged_frame_id = 0) override {
    if (!ltr_enabled_.load(std::memory_order_acquire) || !clock_) return -1;
    std::lock_guard lock(ltr_mutex_);
    return ltr_controller_.RequestRecovery(damaged_frame_id,
                                           clock_->CurrentTimeMs())
               ? 0
               : -1;
  }

  void SetNextDirtyRects(const MiniRtcDirtyRect* rects,
                         size_t rect_count) override {
    std::lock_guard lock(mutex_);
    pending_dirty_rects_.clear();
    if (rects && rect_count > 0) {
      const size_t clamped = (std::min)(rect_count, kMaxDirtyRectsPerFrame);
      pending_dirty_rects_.assign(rects, rects + clamped);
    }
  }

  int SetTargetBitrate(int bitrate) override {
    if (bitrate <= 0) return -1;
    std::lock_guard lock(mutex_);
    bitrate = ClampEncoderTargetBitrate(bitrate, config_.max_bitrate);
    if (!component_) {
      if (!initialized_ || HasPersistentHevcTimeout()) return -1;
      config_.init_bitrate = bitrate;
      return 0;
    }
    if (bitrate == config_.init_bitrate) return 0;
    const bool screen_content =
        config_.video_content_type == MiniRtcVideoContentTypeScreenContent;
    const auto rc = ComputeAmfScreenRateControl(
        bitrate, config_.max_bitrate, frame_rate_, screen_content);
    const bool increasing = rc.target_bitrate_bps > config_.init_bitrate;
    // Keep PeakBitrate >= TargetBitrate across live updates in both directions.
    if (increasing) {
      component_->SetProperty(properties_.peak_bitrate,
                              amf_int64(rc.peak_bitrate_bps));
    }
    if (component_->SetProperty(properties_.bitrate,
                                amf_int64(rc.target_bitrate_bps)) != AMF_OK) {
      return -1;
    }
    if (!increasing) {
      component_->SetProperty(properties_.peak_bitrate,
                              amf_int64(rc.peak_bitrate_bps));
    }
    config_.init_bitrate = static_cast<int>(rc.target_bitrate_bps);
    if (screen_content) {
      component_->SetProperty(properties_.vbv_buffer_size,
                              amf_int64(rc.vbv_buffer_bits));
      if (properties_.max_au_size && rc.max_au_size_bits > 0) {
        component_->SetProperty(properties_.max_au_size,
                                amf_int64(rc.max_au_size_bits));
      }
    }
    return 0;
  }

  int SetTargetFrameRate(int fps) override {
    if (fps <= 0 || fps > 240) return -1;
    std::lock_guard lock(mutex_);
    config_.max_frame_rate = fps;
    if (!component_) {
      if (!initialized_ || HasPersistentHevcTimeout()) return -1;
      input_frame_rate_ =
          std::min(input_frame_rate_ > 0 ? input_frame_rate_ : fps, fps);
      frame_rate_ = fps;
      return 0;
    }
    return ChangeFrameRate(fps);
  }

  int SetInputFrameRate(int fps) override {
    if (fps <= 0 || fps > 240) return -1;
    std::lock_guard lock(mutex_);
    input_frame_rate_ = std::min(fps, config_.max_frame_rate);
    if (!component_) {
      return (initialized_ && !HasPersistentHevcTimeout()) ? 0 : -1;
    }
    return ChangeFrameRate(fps);
  }

  bool SupportsInputFrameRateUpdates() const override { return true; }
  bool PrefersAdmissionFrameRate() const override { return true; }

  int GetResolution(int* width, int* height) const override {
    if (!width || !height) return -1;
    std::lock_guard lock(mutex_);
    if (component_) {
      *width = size_.first;
      *height = size_.second;
      return 0;
    }
    if (!initialized_) return -1;
    const auto fitted = FitToCaps(config_.init_width, config_.init_height);
    *width = fitted.first;
    *height = fitted.second;
    return (fitted.first > 0 && fitted.second > 0) ? 0 : -1;
  }

  int Encode(const RawFrame& raw, std::function<int(const EncodedFrame&)> callback) override {
    std::unique_lock lock(mutex_);
    if (!initialized_) return -1;
    const int width = static_cast<int>(raw.Width()), height = static_cast<int>(raw.Height());
    if (!raw.NativeFrame()) {
      size_t bytes = 0;
      if (!raw.Buffer() || !GetNv12FrameSize(raw.Width(), raw.Height(), &bytes) || raw.Size() < bytes)
        return -1;
    }
    const bool hdr10_active = active_hdr_10bit_.load(std::memory_order_acquire);
    VideoColorInfo frame_color = GetNativeVideoFrameVideoColor(raw.NativeFrame());
    if (hdr10_active) {
      if (!frame_color.IsHdr()) {
        frame_color = active_color_.IsHdr()
                          ? active_color_
                          : VideoColorInfo::Hdr10Default(false);
      } else {
        frame_color.bit_depth = MiniRtcVideoBitDepth10;
      }
    }
    const bool initial_configure = !component_ && !color_initialized_;
    const bool color_changed =
        !initial_configure && !frame_color.SameSignaling(active_color_);
    if (initial_configure) {
      active_color_ = frame_color;
      color_initialized_ = true;
      if (!ConfigureWithHdrFallback(width, height, true, raw.NativeFrame())) {
        return -1;
      }
    } else if (color_changed) {
      active_color_ = frame_color;
      LOG_INFO("{} updating colorimetry: matrix={} transfer={} range={}",
               GetEncoderName(),
               active_color_.IsBt2020() ? "BT.2020"
                                        : (active_color_.IsBt709() ? "BT.709" : "BT.601"),
               active_color_.transfer == MiniRtcColorTransferPqSt2084
                   ? "PQ-ST2084"
                   : (active_color_.transfer == MiniRtcColorTransferHlg ? "HLG" : "SDR"),
               active_color_.IsFullRange() ? "full" : "limited");
      if (!ConfigureWithHdrFallback(width, height, true, raw.NativeFrame())) {
        return -1;
      }
    } else {
      if (frame_color.hdr_metadata.valid &&
          frame_color != active_color_) {
        active_color_.hdr_metadata = frame_color.hdr_metadata;
        if (component_) {
          ApplyHdrMetadata(component_.GetPtr());
        }
      }
      if (!EnsureConfigured(width, height)) {
        return -1;
      }
    }
    amf::AMFSurfacePtr surface;
    if (!FillSurface(raw, surface)) {
      if (FAILED(device_->GetDeviceRemovedReason())) return FailEncoder("D3D11 device lost during upload");
      if (!raw.NativeFrame()) return FailEncoder("CPU frame upload failed");
      return -1;
    }
    const auto timing = sample_clock_.Next(raw.CapturedTimestamp(), clock_->CurrentTimeUs(), frame_rate_);
    surface->SetPts(timing.time_100ns);
    surface->SetDuration(timing.duration_100ns);
    const bool periodic_idr =
        !config_.UseDesktopRealtimeRateControl() &&
        config_.key_frame_interval > 0 &&
        frame_number_ % config_.key_frame_interval == 0;
    const bool requested_idr =
        force_idr_ || frame_number_ == 0 || periodic_idr;
    LtrFramePlan ltr_plan;
    {
      std::lock_guard ltr_lock(ltr_mutex_);
      ltr_plan = ltr_controller_.PlanNextFrame(requested_idr,
                                               clock_->CurrentTimeMs());
    }
    const bool key_requested = requested_idr || ltr_plan.force_idr;
    if (key_requested && !RequestKeyFrame(surface)) return FailEncoder("keyframe request failed");
    if (ltr_enabled_.load(std::memory_order_acquire)) {
      ApplyLtrProperties(surface.GetPtr(), ltr_plan, key_requested);
    }
    if (!key_requested && !pending_dirty_rects_.empty()) {
      ApplyDirtyRectRoi(surface.GetPtr(), width, height);
    }
    pending_dirty_rects_.clear();
    if (component_->SubmitInput(surface) != AMF_OK) return FailEncoder("input submission failed");
    ++submitted_frame_count_;
    amf::AMFDataPtr data;
    const auto deadline = Clock::now() + std::chrono::milliseconds(250);
    while (Clock::now() < deadline) {
      const auto poll_started = Clock::now();
      const auto result = component_->QueryOutput(&data);
      if (result == AMF_OK && data) break;
      // Waiting cannot make progress if the encoder needs another input.
      if (result != AMF_REPEAT && result != AMF_OK) return FailEncoder("output query failed");
      if (Clock::now() - poll_started < std::chrono::microseconds(500)) WaitForOutput();
    }
    if (!data) return FailEncoder("output timed out");
    if (data->GetPts() != timing.time_100ns) return FailEncoder("unexpected output timestamp");
    amf::AMFBufferPtr buffer(data);
    if (!buffer || !buffer->GetNative() || !buffer->GetSize()) return FailEncoder("empty bitstream");
    const auto* bytes = static_cast<const uint8_t*>(buffer->GetNative());
    bool key_frame = false;
    if (!ValidateBitstream(bytes, buffer->GetSize(), key_frame) || (key_requested && !key_frame))
      return FailEncoder("invalid bitstream or missing keyframe");
    EncodedFrame encoded(bytes, buffer->GetSize(), raw.Width(), raw.Height());
    encoded.SetEncodedWidth(raw.Width());
    encoded.SetEncodedHeight(raw.Height());
    encoded.SetCapturedTimestamp(raw.CapturedTimestamp());
    encoded.SetEncodedTimestamp(clock_->CurrentTimeUs());
    encoded.SetFrameType(key_frame ? VideoFrameType::kVideoFrameKey : VideoFrameType::kVideoFrameDelta);
    encoded.SetEncoderFrameId(ltr_plan.frame_id);
    encoded.SetLtrMarked(ltr_plan.mark_as_ltr);
    encoded.SetLtrRecovery(ltr_plan.use_ltr_recovery);
    if (codec_ == VideoCodecType::H264) {
      h264_parser_.ParseBitstream(bytes, buffer->GetSize());
      if (const auto qp = h264_parser_.GetLastSliceQp()) encoded.SetQp(*qp, 0, 51, false);
    }
    consecutive_failures_ = 0;
    force_idr_ = false;
    ++frame_number_;
    lock.unlock();
    if (callback) callback(encoded);
    return 0;
  }

 private:
  void FlushImmediateContext() {
    if (immediate_) {
      if (!capture_device_) {
        immediate_->ClearState();
      }
      immediate_->Flush();
    }
  }

  bool BindDevice(ID3D11Device* device) {
    auto* factory = AmfFactory();
    if (!factory || !device || (device->GetCreationFlags() & D3D11_CREATE_DEVICE_SINGLETHREADED))
      return false;
    ComPtr<ID3D11DeviceContext> immediate;
    device->GetImmediateContext(&immediate);
    ComPtr<ID3D10Multithread> multithread;
    if (!immediate || FAILED(immediate.As(&multithread))) return false;
    multithread->SetMultithreadProtected(TRUE);
    amf::AMFContextPtr context;
    if (factory->CreateContext(&context) != AMF_OK || !context ||
        context->InitDX11(device) != AMF_OK || context->GetDX11Device() != device) {
      if (context) {
        context->Terminate();
        context.Release();
      }
      if (!capture_device_) {
        immediate->ClearState();
      }
      immediate->Flush();
      return false;
    }
    ResetComponent();
    if (context_) {
      context_->Terminate();
      context_.Release();
    }
    FlushImmediateContext();
    immediate_.Reset();
    device_.Reset();
    context_ = std::move(context);
    immediate_ = std::move(immediate);
    device_ = device;
    return true;
  }

  bool RecreateCpuDevice() {
    ComPtr<IDXGIDevice> dxgi;
    ComPtr<IDXGIAdapter> adapter;
    ComPtr<ID3D11Device> replacement;
    return SUCCEEDED(device_.As(&dxgi)) && SUCCEEDED(dxgi->GetAdapter(&adapter)) &&
           SUCCEEDED(D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                                       D3D11_CREATE_DEVICE_VIDEO_SUPPORT, nullptr, 0,
                                       D3D11_SDK_VERSION, &replacement, nullptr, nullptr)) &&
           BindDevice(replacement.Get());
  }

  template <typename T>
  bool SetProperty(amf::AMFComponent* component, const wchar_t* name, T value) const {
    const auto result = component->SetProperty(name, value);
    if (result == AMF_OK) return true;
    char property[96]{};
    WideCharToMultiByte(CP_UTF8, 0, name, -1, property, sizeof(property), nullptr, nullptr);
    LOG_WARN("{} rejected {} (AMF status {})", properties_.name,
             property, static_cast<int>(result));
    return false;
  }

  void ReadResolutionCaps(amf::AMFComponent* component) {
    amf::AMFCapsPtr caps;
    amf::AMFIOCapsPtr input;
    if (component->GetCaps(&caps) != AMF_OK || !caps ||
        caps->GetInputCaps(&input) != AMF_OK || !input) return;
    amf_int32 min_width = 0, max_width = 0, min_height = 0, max_height = 0;
    input->GetWidthRange(&min_width, &max_width);
    input->GetHeightRange(&min_height, &max_height);
    if (max_width < 2 || max_height < 2 || min_width > max_width || min_height > max_height)
      return;
    resolution_limits_ = {max_width, max_height};
    minimum_size_ = {std::max(2, min_width), std::max(2, min_height)};
  }

  std::pair<int, int> FitToCaps(int width, int height) const {
    return FitVideoResolution(width, height, 0, 0, resolution_limits_, 8192 * 8192);
  }

  bool Configure(int width, int height, bool fit_initial_size = false) {
    if (!context_ || width < 2 || height < 2 || config_.key_frame_interval <= 0 ||
        config_.max_frame_rate <= 0 || config_.max_frame_rate > 240) return false;
    ResetComponent();
    amf::AMFComponentPtr component;
    auto result = AmfFactory()->CreateComponent(context_, properties_.component, &component);
    // Terminate before the AMF smart pointer releases the component, flushing
    // only when component->Init() actually succeeded.
    bool component_initialized = false;
    auto terminate = [&component_initialized](amf::AMFComponent* failed) {
      if (component_initialized) {
        failed->Flush();
      }
      failed->Terminate();
    };
    std::unique_ptr<amf::AMFComponent, decltype(terminate)> terminate_on_failure(
        component.GetPtr(), terminate);
    if (result != AMF_OK || !component) {
      LOG_WARN("{} unavailable (AMF status {})", properties_.name, static_cast<int>(result));
      return false;
    }
    const auto usage = config_.UseDesktopRealtimeRateControl()
                           ? properties_.ultra_low_latency : properties_.low_latency;
    if (!SetProperty(component, properties_.usage, usage)) return false;
    if (fit_initial_size) {
      ReadResolutionCaps(component);
      const auto size = FitToCaps(width, height);
      width = size.first;
      height = size.second;
    }
    size_t bytes = 0;
    if (width < minimum_size_.first || height < minimum_size_.second ||
        width > resolution_limits_.max_width || height > resolution_limits_.max_height ||
        !GetNv12FrameSize(width, height, &bytes))
      return false;
    const int target_fps =
        (input_frame_rate_ > 0 && input_frame_rate_ < config_.max_frame_rate)
            ? input_frame_rate_
            : config_.max_frame_rate;
    const int fps = config_.av1_level.FrameRate(width, height, target_fps);
    const int bitrate = ClampEncoderTargetBitrate(config_.init_bitrate, config_.max_bitrate);
    // On desktop realtime streams, disable periodic automatic IDR insertion
    // (gop = 0) and rely on Periodic Intra Refresh plus on-demand ForceIdr()
    // so steady-state play is free of periodic giant IDR spikes.
    const bool desktop_realtime = config_.UseDesktopRealtimeRateControl();
    const int gop = (desktop_realtime ||
                     (codec_ != VideoCodecType::AV1 && config_.key_frame_interval > 1000))
                        ? 0 : config_.key_frame_interval;
    const bool use_10bit =
        config_.video_hdr_10bit && !hdr_10bit_disabled_ &&
        (codec_ == VideoCodecType::H265 || codec_ == VideoCodecType::AV1);
    if (use_10bit && !active_color_.IsHdr()) {
      active_color_ = VideoColorInfo::Hdr10Default(false);
    }
    const amf_int64 selected_profile =
        (use_10bit && codec_ == VideoCodecType::H265)
            ? amf_int64(AMF_VIDEO_ENCODER_HEVC_PROFILE_MAIN_10)
            : properties_.profile_value;
    bool profile_set = SetProperty(component, properties_.profile, selected_profile);
    if (!profile_set && codec_ == VideoCodecType::H264) {
      profile_set =
          SetProperty(component, properties_.profile,
                      amf_int64(AMF_VIDEO_ENCODER_PROFILE_MAIN)) ||
          SetProperty(component, properties_.profile,
                      amf_int64(AMF_VIDEO_ENCODER_PROFILE_CONSTRAINED_BASELINE));
    }
    if (!profile_set ||
        !SetProperty(component, properties_.rate_control, properties_.cbr) ||
        !SetProperty(component, properties_.bitrate, amf_int64(bitrate)) ||
        !SetProperty(component, properties_.frame_rate, AMFConstructRate(fps, 1)) ||
        !SetProperty(component, properties_.frame_size, AMFConstructSize(width, height)) ||
        !SetProperty(component, properties_.gop, amf_int64(gop)))
      return false;
    if (use_10bit) {
      if (codec_ == VideoCodecType::H265) {
#ifdef AMF_VIDEO_ENCODER_HEVC_COLOR_BIT_DEPTH
        if (!SetProperty(component, AMF_VIDEO_ENCODER_HEVC_COLOR_BIT_DEPTH,
                         amf_int64(AMF_COLOR_BIT_DEPTH_10))) {
          return false;
        }
#endif
      } else if (codec_ == VideoCodecType::AV1) {
#ifdef AMF_VIDEO_ENCODER_AV1_COLOR_BIT_DEPTH
        if (!SetProperty(component, AMF_VIDEO_ENCODER_AV1_COLOR_BIT_DEPTH,
                         amf_int64(AMF_COLOR_BIT_DEPTH_10))) {
          return false;
        }
#endif
      }
    }
    const bool screen_content =
        config_.video_content_type == MiniRtcVideoContentTypeScreenContent;
    if (screen_content)
      SetProperty(component, properties_.filler_data, false);
    // Tag VUI/color profile explicitly from the active frame color metadata
    // (BT.2020 PQ for HDR 10-bit, BT.709 full-range for SDR DXGI capture,
    // BT.601 limited-range for legacy/CPU NV12 inputs).
    const bool use_2020 = use_10bit || active_color_.IsBt2020();
    const bool is_full = active_color_.IsFullRange();
    amf_int64 color_profile = AMF_VIDEO_CONVERTER_COLOR_PROFILE_601;
    amf_int64 fallback_profile = AMF_VIDEO_CONVERTER_COLOR_PROFILE_601;
    if (use_2020) {
      color_profile = is_full ? AMF_VIDEO_CONVERTER_COLOR_PROFILE_FULL_2020
                              : AMF_VIDEO_CONVERTER_COLOR_PROFILE_2020;
      fallback_profile = AMF_VIDEO_CONVERTER_COLOR_PROFILE_2020;
    } else if (active_color_.IsBt709()) {
      color_profile = is_full ? AMF_VIDEO_CONVERTER_COLOR_PROFILE_FULL_709
                              : AMF_VIDEO_CONVERTER_COLOR_PROFILE_709;
      fallback_profile = AMF_VIDEO_CONVERTER_COLOR_PROFILE_709;
    } else {
      color_profile = is_full ? AMF_VIDEO_CONVERTER_COLOR_PROFILE_FULL_601
                              : AMF_VIDEO_CONVERTER_COLOR_PROFILE_601;
      fallback_profile = AMF_VIDEO_CONVERTER_COLOR_PROFILE_601;
    }
    if (!SetProperty(component, properties_.input_color, color_profile) &&
        !SetProperty(component, properties_.input_color, fallback_profile))
      return false;
    if (!SetProperty(component, properties_.output_color, color_profile) &&
        !SetProperty(component, properties_.output_color, fallback_profile))
      return false;

    const amf_int64 amf_primaries =
        use_2020 ? amf_int64(AMF_COLOR_PRIMARIES_BT2020)
                 : amf_int64(AMF_COLOR_PRIMARIES_BT709);
    amf_int64 amf_transfer = amf_int64(AMF_COLOR_TRANSFER_CHARACTERISTIC_BT709);
    if (use_10bit || active_color_.transfer == MiniRtcColorTransferPqSt2084) {
      amf_transfer = amf_int64(AMF_COLOR_TRANSFER_CHARACTERISTIC_SMPTE2084);
    } else if (active_color_.transfer == MiniRtcColorTransferHlg) {
      amf_transfer = amf_int64(AMF_COLOR_TRANSFER_CHARACTERISTIC_ARIB_STD_B67);
    }

    if (codec_ == VideoCodecType::H265) {
#ifdef AMF_VIDEO_ENCODER_HEVC_NOMINAL_RANGE
      component->SetProperty(
          AMF_VIDEO_ENCODER_HEVC_NOMINAL_RANGE,
          amf_int64(is_full ? AMF_VIDEO_ENCODER_HEVC_NOMINAL_RANGE_FULL
                            : AMF_VIDEO_ENCODER_HEVC_NOMINAL_RANGE_STUDIO));
#elif defined(AMF_VIDEO_ENCODER_HEVC_OUTPUT_FULL_RANGE_COLOR)
      component->SetProperty(AMF_VIDEO_ENCODER_HEVC_OUTPUT_FULL_RANGE_COLOR,
                             is_full);
#endif
#ifdef AMF_VIDEO_ENCODER_HEVC_INPUT_COLOR_PRIMARIES
      component->SetProperty(AMF_VIDEO_ENCODER_HEVC_INPUT_COLOR_PRIMARIES,
                             amf_primaries);
#endif
#ifdef AMF_VIDEO_ENCODER_HEVC_OUTPUT_COLOR_PRIMARIES
      component->SetProperty(AMF_VIDEO_ENCODER_HEVC_OUTPUT_COLOR_PRIMARIES,
                             amf_primaries);
#endif
#ifdef AMF_VIDEO_ENCODER_HEVC_INPUT_TRANSFER_CHARACTERISTIC
      component->SetProperty(
          AMF_VIDEO_ENCODER_HEVC_INPUT_TRANSFER_CHARACTERISTIC, amf_transfer);
#endif
#ifdef AMF_VIDEO_ENCODER_HEVC_OUTPUT_TRANSFER_CHARACTERISTIC
      component->SetProperty(
          AMF_VIDEO_ENCODER_HEVC_OUTPUT_TRANSFER_CHARACTERISTIC, amf_transfer);
#endif
    } else if (codec_ == VideoCodecType::H264) {
#ifdef AMF_VIDEO_ENCODER_INPUT_FULL_RANGE_COLOR
      component->SetProperty(AMF_VIDEO_ENCODER_INPUT_FULL_RANGE_COLOR, is_full);
#endif
#ifdef AMF_VIDEO_ENCODER_OUTPUT_FULL_RANGE_COLOR
      component->SetProperty(AMF_VIDEO_ENCODER_OUTPUT_FULL_RANGE_COLOR, is_full);
#elif defined(AMF_VIDEO_ENCODER_FULL_RANGE_COLOR)
      component->SetProperty(AMF_VIDEO_ENCODER_FULL_RANGE_COLOR, is_full);
#endif
#ifdef AMF_VIDEO_ENCODER_INPUT_COLOR_PRIMARIES
      component->SetProperty(AMF_VIDEO_ENCODER_INPUT_COLOR_PRIMARIES,
                             amf_primaries);
#endif
#ifdef AMF_VIDEO_ENCODER_OUTPUT_COLOR_PRIMARIES
      component->SetProperty(AMF_VIDEO_ENCODER_OUTPUT_COLOR_PRIMARIES,
                             amf_primaries);
#endif
#ifdef AMF_VIDEO_ENCODER_INPUT_TRANSFER_CHARACTERISTIC
      component->SetProperty(
          AMF_VIDEO_ENCODER_INPUT_TRANSFER_CHARACTERISTIC, amf_transfer);
#endif
#ifdef AMF_VIDEO_ENCODER_OUTPUT_TRANSFER_CHARACTERISTIC
      component->SetProperty(
          AMF_VIDEO_ENCODER_OUTPUT_TRANSFER_CHARACTERISTIC, amf_transfer);
#endif
    } else if (codec_ == VideoCodecType::AV1) {
#ifdef AMF_VIDEO_ENCODER_AV1_INPUT_COLOR_PRIMARIES
      component->SetProperty(AMF_VIDEO_ENCODER_AV1_INPUT_COLOR_PRIMARIES,
                             amf_primaries);
#endif
#ifdef AMF_VIDEO_ENCODER_AV1_OUTPUT_COLOR_PRIMARIES
      component->SetProperty(AMF_VIDEO_ENCODER_AV1_OUTPUT_COLOR_PRIMARIES,
                             amf_primaries);
#endif
#ifdef AMF_VIDEO_ENCODER_AV1_INPUT_TRANSFER_CHARACTERISTIC
      component->SetProperty(
          AMF_VIDEO_ENCODER_AV1_INPUT_TRANSFER_CHARACTERISTIC, amf_transfer);
#endif
#ifdef AMF_VIDEO_ENCODER_AV1_OUTPUT_TRANSFER_CHARACTERISTIC
      component->SetProperty(
          AMF_VIDEO_ENCODER_AV1_OUTPUT_TRANSFER_CHARACTERISTIC, amf_transfer);
#endif
    }
    if (codec_ == VideoCodecType::H264) {
      if (!SetProperty(component, AMF_VIDEO_ENCODER_B_PIC_PATTERN, amf_int64(0)))
        return false;
#ifdef AMF_VIDEO_ENCODER_MAX_CONSECUTIVE_BPICTURES
      component->SetProperty(AMF_VIDEO_ENCODER_MAX_CONSECUTIVE_BPICTURES,
                             amf_int64(0));
#endif
#ifdef AMF_VIDEO_ENCODER_B_REFERENCE_ENABLE
      component->SetProperty(AMF_VIDEO_ENCODER_B_REFERENCE_ENABLE, false);
#endif
#ifdef AMF_VIDEO_ENCODER_MAX_NUM_TEMPORAL_LAYERS
      component->SetProperty(AMF_VIDEO_ENCODER_MAX_NUM_TEMPORAL_LAYERS,
                             amf_int64(1));
#endif
#ifdef AMF_VIDEO_ENCODER_CABAC_ENABLE
      // Enable CABAC entropy coding for High/Main profile (~10-15% bitrate
      // efficiency gain) while keeping zero B-frames and low-latency zero-reorder.
      component->SetProperty(AMF_VIDEO_ENCODER_CABAC_ENABLE,
                             amf_int64(AMF_VIDEO_ENCODER_CABAC));
#endif
    }
    if (codec_ == VideoCodecType::AV1) {
      // The default requires 64x16 alignment, which excludes 1920x1080.
      if (!SetProperty(component, AMF_VIDEO_ENCODER_AV1_ALIGNMENT_MODE,
                       amf_int64(AMF_VIDEO_ENCODER_AV1_ALIGNMENT_MODE_NO_RESTRICTIONS))) return false;
      if (config_.av1_level.number && !SetProperty(component, AMF_VIDEO_ENCODER_AV1_LEVEL,
                                                 amf_int64(config_.av1_level.Index()))) return false;
      if (width >= 1280 && height >= 720) {
        SetProperty(component, AMF_VIDEO_ENCODER_AV1_TILES_PER_FRAME, amf_int64(4));
      }
    }
    // Best-effort low-latency tuning across H.264, H.265, and AV1: speed
    // preset, single reference frame, no RC frame skipping, bounded peak rate,
    // tight 1.5-frame HRD/VBV + MaxAUSize ceiling, Periodic Intra Refresh, and
    // zero-reorder VUI/temporal signaling.
    SetProperty(component, properties_.quality_preset, properties_.speed_preset);
    bool ltr_configured = false;
    bool h264_low_latency_poc2 = false;
    if (codec_ == VideoCodecType::H264) {
      // Enable LOWLATENCY_MODE (POC mode 2, zero reorder delay) before
      // evaluating LTR: AMF H.264 has no standalone VUI max_num_reorder_frames
      // property, so max_num_reframes must remain 1 unless POC mode 2 is
      // confirmed active.
      h264_low_latency_poc2 =
          SetProperty(component, AMF_VIDEO_ENCODER_LOWLATENCY_MODE, true);
      if (h264_low_latency_poc2) {
        amf_bool low_latency_active = false;
        if (component->GetProperty(AMF_VIDEO_ENCODER_LOWLATENCY_MODE,
                                   &low_latency_active) == AMF_OK &&
            !low_latency_active) {
          h264_low_latency_poc2 = false;
        }
      }
#if defined(AMF_VIDEO_ENCODER_MAX_LTR_FRAMES) && \
    defined(AMF_VIDEO_ENCODER_MARK_CURRENT_WITH_LTR_INDEX) && \
    defined(AMF_VIDEO_ENCODER_FORCE_LTR_REFERENCE_BITFIELD)
      const auto h264_ltr_gate = ResolveAmfH264ZeroReorderPolicy(
          h264_low_latency_poc2, /*zero_b_frames=*/true,
          /*ltr_requested=*/true, desktop_realtime);
      if (h264_ltr_gate.allow_ltr &&
          component->SetProperty(AMF_VIDEO_ENCODER_MAX_LTR_FRAMES,
                                 amf_int64(2)) == AMF_OK) {
#ifdef AMF_VIDEO_ENCODER_LTR_MODE
        component->SetProperty(AMF_VIDEO_ENCODER_LTR_MODE,
                               amf_int64(AMF_VIDEO_ENCODER_LTR_MODE_KEEP_UNUSED));
#endif
        amf_bool low_latency_still_active = true;
        if (component->GetProperty(AMF_VIDEO_ENCODER_LOWLATENCY_MODE,
                                   &low_latency_still_active) == AMF_OK &&
            !low_latency_still_active) {
          component->SetProperty(AMF_VIDEO_ENCODER_MAX_LTR_FRAMES,
                                 amf_int64(0));
          SetProperty(component, AMF_VIDEO_ENCODER_LOWLATENCY_MODE, true);
          LOG_WARN("{} disabled H.264 LTR because driver cleared LOWLATENCY_MODE",
                   properties_.name);
        } else {
          ltr_configured = true;
        }
      }
#endif
    } else if (codec_ == VideoCodecType::H265) {
#if defined(AMF_VIDEO_ENCODER_HEVC_MAX_LTR_FRAMES) && \
    defined(AMF_VIDEO_ENCODER_HEVC_MARK_CURRENT_WITH_LTR_INDEX) && \
    defined(AMF_VIDEO_ENCODER_HEVC_FORCE_LTR_REFERENCE_BITFIELD)
      if (component->SetProperty(AMF_VIDEO_ENCODER_HEVC_MAX_LTR_FRAMES,
                                 amf_int64(2)) == AMF_OK) {
#ifdef AMF_VIDEO_ENCODER_HEVC_LTR_MODE
        component->SetProperty(
            AMF_VIDEO_ENCODER_HEVC_LTR_MODE,
            amf_int64(AMF_VIDEO_ENCODER_HEVC_LTR_MODE_KEEP_UNUSED));
#endif
        ltr_configured = true;
      }
#endif
    }
    const AmfH264ZeroReorderDecision h264_reorder_policy =
        ResolveAmfH264ZeroReorderPolicy(
            h264_low_latency_poc2, /*zero_b_frames=*/true, ltr_configured,
            desktop_realtime);
    const int64_t effective_max_reframes =
        (codec_ == VideoCodecType::H264)
            ? h264_reorder_policy.max_num_reframes
            : (ltr_configured ? 3 : 1);
    SetProperty(component, properties_.max_num_reframes,
                amf_int64(effective_max_reframes));
    SetProperty(component, properties_.skip_frame, false);
    const auto rc = ComputeAmfScreenRateControl(
        bitrate, config_.max_bitrate, fps, screen_content);
    SetProperty(component, properties_.peak_bitrate,
                amf_int64(rc.peak_bitrate_bps));
    if (screen_content) {
      SetProperty(component, properties_.vbv_buffer_size,
                  amf_int64(rc.vbv_buffer_bits));
      if (properties_.max_au_size && rc.max_au_size_bits > 0) {
        component->SetProperty(properties_.max_au_size,
                               amf_int64(rc.max_au_size_bits));
      }
      SetProperty(component, properties_.enforce_hrd, rc.enforce_hrd);
    }
    if (codec_ == VideoCodecType::H265) {
      SetProperty(component, AMF_VIDEO_ENCODER_HEVC_LOWLATENCY_MODE, true);
      SetProperty(component, AMF_VIDEO_ENCODER_HEVC_PREENCODE_ENABLE, false);
      SetProperty(component, AMF_VIDEO_ENCODER_HEVC_HIGH_MOTION_QUALITY_BOOST_ENABLE, false);
      component->SetProperty(AMF_VIDEO_ENCODER_HEVC_PRE_ANALYSIS_ENABLE, false);
      // Enforce single temporal layer (no B-frames / zero reorder in SPS/VUI).
      component->SetProperty(AMF_VIDEO_ENCODER_HEVC_MAX_NUM_TEMPORAL_LAYERS, amf_int64(1));
      if (desktop_realtime) {
        const int64_t ctbs = ComputeAmfIntraRefreshUnitsPerSlot(width, height, 64);
        if (ctbs > 0) {
          component->SetProperty(
              AMF_VIDEO_ENCODER_HEVC_INTRA_REFRESH_NUM_CTBS_PER_SLOT,
              amf_int64(ctbs));
        }
      }
    } else if (codec_ == VideoCodecType::H264) {
      SetProperty(component, AMF_VIDEO_ENCODER_PREENCODE_ENABLE,
                  amf_int64(AMF_VIDEO_ENCODER_PREENCODE_DISABLED));
      SetProperty(component, AMF_VIDEO_ENCODER_HIGH_MOTION_QUALITY_BOOST_ENABLE, false);
      component->SetProperty(AMF_VIDEO_ENCODER_PRE_ANALYSIS_ENABLE, false);
      component->SetProperty(AMF_VIDEO_ENCODER_ADAPTIVE_MINIGOP, false);
      if (h264_reorder_policy.allow_intra_refresh) {
        const int64_t mbs = ComputeAmfIntraRefreshUnitsPerSlot(width, height, 16);
        if (mbs > 0) {
          component->SetProperty(
              AMF_VIDEO_ENCODER_INTRA_REFRESH_NUM_MBS_PER_SLOT,
              amf_int64(mbs));
        }
      }
    } else if (codec_ == VideoCodecType::AV1) {
      component->SetProperty(AMF_VIDEO_ENCODER_AV1_ORDER_HINT, false);
      if (desktop_realtime) {
        component->SetProperty(
            AMF_VIDEO_ENCODER_AV1_INTRA_REFRESH_MODE,
            amf_int64(AMF_VIDEO_ENCODER_AV1_INTRA_REFRESH_MODE__CONTINUOUS));
      }
    }
    const amf::AMF_SURFACE_FORMAT surface_format =
        use_10bit ? amf::AMF_SURFACE_P010 : amf::AMF_SURFACE_NV12;
    if (use_10bit) {
      ApplyHdrMetadata(component.GetPtr());
    }
    result = component->Init(surface_format, width, height);
    if (result != AMF_OK) {
      LOG_WARN("{} rejected {}x{} ({}, AMF status {})", properties_.name,
               width, height, use_10bit ? "P010 10-bit" : "NV12",
               static_cast<int>(result));
      return false;
    }
    component_initialized = true;
    component->SetProperty(properties_.query_timeout, amf_int64(4));
    if (!poll_timer_.IsValid())
      poll_timer_.Attach(CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                               TIMER_MODIFY_STATE | SYNCHRONIZE));
    component_ = std::move(component);
    terminate_on_failure.release();
    submitted_frame_count_ = 0;
    active_hdr_10bit_.store(use_10bit, std::memory_order_release);
    ltr_enabled_.store(ltr_configured, std::memory_order_release);
    {
      std::lock_guard ltr_lock(ltr_mutex_);
      ltr_controller_.SetEnabled(ltr_configured);
    }
    size_ = {width, height};
    frame_rate_ = fps;
    config_.init_bitrate = bitrate;
    force_idr_ = true;
    return true;
  }

  void ApplyHdrMetadata(amf::AMFComponent* component) const {
    if (!component || !context_) return;
    if (!active_hdr_10bit_.load(std::memory_order_acquire) &&
        !(config_.video_hdr_10bit && !hdr_10bit_disabled_)) {
      return;
    }
#if defined(AMF_VIDEO_ENCODER_HEVC_INPUT_HDR_METADATA) ||  \
    defined(AMF_VIDEO_ENCODER_HEVC_OUTPUT_HDR_METADATA) || \
    defined(AMF_VIDEO_ENCODER_AV1_INPUT_HDR_METADATA) ||   \
    defined(AMF_VIDEO_ENCODER_AV1_OUTPUT_HDR_METADATA)
    amf::AMFBufferPtr hdr_buffer;
    if (context_->AllocBuffer(amf::AMF_MEMORY_HOST, sizeof(AMFHDRMetadata),
                              &hdr_buffer) != AMF_OK ||
        !hdr_buffer || !hdr_buffer->GetNative()) {
      return;
    }
    auto* hdr = static_cast<AMFHDRMetadata*>(hdr_buffer->GetNative());
    std::memset(hdr, 0, sizeof(*hdr));
    // BT.2020 primaries & D65 white point in 0.00002 units.
    hdr->redPrimary[0] = 35400u;
    hdr->redPrimary[1] = 14600u;
    hdr->greenPrimary[0] = 8500u;
    hdr->greenPrimary[1] = 39850u;
    hdr->bluePrimary[0] = 6550u;
    hdr->bluePrimary[1] = 2300u;
    hdr->whitePoint[0] = 15635u;
    hdr->whitePoint[1] = 16450u;
    const auto& meta = active_color_.hdr_metadata;
    const uint32_t max_nits =
        (meta.valid && meta.max_display_mastering_luminance > 0u)
            ? (meta.max_display_mastering_luminance <= 10000u
                   ? meta.max_display_mastering_luminance
                   : 10000u)
            : 1000u;
    hdr->maxMasteringLuminance = max_nits * 10000u;
    hdr->minMasteringLuminance =
        (meta.valid && meta.min_display_mastering_luminance > 0u &&
         meta.min_display_mastering_luminance < hdr->maxMasteringLuminance)
            ? meta.min_display_mastering_luminance
            : 50u;
    hdr->maxContentLightLevel =
        static_cast<amf_uint16>((meta.valid && meta.max_cll > 0u)
                                    ? meta.max_cll
                                    : static_cast<uint16_t>(1000u));
    hdr->maxFrameAverageLightLevel =
        static_cast<amf_uint16>((meta.valid && meta.max_fall > 0u)
                                    ? meta.max_fall
                                    : static_cast<uint16_t>(400u));
    const amf::AMFVariant hdr_variant(
        static_cast<amf::AMFInterface*>(hdr_buffer.GetPtr()));
    if (codec_ == VideoCodecType::H265) {
#ifdef AMF_VIDEO_ENCODER_HEVC_INPUT_HDR_METADATA
      component->SetProperty(AMF_VIDEO_ENCODER_HEVC_INPUT_HDR_METADATA,
                             hdr_variant);
#endif
#ifdef AMF_VIDEO_ENCODER_HEVC_OUTPUT_HDR_METADATA
      component->SetProperty(AMF_VIDEO_ENCODER_HEVC_OUTPUT_HDR_METADATA,
                             hdr_variant);
#endif
    } else if (codec_ == VideoCodecType::AV1) {
#ifdef AMF_VIDEO_ENCODER_AV1_INPUT_HDR_METADATA
      component->SetProperty(AMF_VIDEO_ENCODER_AV1_INPUT_HDR_METADATA,
                             hdr_variant);
#endif
#ifdef AMF_VIDEO_ENCODER_AV1_OUTPUT_HDR_METADATA
      component->SetProperty(AMF_VIDEO_ENCODER_AV1_OUTPUT_HDR_METADATA,
                             hdr_variant);
#endif
    }
#endif
  }

  bool ConfigureWithHdrFallback(int width, int height, bool fit_initial_size,
                                const MiniRtcNativeVideoFrame* native_frame) {
    if (HasPersistentHevcTimeout()) return false;
    const bool device_lost = FAILED(device_->GetDeviceRemovedReason());
    if (device_lost && (capture_device_ || !RecreateCpuDevice())) {
      FailEncoder("D3D11 device unavailable");
      return false;
    }
    if (Configure(width, height, fit_initial_size)) return true;
    if (config_.video_hdr_10bit && !hdr_10bit_disabled_) {
      hdr_10bit_disabled_ = true;
      active_hdr_10bit_.store(false, std::memory_order_release);
      ResetHdrColorToSdr(active_color_);
      LOG_WARN("{} 10-bit HDR P010 init failed; falling back to 8-bit NV12",
               properties_.name);
      if (native_frame &&
          native_frame->type == MiniRtcNativeVideoFrameD3D11P010) {
        return false;
      }
      if (Configure(width, height, fit_initial_size)) return true;
    }
    if (device_lost || consecutive_failures_ != 0 ||
        FAILED(device_->GetDeviceRemovedReason())) {
      FailEncoder("encoder could not reopen");
    }
    return false;
  }

  bool EnsureConfigured(int width, int height) {
    if (HasPersistentHevcTimeout()) return false;
    if (component_ && size_ == std::make_pair(width, height)) return true;
    const bool device_lost = FAILED(device_->GetDeviceRemovedReason());
    if (device_lost && (capture_device_ || !RecreateCpuDevice())) {
      FailEncoder("D3D11 device unavailable");
      return false;
    }
    if (Configure(width, height)) return true;
    if (device_lost || consecutive_failures_ != 0 || FAILED(device_->GetDeviceRemovedReason()))
      FailEncoder("encoder could not reopen");
    return false;
  }

  int FailEncoder(const char* reason) {
    // Discard any queued output before accepting another PTS. Configure()
    // starts the replacement stream with a keyframe and fresh headers.
    ResetComponent();
    ++consecutive_failures_;
    LOG_WARN("{}: {}", properties_.name, reason);
    if (HasPersistentHevcTimeout())
      LOG_ERROR("AMD AMF HEVC encoding stopped after repeated failures; switch to AV1 and reconnect");
    return -1;
  }

  void ResetComponent() {
    if (component_) {
      if (submitted_frame_count_ > 0 &&
          (!device_ || SUCCEEDED(device_->GetDeviceRemovedReason()))) {
        const auto drain_deadline =
            Clock::now() + std::chrono::milliseconds(15);
        AMF_RESULT drain_status = component_->Drain();
        while (drain_status == AMF_INPUT_FULL &&
               Clock::now() < drain_deadline) {
          const auto poll_started = Clock::now();
          amf::AMFDataPtr drained;
          const AMF_RESULT query_status = component_->QueryOutput(&drained);
          if (query_status == AMF_EOF ||
              (query_status != AMF_OK && query_status != AMF_REPEAT)) {
            break;
          }
          if (query_status == AMF_REPEAT &&
              Clock::now() - poll_started < std::chrono::microseconds(500)) {
            WaitForOutput();
          }
          drain_status = component_->Drain();
        }
        if (drain_status == AMF_OK) {
          while (Clock::now() < drain_deadline) {
            const auto poll_started = Clock::now();
            amf::AMFDataPtr drained;
            const AMF_RESULT query_status = component_->QueryOutput(&drained);
            if (query_status == AMF_EOF) {
              break;
            }
            if (query_status == AMF_OK && drained) {
              continue;
            }
            if (query_status != AMF_REPEAT && query_status != AMF_OK) {
              break;
            }
            if (Clock::now() - poll_started < std::chrono::microseconds(500)) {
              WaitForOutput();
            }
          }
        }
      }
      component_->Flush();
      component_->Terminate();
    }
    component_.Release();
    dx11_surface_pool_.clear();
    roi_surface_.Release();
    roi_surface_dims_ = {0, 0};
    surface_pool_size_ = {0, 0};
    ltr_enabled_.store(false, std::memory_order_release);
    {
      std::lock_guard ltr_lock(ltr_mutex_);
      ltr_controller_.SetEnabled(false);
    }
    FlushImmediateContext();
    size_ = {};
    frame_number_ = 0;
    submitted_frame_count_ = 0;
    av1_sequence_ = {};
    h264_parser_.Reset();
    sample_clock_.Reset();
  }

  int ChangeFrameRate(int fps) {
    if (!component_ || size_.first <= 0 || size_.second <= 0) return -1;
    fps = config_.av1_level.FrameRate(size_.first, size_.second, std::min(fps, config_.max_frame_rate));
    if (fps == frame_rate_) return 0;
    if (component_->SetProperty(properties_.frame_rate, AMFConstructRate(fps, 1)) != AMF_OK)
      return -1;
    frame_rate_ = fps;
    if (config_.video_content_type == MiniRtcVideoContentTypeScreenContent) {
      const auto rc = ComputeAmfScreenRateControl(
          config_.init_bitrate, config_.max_bitrate, frame_rate_, true);
      component_->SetProperty(properties_.vbv_buffer_size,
                              amf_int64(rc.vbv_buffer_bits));
      if (properties_.max_au_size && rc.max_au_size_bits > 0) {
        component_->SetProperty(properties_.max_au_size,
                                amf_int64(rc.max_au_size_bits));
      }
    }
    return 0;
  }

  bool AcquireDx11Surface(int width, int height, amf::AMFSurfacePtr& surface) {
    const amf::AMF_SURFACE_FORMAT desired_fmt =
        active_hdr_10bit_.load(std::memory_order_acquire)
            ? amf::AMF_SURFACE_P010
            : amf::AMF_SURFACE_NV12;
    if (surface_pool_size_ != std::make_pair(width, height) ||
        surface_pool_format_ != desired_fmt) {
      dx11_surface_pool_.clear();
      surface_pool_size_ = {width, height};
      surface_pool_format_ = desired_fmt;
    }
    for (auto& candidate : dx11_surface_pool_) {
      if (!candidate) continue;
      // COM-style refcount check: 2 on Acquire means the pool holds the sole
      // reference, so the driver is completely done with this backing texture.
      const amf_long refs = candidate->Acquire();
      candidate->Release();
      if (refs == 2) {
        // Clear per-frame properties (e.g. forced IDR / header insertion) from
        // previous submissions before reusing the pooled surface.
        candidate->Clear();
        surface = candidate;
        return true;
      }
    }
    amf::AMFSurfacePtr fresh;
    if (context_->AllocSurface(amf::AMF_MEMORY_DX11, desired_fmt,
                               width, height, &fresh) != AMF_OK ||
        !fresh) {
      return false;
    }
    if (dx11_surface_pool_.size() < kMaxSurfacePoolSize) {
      dx11_surface_pool_.push_back(fresh);
    }
    surface = std::move(fresh);
    return true;
  }

  bool FillSurface(const RawFrame& raw, amf::AMFSurfacePtr& surface) {
    const auto* native = raw.NativeFrame();
    if (!native) return UploadCpuSurface(raw, surface);
    if (!SupportsNativeFrameInput(native->type)) return false;
    const bool is_p010 = active_hdr_10bit_.load(std::memory_order_acquire);
    const DXGI_FORMAT expected_dxgi =
        is_p010 ? DXGI_FORMAT_P010 : DXGI_FORMAT_NV12;
    auto* texture = static_cast<ID3D11Texture2D*>(
        is_p010 ? native->payload.d3d11_p010.texture
                : native->payload.d3d11_nv12.texture);
    if (!texture ||
        !AcquireDx11Surface(static_cast<int>(raw.Width()),
                            static_cast<int>(raw.Height()), surface))
      return false;
    auto* plane = surface ? surface->GetPlaneAt(0) : nullptr;
    if (!plane) return false;
    auto* target = static_cast<ID3D11Texture2D*>(plane->GetNative());
    if (!target) return false;
    D3D11_TEXTURE2D_DESC desc{};
    target->GetDesc(&desc);
    if (desc.Format != expected_dxgi || desc.Width < raw.Width() || desc.Height < raw.Height()) return false;
    const D3D11_BOX box{0, 0, 0, raw.Width(), raw.Height(), 1};
    ComPtr<ID3D11Device> source_device;
    texture->GetDevice(&source_device);
    texture->GetDesc(&desc);
    ComPtr<IDXGIKeyedMutex> sync;
    if (source_device.Get() != device_.Get() || desc.Format != expected_dxgi ||
        desc.Width != raw.Width() || desc.Height != raw.Height() ||
        FAILED(texture->QueryInterface(IID_PPV_ARGS(&sync))) || sync->AcquireSync(0, 100) != S_OK)
      return false;
    // The encoder may keep its input for reference frames. Copy into an
    // AMF-owned surface before handing the capture slot back to its pool.
    immediate_->CopySubresourceRegion(target, 0, 0, 0, 0, texture, 0, &box);
    return SUCCEEDED(sync->ReleaseSync(0)) && SUCCEEDED(device_->GetDeviceRemovedReason());
  }

  bool UploadCpuSurface(const RawFrame& raw, amf::AMFSurfacePtr& surface) {
    const int width = static_cast<int>(raw.Width());
    const int height = static_cast<int>(raw.Height());
    const auto* pixels = raw.Buffer();
    const bool is_p010 = active_hdr_10bit_.load(std::memory_order_acquire);
    const amf::AMF_SURFACE_FORMAT fmt =
        is_p010 ? amf::AMF_SURFACE_P010 : amf::AMF_SURFACE_NV12;
    if (context_->AllocSurface(amf::AMF_MEMORY_HOST, fmt,
                               width, height, &surface) != AMF_OK || !surface)
      return false;

    auto* y = surface->GetPlaneAt(0);
    auto* uv = surface->GetPlaneAt(1);
    const int min_pitch = is_p010 ? width * 2 : width;
    if (!y || !uv || y->GetHPitch() < min_pitch || uv->GetHPitch() < min_pitch ||
        y->GetHeight() < height || uv->GetHeight() < height / 2)
      return false;
    auto* y_pixels = static_cast<uint8_t*>(y->GetNative());
    auto* uv_pixels = static_cast<uint8_t*>(uv->GetNative());
    if (!y_pixels || !uv_pixels) return false;

    const auto* source_uv = pixels + static_cast<size_t>(width) * height;
    if (is_p010) {
      const SdrColor src_sdr = GetNativeVideoFrameColor(raw.NativeFrame());
      if (!ConvertSdrNv12ToHdr10P010(
              pixels, static_cast<size_t>(width), source_uv,
              static_cast<size_t>(width), width, height, src_sdr,
              active_color_.IsFullRange(),
              reinterpret_cast<uint16_t*>(y_pixels),
              static_cast<size_t>(y->GetHPitch()),
              reinterpret_cast<uint16_t*>(uv_pixels),
              static_cast<size_t>(uv->GetHPitch()))) {
        return false;
      }
      return surface->Convert(amf::AMF_MEMORY_DX11) == AMF_OK &&
             SUCCEEDED(device_->GetDeviceRemovedReason());
    }

    // AMF owns the plane offsets and padding, including during the DX11 upload.
    return libyuv::NV12Copy(pixels, width, source_uv, width, y_pixels, y->GetHPitch(),
                            uv_pixels, uv->GetHPitch(), width, height) == 0 &&
           surface->Convert(amf::AMF_MEMORY_DX11) == AMF_OK &&
           SUCCEEDED(device_->GetDeviceRemovedReason());
  }

  bool RequestKeyFrame(amf::AMFSurface* surface) const {
    return surface->SetProperty(properties_.force_picture, properties_.key_picture) == AMF_OK &&
           surface->SetProperty(properties_.insert_header, true) == AMF_OK &&
           (codec_ != VideoCodecType::H264 || surface->SetProperty(AMF_VIDEO_ENCODER_INSERT_PPS, true) == AMF_OK);
  }

  void ApplyLtrProperties(amf::AMFSurface* surface, const LtrFramePlan& plan,
                          bool key_requested) const {
    if (!surface) return;
    (void)key_requested;
    if (codec_ == VideoCodecType::H264) {
#ifdef AMF_VIDEO_ENCODER_FORCE_LTR_REFERENCE_BITFIELD
      if (!key_requested && plan.use_ltr_recovery) {
        surface->SetProperty(AMF_VIDEO_ENCODER_FORCE_LTR_REFERENCE_BITFIELD,
                             amf_int64(1LL << plan.ltr_use_slot));
      }
#endif
#ifdef AMF_VIDEO_ENCODER_MARK_CURRENT_WITH_LTR_INDEX
      if (plan.mark_as_ltr) {
        surface->SetProperty(AMF_VIDEO_ENCODER_MARK_CURRENT_WITH_LTR_INDEX,
                             amf_int64(plan.ltr_mark_slot));
      }
#endif
    } else if (codec_ == VideoCodecType::H265) {
#ifdef AMF_VIDEO_ENCODER_HEVC_FORCE_LTR_REFERENCE_BITFIELD
      if (!key_requested && plan.use_ltr_recovery) {
        surface->SetProperty(
            AMF_VIDEO_ENCODER_HEVC_FORCE_LTR_REFERENCE_BITFIELD,
            amf_int64(1LL << plan.ltr_use_slot));
      }
#endif
#ifdef AMF_VIDEO_ENCODER_HEVC_MARK_CURRENT_WITH_LTR_INDEX
      if (plan.mark_as_ltr) {
        surface->SetProperty(
            AMF_VIDEO_ENCODER_HEVC_MARK_CURRENT_WITH_LTR_INDEX,
            amf_int64(plan.ltr_mark_slot));
      }
#endif
    }
  }

  void ApplyDirtyRectRoi(amf::AMFSurface* surface, int width, int height) {
    if (!surface || !context_ || pending_dirty_rects_.empty() ||
        width <= 0 || height <= 0) {
      return;
    }
    const wchar_t* roi_prop = nullptr;
    if (codec_ == VideoCodecType::H264) {
#ifdef AMF_VIDEO_ENCODER_ROI_DATA
      roi_prop = AMF_VIDEO_ENCODER_ROI_DATA;
#endif
    } else if (codec_ == VideoCodecType::H265) {
#ifdef AMF_VIDEO_ENCODER_HEVC_ROI_DATA
      roi_prop = AMF_VIDEO_ENCODER_HEVC_ROI_DATA;
#endif
    } else if (codec_ == VideoCodecType::AV1) {
#ifdef AMF_VIDEO_ENCODER_AV1_ROI_DATA
      roi_prop = AMF_VIDEO_ENCODER_AV1_ROI_DATA;
#endif
    }
    if (!roi_prop) return;

    const uint32_t block_size = AmfRoiBlockSizePixels(
        codec_ == VideoCodecType::H265, codec_ == VideoCodecType::AV1);
    const auto roi = BuildAmfRoiImportanceMap(
        static_cast<uint32_t>(width), static_cast<uint32_t>(height), block_size,
        pending_dirty_rects_.data(), pending_dirty_rects_.size(),
        &roi_importance_scratch_);
    if (!roi.applied || roi.cols == 0 || roi.rows == 0) return;

    const std::pair<int, int> dims{static_cast<int>(roi.cols),
                                   static_cast<int>(roi.rows)};
    if (!roi_surface_ || roi_surface_dims_ != dims) {
      roi_surface_.Release();
      if (context_->AllocSurface(amf::AMF_MEMORY_HOST, amf::AMF_SURFACE_GRAY32,
                                 dims.first, dims.second, &roi_surface_) !=
              AMF_OK ||
          !roi_surface_) {
        return;
      }
      roi_surface_dims_ = dims;
    }
    auto* plane = roi_surface_->GetPlaneAt(0);
    if (!plane || !plane->GetNative()) return;
    auto* dst = static_cast<uint8_t*>(plane->GetNative());
    const int pitch = plane->GetHPitch();
    if (pitch < dims.first * static_cast<int>(sizeof(uint32_t))) return;
    for (int row = 0; row < dims.second; ++row) {
      std::memcpy(
          dst + static_cast<size_t>(row) * static_cast<size_t>(pitch),
          roi_importance_scratch_.data() +
              static_cast<size_t>(row) * static_cast<size_t>(dims.first),
          static_cast<size_t>(dims.first) * sizeof(uint32_t));
    }
    surface->SetProperty(
        roi_prop, amf::AMFVariant(static_cast<amf::AMFInterface*>(
                      roi_surface_.GetPtr())));
  }

  bool ValidateBitstream(const uint8_t* bytes, size_t size, bool& key) {
    if (codec_ == VideoCodecType::AV1) {
      Av1TemporalUnit unit;
      if (!ReadAv1TemporalUnit(bytes, size, av1_sequence_, unit) || !unit.has_picture ||
          !config_.av1_level.Allows(av1_sequence_.level_index, av1_sequence_.high_tier)) return false;
      key = unit.key_frame;
      return !key || unit.has_sequence;
    }
    const bool hevc = codec_ == VideoCodecType::H265;
    const auto nalus = wmf::AnnexBNalus(bytes, size, hevc);
    bool sps = false, pps = false, vps = !hevc, picture = false;
    for (const auto& nalu : nalus) {
      if (!hevc && nalu.type == 7 &&
          !IsSupportedAvcSpsProfile(bytes + nalu.offset, nalu.size))
        return false;
      key |= nalu.IsKeySlice(hevc);
      picture |= hevc ? nalu.type <= 31 : (nalu.type == 1 || nalu.type == 5);
      sps |= nalu.type == (hevc ? 33 : 7);
      pps |= nalu.type == (hevc ? 34 : 8);
      vps |= hevc && nalu.type == 32;
    }
    return picture && (!key || (sps && pps && vps));
  }

  void WaitForOutput() {
    if (poll_timer_.IsValid()) {
      LARGE_INTEGER delay{};
      delay.QuadPart = -5'000;
      if (SetWaitableTimerEx(poll_timer_.Get(), &delay, 0, nullptr, nullptr, nullptr, 0) &&
          WaitForSingleObject(poll_timer_.Get(), 10) == WAIT_OBJECT_0) return;
      poll_timer_.Close();
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }

  const std::shared_ptr<SystemClock> clock_;
  const VideoCodecType codec_;
  const AmfCodec& properties_;
  ComPtr<ID3D11Device> device_;
  const bool capture_device_;
  ComPtr<ID3D11DeviceContext> immediate_;
  amf::AMFContextPtr context_;
  amf::AMFComponentPtr component_;
  static constexpr size_t kMaxSurfacePoolSize = 4;
  std::vector<amf::AMFSurfacePtr> dx11_surface_pool_;
  std::pair<int, int> surface_pool_size_{0, 0};
  amf::AMF_SURFACE_FORMAT surface_pool_format_ = amf::AMF_SURFACE_NV12;
  Microsoft::WRL::Wrappers::HandleT<Microsoft::WRL::Wrappers::HandleTraits::HANDLENullTraits> poll_timer_;
  mutable std::mutex mutex_;
  MediaCodecConfig config_;
  VideoResolutionLimits resolution_limits_{8192, 8192};
  std::pair<int, int> minimum_size_{2, 2};
  std::pair<int, int> size_;
  Av1Sequence av1_sequence_;
  H264BitstreamParser h264_parser_;
  EncoderSampleClock sample_clock_;
  std::atomic<unsigned> consecutive_failures_{0};
  uint64_t frame_number_ = 0;
  uint64_t submitted_frame_count_ = 0;
  int frame_rate_ = 60;
  int input_frame_rate_ = 60;
  bool force_idr_ = true;
  bool initialized_ = false;
  bool color_initialized_ = false;
  std::atomic<bool> active_hdr_10bit_{false};
  bool hdr_10bit_disabled_ = false;
  VideoColorInfo active_color_{};
  mutable std::mutex ltr_mutex_;
  LtrRpiController ltr_controller_;
  std::atomic<bool> ltr_enabled_{false};
  std::vector<MiniRtcDirtyRect> pending_dirty_rects_;
  std::vector<uint32_t> roi_importance_scratch_;
  amf::AMFSurfacePtr roi_surface_;
  std::pair<int, int> roi_surface_dims_{0, 0};
};
}  // namespace

bool HasAmdAdapterWithoutNvidia() {
  ComPtr<IDXGIFactory1> factory;
  if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) return false;
  bool has_amd = false;
  for (UINT index = 0;; ++index) {
    ComPtr<IDXGIAdapter1> adapter;
    if (FAILED(factory->EnumAdapters1(index, &adapter))) break;
    DXGI_ADAPTER_DESC1 desc{};
    if (FAILED(adapter->GetDesc1(&desc)) ||
        (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) {
      continue;
    }
    if (desc.VendorId == kNvidiaAdapterVendorId) return false;
    if (desc.VendorId == kAmdAdapterVendorId) has_amd = true;
  }
  return has_amd;
}

bool ProbeAmfVideoEncoderSupport(VideoCodecType codec, bool hdr_10bit) {
  const int cache_index = ProbeCacheIndex(codec, hdr_10bit);
  if (cache_index < 0) return false;
  if (hdr_10bit && codec != VideoCodecType::H265 && codec != VideoCodecType::AV1) {
    return false;
  }

  static std::mutex cache_mutex;
  static std::array<int8_t, 6> cached = {-1, -1, -1, -1, -1, -1};
  std::lock_guard<std::mutex> lock(cache_mutex);
  if (cached[static_cast<size_t>(cache_index)] >= 0) {
    return cached[static_cast<size_t>(cache_index)] != 0;
  }

  bool supported = false;
  if (auto* factory = AmfFactory()) {
    ComPtr<IDXGIFactory1> dxgi_factory;
    if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&dxgi_factory)))) {
      for (UINT index = 0;; ++index) {
        ComPtr<IDXGIAdapter1> adapter;
        if (FAILED(dxgi_factory->EnumAdapters1(index, &adapter))) break;
        DXGI_ADAPTER_DESC1 desc{};
        if (FAILED(adapter->GetDesc1(&desc)) ||
            (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) ||
            desc.VendorId != kAmdAdapterVendorId) {
          continue;
        }
        ComPtr<ID3D11Device> amd_device;
        ComPtr<ID3D11DeviceContext> amd_context;
        if (FAILED(D3D11CreateDevice(
                adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                D3D11_CREATE_DEVICE_VIDEO_SUPPORT, nullptr, 0,
                D3D11_SDK_VERSION, &amd_device, nullptr, &amd_context))) {
          continue;
        }
        supported = ProbeAmfEncoderCapsOnDevice(
            factory, amd_device.Get(), amd_context.Get(), true, codec,
            hdr_10bit);
        amd_context.Reset();
        amd_device.Reset();
        if (supported) break;
      }
    }
  }

  cached[static_cast<size_t>(cache_index)] = supported ? 1 : 0;
  return supported;
}

std::unique_ptr<MediaCodec> CreateAmfVideoEncoder(
    const std::shared_ptr<SystemClock>& clock, VideoCodecType codec,
    ID3D11Device* device, const MediaCodecConfig& config) {
  if (codec != VideoCodecType::H264 && codec != VideoCodecType::H265 &&
      codec != VideoCodecType::AV1) return nullptr;
  if (!AmfFactory()) return nullptr;
  if (device) {
    auto encoder = std::make_unique<AmfVideoEncoder>(clock, codec, device, true);
    if (encoder->Init(config) == 0) return encoder;
    return nullptr;
  }

  // CPU input still needs an AMD D3D11 device. Probe each adapter so an
  // integrated GPU without the requested codec cannot mask a discrete GPU.
  ComPtr<IDXGIFactory1> factory;
  if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) return nullptr;
  for (UINT index = 0;; ++index) {
    ComPtr<IDXGIAdapter1> adapter;
    if (FAILED(factory->EnumAdapters1(index, &adapter))) break;
    DXGI_ADAPTER_DESC1 desc{};
    if (FAILED(adapter->GetDesc1(&desc)) ||
        (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) ||
        desc.VendorId != kAmdAdapterVendorId) continue;
    constexpr UINT flags = D3D11_CREATE_DEVICE_VIDEO_SUPPORT;
    ComPtr<ID3D11Device> amd_device;
    if (FAILED(D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                                 flags, nullptr, 0, D3D11_SDK_VERSION, &amd_device,
                                 nullptr, nullptr))) continue;
    auto encoder = std::make_unique<AmfVideoEncoder>(clock, codec, amd_device.Get(), false);
    if (encoder->Init(config) == 0) return encoder;
  }
  return nullptr;
}

bool CheckIsAmf10BitEncodeSupported(VideoCodecType codec) {
  if (codec != VideoCodecType::H265 && codec != VideoCodecType::AV1) {
    return false;
  }
  return ProbeAmfVideoEncoderSupport(codec, true);
}
}  // namespace minirtc
