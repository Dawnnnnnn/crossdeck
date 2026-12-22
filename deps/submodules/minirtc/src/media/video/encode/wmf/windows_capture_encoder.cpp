/*
 * @Author: DI JUNKUN
 * @Date: 2026-11-28
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#include "video_encoder_factory.h"

#include <atomic>
#include <chrono>

#include "d3d11_capture_feedback.h"
#include "wmf_video_encoder.h"

#if defined(MINIRTC_USE_AMF)
#include "amf/amf_video_encoder.h"
#endif

namespace minirtc {
namespace {
using Microsoft::WRL::ComPtr;

// Negotiation precedes capture. Bind to the actual texture's device on the
// encode queue, including after a display switch. Statistics can read the
// published encoder concurrently without extending a transport lock.
class WindowsCaptureEncoder final : public MediaCodec {
 public:
  WindowsCaptureEncoder(std::shared_ptr<SystemClock> clock, VideoCodecType codec)
      : clock_(std::move(clock)), codec_(codec) {}
  ~WindowsCaptureEncoder() override {
    std::atomic_store(&active_, std::shared_ptr<MediaCodec>{});
    ReleaseFeedback();
    observed_device_.Reset();
  }

  int Init(const MediaCodecConfig& config) override {
    ReleaseFeedback();
    observed_device_.Reset();
    using_capture_adapter_ = false;
    using_amf_ = false;
    retry_default_after_ = {};
    config_ = config;
    input_fps_ = config.max_frame_rate;
    deferred_amd_init_.store(false, std::memory_order_release);
    deferred_amd_hdr_10bit_.store(false, std::memory_order_release);
#if defined(MINIRTC_USE_AMF)
    // On pure AMD systems without NVIDIA, defer creating the initial encoder
    // until the first frame arrives so we bind directly to the capture adapter
    // instead of creating a transient Adapter-0 AMF session discarded 17ms later.
    if (HasAmdAdapterWithoutNvidia() &&
        ProbeAmfVideoEncoderSupport(codec_, config.video_hdr_10bit)) {
      std::atomic_store(&active_, std::shared_ptr<MediaCodec>{});
      deferred_amd_hdr_10bit_.store(config.video_hdr_10bit,
                                    std::memory_order_release);
      deferred_amd_init_.store(true, std::memory_order_release);
      LOG_INFO("Deferring AMD AMF {} encoder creation until first capture frame",
               VideoCodecMime(codec_));
      return 0;
    }
#endif
    auto initial = CreateInitialEncoder(config);
    if (!initial) return -1;
    std::atomic_store(&active_, std::shared_ptr<MediaCodec>(std::move(initial)));
    return 0;
  }

  std::pair<int, int> PrepareEncodeResolutionForFrame(
      const RawFrame& raw, int w, int h) override {
    SelectSource(raw, w, h);
    return PrepareEncodeResolution(w, h);
  }

  std::pair<int, int> PrepareEncodeResolution(int w, int h) override {
    auto active = Active();
    if (active) {
      const auto size = active->PrepareEncodeResolution(w, h);
      if (size.first || !using_capture_adapter_) return size;
      if (using_amf_ && ActivateCaptureAdapter(observed_device_.Get(), w, h, false)) {
        const auto fallback_size = Active()->PrepareEncodeResolution(w, h);
        if (fallback_size.first) return fallback_size;
      }
      if (feedback_) feedback_->RequestCpuFrames();
    } else if (deferred_amd_init_.load(std::memory_order_acquire)) {
      return FitVideoResolution(w, h, 0, 0, GetEncoderResolutionLimits(),
                                8192 * 8192);
    }
    if (RestoreDefault(w, h)) return Active()->PrepareEncodeResolution(w, h);
    return {};
  }

  int Encode(const RawFrame& raw,
             std::function<int(const EncodedFrame&)> callback) override {
    SelectSource(raw, raw.Width(), raw.Height());
    auto active = Active();
    if (!active) {
      if (!RestoreDefault(raw.Width(), raw.Height())) return -1;
      active = Active();
    }
    if (using_capture_adapter_) {
      if (EncodeWith(*active, raw, callback) == 0) return 0;
      if (using_amf_) LOG_WARN("AMD AMF encode failed; trying capture-adapter WMF");
      if (using_amf_ && ActivateCaptureAdapter(observed_device_.Get(), raw.Width(), raw.Height(), false)) {
        active = Active();
        if (active->PrepareEncodeResolution(raw.Width(), raw.Height()) ==
                std::make_pair(int(raw.Width()), int(raw.Height())) &&
            EncodeWith(*active, raw, callback) == 0) return 0;
      }
      if (feedback_) feedback_->RequestCpuFrames();
      if (!RestoreDefault(raw.Width(), raw.Height())) return -1;
      active = Active();
      // Preserve the negotiated codec. If the fallback requires scaling,
      // let the transport scale its next frame with the new limits.
      if (active->PrepareEncodeResolution(raw.Width(), raw.Height()) !=
          std::make_pair(int(raw.Width()), int(raw.Height()))) return -1;
    }
    return EncodeWith(*active, raw, callback);
  }

  int ForceIdr() override {
    auto active = Active();
    if (active) return active->ForceIdr();
    return deferred_amd_init_.load(std::memory_order_acquire) ? 0 : -1;
  }
  int SetTargetBitrate(int bitrate) override {
    auto active = Active();
    if (bitrate > 0)
      config_.average_bitrate = config_.init_bitrate = ClampEncoderTargetBitrate(bitrate, config_.max_bitrate);
    if (active) return active->SetTargetBitrate(bitrate);
    return (deferred_amd_init_.load(std::memory_order_acquire) && bitrate > 0) ? 0 : -1;
  }
  int SetTargetFrameRate(int fps) override {
    if (fps > 0 && fps <= 240) {
      config_.max_frame_rate = fps;
      input_fps_ = fps;
    }
    auto active = Active();
    if (active) return active->SetTargetFrameRate(fps);
    return (deferred_amd_init_.load(std::memory_order_acquire) && fps > 0 && fps <= 240) ? 0 : -1;
  }
  std::function<void()> PrepareFrameRateLimitUpdate(int fps) override {
    if (!using_capture_adapter_ || using_amf_ || fps <= 0 || fps > 240 ||
        config_.video_content_type != MiniRtcVideoContentTypeScreenContent ||
        (codec_ != VideoCodecType::H264 && codec_ != VideoCodecType::H265 &&
         codec_ != VideoCodecType::AV1) ||
        D3D11AdapterVendorId(observed_device_.Get()) != kIntelAdapterVendorId)
      return {};
    auto intel = std::static_pointer_cast<WmfVideoEncoder>(Active());
    return [this, intel, fps] {
      config_.max_frame_rate = fps;
      input_fps_ = std::min(input_fps_, fps);
      intel->UpdateCaptureFrameRateLimit(fps);
    };
  }
  int SetInputFrameRate(int fps) override {
    if (fps > 0 && fps <= 240) input_fps_ = fps;
    auto active = Active();
    if (active) return active->SetInputFrameRate(fps);
    return (deferred_amd_init_.load(std::memory_order_acquire) && fps > 0 && fps <= 240) ? 0 : -1;
  }
  bool SupportsInputFrameRateUpdates() const override {
    auto active = Active();
    return active ? active->SupportsInputFrameRateUpdates()
                  : deferred_amd_init_.load(std::memory_order_acquire);
  }
  bool PrefersAdmissionFrameRate() const override {
    auto active = Active();
    return active ? active->PrefersAdmissionFrameRate()
                  : deferred_amd_init_.load(std::memory_order_acquire);
  }
  int DesktopDeltaFrameRate(int media_bps) const override {
    auto active = Active();
    return active ? active->DesktopDeltaFrameRate(media_bps) : 0;
  }
  bool SupportsNativeFrameInput(MiniRtcNativeVideoFrameType type) const override {
    auto active = Active();
    return active && active->SupportsNativeFrameInput(type);
  }
  VideoResolutionLimits GetEncoderResolutionLimits() const override {
    auto active = Active();
    if (active) return active->GetEncoderResolutionLimits();
    if (deferred_amd_init_.load(std::memory_order_acquire)) {
      return VideoResolutionLimits{8192, 8192};
    }
    return VideoResolutionLimits{};
  }
  int GetResolution(int* w, int* h) const override {
    if (!w || !h) return -1;
    auto active = Active();
    if (active) return active->GetResolution(w, h);
    if (deferred_amd_init_.load(std::memory_order_acquire) &&
        config_.init_width > 0 && config_.init_height > 0) {
      *w = config_.init_width;
      *h = config_.init_height;
      return 0;
    }
    return -1;
  }
  std::string GetEncoderName() const override {
    auto active = Active();
    if (active) return active->GetEncoderName();
    if (deferred_amd_init_.load(std::memory_order_acquire)) {
      const bool hdr10 = deferred_amd_hdr_10bit_.load(std::memory_order_acquire);
      if (codec_ == VideoCodecType::H265)
        return hdr10 ? "AMD AMF (H.265 10-bit)" : "AMD AMF (H.265)";
      if (codec_ == VideoCodecType::AV1)
        return hdr10 ? "AMD AMF (AV1 10-bit)" : "AMD AMF (AV1)";
      return "AMD AMF (H.264)";
    }
    return "Windows hardware encoder";
  }
  bool IsVideoChroma444Active() const override {
    auto active = Active();
    return active && active->IsVideoChroma444Active();
  }
  bool IsVideoHdr10Active() const override {
    auto active = Active();
    if (active) return active->IsVideoHdr10Active();
    return deferred_amd_init_.load(std::memory_order_acquire) &&
           deferred_amd_hdr_10bit_.load(std::memory_order_acquire);
  }
  bool HasPersistentHevcTimeout() const override {
    auto active = Active();
    return active && active->HasPersistentHevcTimeout();
  }
  bool GetLastEncodeStageTimingUs(int64_t* upload, int64_t* submit) const override {
    auto active = Active();
    return active && active->GetLastEncodeStageTimingUs(upload, submit);
  }

 private:
  std::shared_ptr<MediaCodec> Active() const { return std::atomic_load(&active_); }

  void ReleaseFeedback() {
    if (feedback_) feedback_->EncoderStopped();
    feedback_.Reset();
  }

  static int EncodeWith(MediaCodec& encoder, const RawFrame& raw,
                        const std::function<int(const EncodedFrame&)>& callback) {
    const auto* native = raw.NativeFrame();
    if (native && !encoder.SupportsNativeFrameInput(native->type)) {
      RawFrame cpu(raw);
      if (!cpu.MaterializeNativeFrame()) return -1;
      return encoder.Encode(cpu, callback);
    }
    return encoder.Encode(raw, callback);
  }

  void SelectSource(const RawFrame& raw, int w, int h) {
    auto current_active = Active();
    if (current_active && current_active->IsVideoChroma444Active()) {
      // Keep the active HEVC 4:4:4 encoder (NVENC D3D11 AYUV) intact.
      // Transient in-flight D3D11 NV12 frames during a live 4:2:0 -> 4:4:4
      // switch must not trigger RequestCpuFrames() or hijack to a 4:2:0
      // capture-adapter MFT.
      return;
    }
    const auto* frame = raw.NativeFrame();
    if (w < 2 || h < 2) return;
    const bool is_d3d11_nv12 =
        frame && frame->type == MiniRtcNativeVideoFrameD3D11Nv12;
    const bool is_d3d11_p010 =
        frame && frame->type == MiniRtcNativeVideoFrameD3D11P010;
    if (!is_d3d11_nv12 && !is_d3d11_p010) {
      if (!current_active &&
          deferred_amd_init_.load(std::memory_order_acquire)) {
        RestoreDefault(w, h);
        return;
      }
      // Keep the hardware encoder for short cursor-composition gaps. A sustained switch to
      // WGC/GDI or a CPU-only output should return to normal backend selection.
      if (using_capture_adapter_ &&
          Clock::now() - last_texture_ >= std::chrono::seconds(1)) {
        LOG_INFO("No D3D11 capture texture for one second; restoring the default {} encoder",
                 VideoCodecMime(codec_));
        observed_device_.Reset();
        RestoreDefault(w, h);
      }
      return;
    }
    const MiniRtcNativeVideoFrameType expected_native_type =
        is_d3d11_p010 ? MiniRtcNativeVideoFrameD3D11P010
                      : MiniRtcNativeVideoFrameD3D11Nv12;
    auto* texture = static_cast<ID3D11Texture2D*>(
        is_d3d11_p010 ? frame->payload.d3d11_p010.texture
                      : frame->payload.d3d11_nv12.texture);
    if (!texture) return;
    last_texture_ = Clock::now();
    ComPtr<ID3D11Device> device;
    texture->GetDevice(&device);
    if (device.Get() == observed_device_.Get()) {
      // Keep software fallback encoders (e.g., SVT-AV1 on GPUs without HW AV1
      // encode) on the CPU capture path instead of bouncing back to D3D11
      // textures and stalling the encode thread on synchronous readback.
      if (!using_capture_adapter_) {
        auto active = Active();
        if (!active || !active->SupportsNativeFrameInput(expected_native_type)) {
          if (auto feedback = D3D11CaptureFeedback::Find(device.Get()))
            feedback->RequestCpuFrames();
        }
      }
      return;
    }
    observed_device_ = device;  // Retry a failed probe only on a new capture device.
    if (UsesCaptureAdapterMft(D3D11AdapterVendorId(device.Get()))) {
      if (ActivateCaptureAdapter(device.Get(), w, h, true)) return;
      auto feedback = D3D11CaptureFeedback::Find(device.Get());
      if (feedback) feedback->RequestCpuFrames();
      LOG_WARN("Capture-adapter MFT unavailable; using the default Windows encoder");
    }
    if (using_capture_adapter_ || !Active()) RestoreDefault(w, h);
    auto active = Active();
    if (!using_capture_adapter_ &&
        (!active || !active->SupportsNativeFrameInput(expected_native_type))) {
      if (auto feedback = D3D11CaptureFeedback::Find(device.Get()))
        feedback->RequestCpuFrames();
    }
  }

  bool ActivateCaptureAdapter(ID3D11Device* device, int w, int h, bool try_amf) {
    auto config = config_;
    config.init_width = w;
    config.init_height = h;
    auto [candidate, is_amf] = VideoEncoderFactory::CreateWindowsCaptureAdapterEncoder(
        clock_, config, codec_, device, try_amf);
    if (!candidate) return false;
    candidate->SetInputFrameRate(input_fps_);
    ReleaseFeedback();
    feedback_ = D3D11CaptureFeedback::Find(device);
    if (feedback_) feedback_->EncoderStarted();
    LOG_INFO("Using capture-adapter encoder [{}]", candidate->GetEncoderName());
    std::atomic_store(&active_, std::move(candidate));
    deferred_amd_init_.store(false, std::memory_order_release);
    using_capture_adapter_ = true;
    using_amf_ = is_amf;
    return true;
  }

  std::unique_ptr<MediaCodec> CreateInitialEncoder(
      const MediaCodecConfig& config) const {
#if defined(MINIRTC_USE_AMF)
    if (HasAmdAdapterWithoutNvidia()) {
      if (auto amf = CreateAmfVideoEncoder(clock_, codec_, nullptr, config)) {
        LOG_INFO("Initialized native AMD AMF encoder directly [{}], "
                 "skipping Media Foundation cold-start",
                 amf->GetEncoderName());
        return amf;
      }
    }
#endif
    return VideoEncoderFactory::CreateWindowsDefaultEncoder(clock_, config, codec_);
  }

  bool RestoreDefault(int w, int h) {
    ReleaseFeedback();
    using_capture_adapter_ = false;
    using_amf_ = false;
    if (!Active() && Clock::now() < retry_default_after_) return false;
    auto config = config_;
    config.init_width = w;
    config.init_height = h;
    auto next = CreateInitialEncoder(config);
    if (next) {
      next->SetInputFrameRate(input_fps_);
      next->ForceIdr();
      LOG_INFO("Restoring Windows encoder [{}]", next->GetEncoderName());
    } else {
      retry_default_after_ = Clock::now() + std::chrono::seconds(1);
    }
    std::atomic_store(&active_, std::shared_ptr<MediaCodec>(std::move(next)));
    deferred_amd_init_.store(false, std::memory_order_release);
    return Active() != nullptr;
  }

  const std::shared_ptr<SystemClock> clock_;
  MediaCodecConfig config_;
  const VideoCodecType codec_;
  std::shared_ptr<MediaCodec> active_;
  ComPtr<ID3D11Device> observed_device_;
  ComPtr<D3D11CaptureFeedback> feedback_;
  int input_fps_ = 0;
  bool using_capture_adapter_ = false;
  bool using_amf_ = false;
  std::atomic<bool> deferred_amd_init_{false};
  std::atomic<bool> deferred_amd_hdr_10bit_{false};
  using Clock = std::chrono::steady_clock;
  Clock::time_point last_texture_{}, retry_default_after_{};
};
}  // namespace

std::unique_ptr<MediaCodec> VideoEncoderFactory::CreateWindowsCaptureEncoder(
    std::shared_ptr<SystemClock> clock, const MediaCodecConfig& config, VideoCodecType codec) {
  return TryInitEncoder(std::make_unique<WindowsCaptureEncoder>(std::move(clock), codec), config);
}
}  // namespace minirtc
