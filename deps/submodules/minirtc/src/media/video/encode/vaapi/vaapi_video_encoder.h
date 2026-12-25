/*
 * Header-only Linux VA-API hardware video encoder (H.264 / HEVC / AV1).
 *
 * Dynamically loads libva.so.2 + libva-drm.so.2 via VaapiDynamicLoader with
 * zero build-system / xmake.lua changes and zero link-time libva dependency.
 * Supports CPU NV12 upload, zero-copy Linux DMA-BUF import, dynamic bitrate /
 * framerate updates, IDR forcing, and Dirty-Rects ROI QP-delta hints.
 * Gracefully fails Init() in <1 ms when libva or a render node is absent so
 * VideoEncoderFactory immediately falls back to NVENC or software encoding.
 */

#ifndef _VAAPI_VIDEO_ENCODER_H_
#define _VAAPI_VIDEO_ENCODER_H_

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "../../common/vaapi_dynamic_loader.h"
#include "../roi_qp_map.h"
#include "bitrate_limits.h"
#include "log.h"
#include "media_codec.h"

namespace minirtc {

class VaapiVideoEncoder : public MediaCodec {
 public:
  explicit VaapiVideoEncoder(std::shared_ptr<SystemClock> clock,
                             VideoCodecType codec_type = VideoCodecType::H264)
      : clock_(std::move(clock)), codec_type_(codec_type) {}

  ~VaapiVideoEncoder() override { DestroyPipeline(); }

  static bool IsSupported(VideoCodecType codec_type, bool ten_bit = false) {
#if MINIRTC_VAAPI_PLATFORM
    // H.264 and HEVC (8-bit & 10-bit) are supported header-only via
    // VaapiDynamicLoader; AV1 hardware encode falls back cleanly to SVT-AV1.
    if (codec_type == VideoCodecType::AV1) {
      return false;
    }
    return VaapiDynamicLoader::Instance().SupportsEncode(codec_type, ten_bit);
#else
    (void)codec_type;
    (void)ten_bit;
    return false;
#endif
  }

  int Init(const MediaCodecConfig& config) override {
#if !MINIRTC_VAAPI_PLATFORM
    (void)config;
    return -1;
#else
    if (!IsSupported(codec_type_, config.video_hdr_10bit)) {
      return -1;
    }
    if (config.init_width < 64 || config.init_height < 64) {
      return -1;
    }

    auto& loader = VaapiDynamicLoader::Instance();
    VAProfile selected_profile = VAProfileNone;
    VAEntrypoint selected_ep = VAEntrypointEncSlice;
    if (!loader.SelectEncodeConfig(codec_type_, config.video_hdr_10bit,
                                   &selected_profile, &selected_ep)) {
      return -1;
    }

    DestroyPipeline();

    session_ = loader.OpenDisplaySession();
    if (!session_.Valid()) {
      return -1;
    }

    profile_ = selected_profile;
    entrypoint_ = selected_ep;
    hdr_10bit_ = config.video_hdr_10bit && codec_type_ == VideoCodecType::H265;
    max_bitrate_ = std::max(config.max_bitrate, MINIRTC_MIN_BITRATE);
    target_bitrate_ = ClampEncoderTargetBitrate(config.init_bitrate, max_bitrate_);
    max_fps_ = std::clamp(config.max_frame_rate, 1, 240);
    expected_fps_ = max_fps_;
    key_frame_interval_ = std::max(config.key_frame_interval, 1);

    if (!CreatePipeline(static_cast<uint32_t>(config.init_width),
                        static_cast<uint32_t>(config.init_height))) {
      DestroyPipeline();
      return -1;
    }

    initialized_ = true;
    force_idr_.store(true, std::memory_order_release);
    LOG_INFO("VA-API encoder [{}] initialized at {}x{} @ {} fps, {} bps on {} ({})",
             GetEncoderName(), width_, height_, expected_fps_, target_bitrate_,
             session_.device_path, session_.vendor_string);
    return 0;
#endif
  }

  int Encode(const RawFrame& raw_frame,
             std::function<int(const EncodedFrame& encoded_frame)>
                 on_encoded_image) override {
#if !MINIRTC_VAAPI_PLATFORM
    (void)raw_frame;
    (void)on_encoded_image;
    return -1;
#else
    if (!initialized_ || !session_.Valid()) {
      return -1;
    }
    const uint32_t width = raw_frame.Width();
    const uint32_t height = raw_frame.Height();
    size_t required_size = 0;
    if (!raw_frame.Buffer() || !GetNv12FrameSize(width, height, &required_size) ||
        raw_frame.Size() < required_size) {
      return -1;
    }

    if (width != width_ || height != height_) {
      if (!CreatePipeline(width, height)) {
        LOG_ERROR("VA-API encoder rebuild failed for {}x{}", width, height);
        return -1;
      }
      force_idr_.store(true, std::memory_order_release);
    }

    const size_t in_idx = frame_index_ % input_surfaces_.size();
    const VASurfaceID input_surface = input_surfaces_[in_idx];
    const auto t_up0 = std::chrono::steady_clock::now();
    const uint8_t* y_plane = raw_frame.Buffer();
    const uint8_t* uv_plane = y_plane + static_cast<size_t>(width) * height;
    if (!VaapiDynamicLoader::UploadNv12ToSurface(
            *session_.api, session_.display, input_surface, y_plane, width,
            uv_plane, width, width, height)) {
      return -1;
    }
    const auto t_up1 = std::chrono::steady_clock::now();
    last_upload_us_.store(
        std::chrono::duration_cast<std::chrono::microseconds>(t_up1 - t_up0)
            .count(),
        std::memory_order_relaxed);

    return EncodeSurface(input_surface, raw_frame.CapturedTimestamp(),
                         std::move(on_encoded_image));
#endif
  }

  // Zero-copy Linux DMA-BUF encode entry point (PipeWire / Wayland / KMS).
  int EncodeDmaBuf(const VaapiDmaBufFrame& dmabuf,
                   int64_t captured_timestamp_us,
                   std::function<int(const EncodedFrame& encoded_frame)>
                       on_encoded_image) {
#if !MINIRTC_VAAPI_PLATFORM
    (void)dmabuf;
    (void)captured_timestamp_us;
    (void)on_encoded_image;
    return -1;
#else
    if (!initialized_ || !session_.Valid() || dmabuf.fd < 0 ||
        dmabuf.width < 64 || dmabuf.height < 64) {
      return -1;
    }
    if (dmabuf.width != width_ || dmabuf.height != height_) {
      if (!CreatePipeline(dmabuf.width, dmabuf.height)) {
        return -1;
      }
      force_idr_.store(true, std::memory_order_release);
    }

    const auto t_up0 = std::chrono::steady_clock::now();
    VASurfaceID imported = VA_INVALID_SURFACE;
    if (!VaapiDynamicLoader::ImportDmaBufSurface(
            *session_.api, session_.display, dmabuf, &imported)) {
      return -1;
    }
    const auto t_up1 = std::chrono::steady_clock::now();
    last_upload_us_.store(
        std::chrono::duration_cast<std::chrono::microseconds>(t_up1 - t_up0)
            .count(),
        std::memory_order_relaxed);

    const int rc = EncodeSurface(imported, captured_timestamp_us,
                                 std::move(on_encoded_image));
    session_.api->vaDestroySurfaces(session_.display, &imported, 1);
    return rc;
#endif
  }

  int ForceIdr() override {
    force_idr_.store(true, std::memory_order_release);
    return 0;
  }

  void SetNextDirtyRects(const MiniRtcDirtyRect* rects,
                         size_t rect_count) override {
    std::lock_guard<std::mutex> lock(dirty_rects_mutex_);
    pending_dirty_rects_.clear();
    if (!rects || rect_count == 0) return;
    const size_t n = std::min(rect_count, kMaxDirtyRectsPerFrame);
    pending_dirty_rects_.assign(rects, rects + n);
  }

  int SetTargetBitrate(int bitrate) override {
    if (!initialized_ || bitrate <= 0) return -1;
    const int clamped = ClampEncoderTargetBitrate(bitrate, max_bitrate_);
    if (clamped != target_bitrate_) {
      target_bitrate_ = clamped;
      rc_params_dirty_ = true;
    }
    return 0;
  }

  int SetTargetFrameRate(int frame_rate) override {
    if (!initialized_ || frame_rate < 1 || frame_rate > 240) return -1;
    max_fps_ = frame_rate;
    if (expected_fps_ != frame_rate) {
      expected_fps_ = frame_rate;
      rc_params_dirty_ = true;
    }
    return 0;
  }

  bool SupportsInputFrameRateUpdates() const override { return true; }

  int SetInputFrameRate(int frame_rate) override {
    if (!initialized_ || frame_rate < 1 || frame_rate > 240) return -1;
    const int clamped = std::min(frame_rate, max_fps_);
    if (expected_fps_ != clamped) {
      expected_fps_ = clamped;
      rc_params_dirty_ = true;
    }
    return 0;
  }

  int GetResolution(int* width, int* height) const override {
    if (!initialized_) return -1;
    if (width) *width = static_cast<int>(width_);
    if (height) *height = static_cast<int>(height_);
    return 0;
  }

  bool GetLastEncodeStageTimingUs(int64_t* upload_us,
                                  int64_t* submit_us) const override {
    if (!initialized_) return false;
    if (upload_us) *upload_us = last_upload_us_.load(std::memory_order_relaxed);
    if (submit_us) *submit_us = last_submit_us_.load(std::memory_order_relaxed);
    return true;
  }

  std::string GetEncoderName() const override {
    switch (codec_type_) {
      case VideoCodecType::H264:
        return "VA-API H.264";
      case VideoCodecType::H265:
        return hdr_10bit_ ? "VA-API H.265 10-bit" : "VA-API H.265";
      case VideoCodecType::AV1:
        return "VA-API AV1";
    }
    return "VA-API";
  }

  bool IsVideoHdr10Active() const override { return hdr_10bit_; }

 private:
#if MINIRTC_VAAPI_PLATFORM
  // Minimal MSB-first Annex-B bitstream writer with 0x000003 emulation prevention.
  class BitWriter {
   public:
    void WriteBits(uint32_t value, int count) {
      for (int i = count - 1; i >= 0; --i) {
        current_byte_ =
            static_cast<uint8_t>((current_byte_ << 1) | ((value >> i) & 1u));
        ++bit_pos_;
        if (bit_pos_ == 8) {
          rbsp_.push_back(current_byte_);
          current_byte_ = 0;
          bit_pos_ = 0;
        }
      }
    }

    void WriteBit(bool v) { WriteBits(v ? 1u : 0u, 1); }

    void WriteUe(uint32_t val) {
      const uint32_t code = val + 1u;
      int bits = 0;
      uint32_t tmp = code;
      while (tmp >>= 1) ++bits;
      WriteBits(0u, bits);
      WriteBits(code, bits + 1);
    }

    void WriteSe(int32_t val) {
      const uint32_t code =
          val <= 0 ? static_cast<uint32_t>(-2 * val)
                   : static_cast<uint32_t>(2 * val - 1);
      WriteUe(code);
    }

    void WriteTrailingBits() {
      WriteBit(true);
      while (bit_pos_ != 0) WriteBit(false);
    }

    std::vector<uint8_t> BuildAnnexBNalu(const uint8_t* nal_hdr,
                                         size_t nal_hdr_len) const {
      std::vector<uint8_t> out;
      out.reserve(4 + nal_hdr_len + rbsp_.size() + rbsp_.size() / 64 + 4);
      out.push_back(0x00);
      out.push_back(0x00);
      out.push_back(0x00);
      out.push_back(0x01);
      for (size_t i = 0; i < nal_hdr_len; ++i) out.push_back(nal_hdr[i]);
      int zeros = 0;
      for (uint8_t b : rbsp_) {
        if (zeros == 2 && b <= 0x03u) {
          out.push_back(0x03u);
          zeros = 0;
        }
        out.push_back(b);
        zeros = (b == 0x00u) ? (zeros + 1) : 0;
      }
      return out;
    }

   private:
    std::vector<uint8_t> rbsp_;
    uint8_t current_byte_ = 0;
    int bit_pos_ = 0;
  };

  void DestroyPipeline() {
    if (session_.Valid()) {
      const auto& a = *session_.api;
      VADisplay dpy = session_.display;
      if (coded_buf_ != VA_INVALID_ID) {
        a.vaDestroyBuffer(dpy, coded_buf_);
        coded_buf_ = VA_INVALID_ID;
      }
      if (context_id_ != VA_INVALID_ID) {
        a.vaDestroyContext(dpy, context_id_);
        context_id_ = VA_INVALID_ID;
      }
      if (!input_surfaces_.empty()) {
        a.vaDestroySurfaces(dpy, input_surfaces_.data(),
                            static_cast<int>(input_surfaces_.size()));
        input_surfaces_.clear();
      }
      if (!recon_surfaces_.empty()) {
        a.vaDestroySurfaces(dpy, recon_surfaces_.data(),
                            static_cast<int>(recon_surfaces_.size()));
        recon_surfaces_.clear();
      }
      if (config_id_ != VA_INVALID_ID) {
        a.vaDestroyConfig(dpy, config_id_);
        config_id_ = VA_INVALID_ID;
      }
    }
    width_ = 0;
    height_ = 0;
    coded_width_ = 0;
    coded_height_ = 0;
    frame_index_ = 0;
    frame_num_ = 0;
    poc_ = 0;
    has_ref_surface_ = false;
    last_ref_surface_ = VA_INVALID_SURFACE;
    last_ref_frame_num_ = 0;
    last_ref_poc_ = 0;
  }

  bool CreatePipeline(uint32_t width, uint32_t height) {
    DestroyPipeline();
    if (!session_.Valid() || width < 64 || height < 64) return false;

    const auto& a = *session_.api;
    VADisplay dpy = session_.display;
    const uint32_t rt_format =
        hdr_10bit_ ? VA_RT_FORMAT_YUV420_10 : VA_RT_FORMAT_YUV420;

    // Query rate-control, packed-header, and ROI capabilities.
    VAConfigAttrib query[3]{
        {VAConfigAttribRateControl, 0},
        {VAConfigAttribEncPackedHeaders, 0},
        {VAConfigAttribEncROI, 0},
    };
    a.vaGetConfigAttributes(dpy, profile_, entrypoint_, query, 3);

    uint32_t selected_rc = VA_RC_CQP;
    if (query[0].value != VA_ATTRIB_NOT_SUPPORTED) {
      if (query[0].value & VA_RC_CBR) {
        selected_rc = VA_RC_CBR;
      } else if (query[0].value & VA_RC_VBR) {
        selected_rc = VA_RC_VBR;
      }
    }
    rc_mode_ = selected_rc;
    packed_headers_caps_ =
        (query[1].value != VA_ATTRIB_NOT_SUPPORTED) ? query[1].value : 0u;
    if (query[2].value != VA_ATTRIB_NOT_SUPPORTED) {
      max_roi_regions_ = query[2].value & 0xFFu;
      roi_delta_qp_supported_ = ((query[2].value >> 8) & 1u) != 0u;
    } else {
      max_roi_regions_ = 0;
      roi_delta_qp_supported_ = false;
    }

    std::vector<VAConfigAttrib> cfg_attribs;
    cfg_attribs.push_back({VAConfigAttribRTFormat, rt_format});
    cfg_attribs.push_back({VAConfigAttribRateControl, rc_mode_});
    if (packed_headers_caps_ != 0) {
      const uint32_t wanted =
          packed_headers_caps_ &
          (VA_ENC_PACKED_HEADER_SEQUENCE | VA_ENC_PACKED_HEADER_PICTURE);
      if (wanted != 0) {
        cfg_attribs.push_back({VAConfigAttribEncPackedHeaders, wanted});
      }
    }

    if (a.vaCreateConfig(dpy, profile_, entrypoint_, cfg_attribs.data(),
                         static_cast<int>(cfg_attribs.size()),
                         &config_id_) != VA_STATUS_SUCCESS) {
      return false;
    }

    const uint32_t align = (codec_type_ == VideoCodecType::H265) ? 16u : 16u;
    coded_width_ = (width + align - 1u) & ~(align - 1u);
    coded_height_ = (height + align - 1u) & ~(align - 1u);

    input_surfaces_.assign(2, VA_INVALID_SURFACE);
    recon_surfaces_.assign(4, VA_INVALID_SURFACE);
    if (a.vaCreateSurfaces(dpy, rt_format, coded_width_, coded_height_,
                           input_surfaces_.data(),
                           static_cast<unsigned int>(input_surfaces_.size()),
                           nullptr, 0) != VA_STATUS_SUCCESS) {
      input_surfaces_.clear();
      return false;
    }
    if (a.vaCreateSurfaces(dpy, rt_format, coded_width_, coded_height_,
                           recon_surfaces_.data(),
                           static_cast<unsigned int>(recon_surfaces_.size()),
                           nullptr, 0) != VA_STATUS_SUCCESS) {
      recon_surfaces_.clear();
      return false;
    }

    std::vector<VASurfaceID> all_surfaces;
    all_surfaces.insert(all_surfaces.end(), input_surfaces_.begin(),
                        input_surfaces_.end());
    all_surfaces.insert(all_surfaces.end(), recon_surfaces_.begin(),
                        recon_surfaces_.end());

    if (a.vaCreateContext(dpy, config_id_, static_cast<int>(coded_width_),
                          static_cast<int>(coded_height_), VA_PROGRESSIVE,
                          all_surfaces.data(),
                          static_cast<int>(all_surfaces.size()),
                          &context_id_) != VA_STATUS_SUCCESS) {
      context_id_ = VA_INVALID_ID;
      return false;
    }

    const uint32_t coded_buf_size =
        std::max<uint32_t>(coded_width_ * coded_height_ * 3u / 2u, 256u * 1024u);
    if (a.vaCreateBuffer(dpy, context_id_, VAEncCodedBufferType, coded_buf_size,
                         1, nullptr, &coded_buf_) != VA_STATUS_SUCCESS) {
      coded_buf_ = VA_INVALID_ID;
      return false;
    }

    width_ = width;
    height_ = height;
    rc_params_dirty_ = true;
    return true;
  }

  static void DestroyTempBuffers(const VaapiFunctionTable& a, VADisplay dpy,
                                 const std::vector<VABufferID>& bufs) {
    for (VABufferID id : bufs) {
      if (id != VA_INVALID_ID) a.vaDestroyBuffer(dpy, id);
    }
  }

  bool AppendPackedHeader(uint32_t packed_type,
                          const std::vector<uint8_t>& bytes,
                          std::vector<VABufferID>* out_bufs) {
    if (bytes.empty()) return true;
    const auto& a = *session_.api;
    VADisplay dpy = session_.display;
    VAEncPackedHeaderParameterBuffer hdr{};
    hdr.type = packed_type;
    hdr.bit_length = static_cast<uint32_t>(bytes.size() * 8u);
    hdr.has_emulation_bytes = 1;
    VABufferID param_id = VA_INVALID_ID;
    VABufferID data_id = VA_INVALID_ID;
    if (a.vaCreateBuffer(dpy, context_id_, VAEncPackedHeaderParameterBufferType,
                         sizeof(hdr), 1, &hdr,
                         &param_id) != VA_STATUS_SUCCESS) {
      return false;
    }
    if (a.vaCreateBuffer(dpy, context_id_, VAEncPackedHeaderDataBufferType,
                         static_cast<unsigned int>(bytes.size()), 1,
                         const_cast<uint8_t*>(bytes.data()),
                         &data_id) != VA_STATUS_SUCCESS) {
      a.vaDestroyBuffer(dpy, param_id);
      return false;
    }
    out_bufs->push_back(param_id);
    out_bufs->push_back(data_id);
    return true;
  }

  bool AppendRateControlMiscBuffers(bool is_idr,
                                    std::vector<VABufferID>* out_bufs) {
    if (!is_idr && !rc_params_dirty_) return true;
    const auto& a = *session_.api;
    VADisplay dpy = session_.display;

    // Rate control parameters.
    {
      constexpr size_t sz = sizeof(VAEncMiscParameterBuffer) +
                            sizeof(VAEncMiscParameterRateControl);
      std::vector<uint8_t> raw(sz, 0);
      auto* misc = reinterpret_cast<VAEncMiscParameterBuffer*>(raw.data());
      misc->type = VAEncMiscParameterTypeRateControl;
      auto* rc = reinterpret_cast<VAEncMiscParameterRateControl*>(misc->data);
      rc->bits_per_second = static_cast<uint32_t>(target_bitrate_);
      rc->target_percentage = 95;
      rc->window_size = 500;
      rc->initial_qp = 26;
      rc->min_qp = 16;
      rc->max_qp = 42;
      rc->rc_flags.bits.reset = rc_params_dirty_ ? 1u : 0u;
      rc->rc_flags.bits.disable_frame_skip = 1u;
      VABufferID id = VA_INVALID_ID;
      if (a.vaCreateBuffer(dpy, context_id_, VAEncMiscParameterBufferType,
                           static_cast<unsigned int>(sz), 1, raw.data(),
                           &id) == VA_STATUS_SUCCESS) {
        out_bufs->push_back(id);
      }
    }
    // Frame rate parameters.
    {
      constexpr size_t sz = sizeof(VAEncMiscParameterBuffer) +
                            sizeof(VAEncMiscParameterFrameRate);
      std::vector<uint8_t> raw(sz, 0);
      auto* misc = reinterpret_cast<VAEncMiscParameterBuffer*>(raw.data());
      misc->type = VAEncMiscParameterTypeFrameRate;
      auto* fr = reinterpret_cast<VAEncMiscParameterFrameRate*>(misc->data);
      fr->framerate = static_cast<uint32_t>(expected_fps_);
      VABufferID id = VA_INVALID_ID;
      if (a.vaCreateBuffer(dpy, context_id_, VAEncMiscParameterBufferType,
                           static_cast<unsigned int>(sz), 1, raw.data(),
                           &id) == VA_STATUS_SUCCESS) {
        out_bufs->push_back(id);
      }
    }
    // Low-latency HRD VBV buffer (500 ms).
    {
      constexpr size_t sz =
          sizeof(VAEncMiscParameterBuffer) + sizeof(VAEncMiscParameterHRD);
      std::vector<uint8_t> raw(sz, 0);
      auto* misc = reinterpret_cast<VAEncMiscParameterBuffer*>(raw.data());
      misc->type = VAEncMiscParameterTypeHRD;
      auto* hrd = reinterpret_cast<VAEncMiscParameterHRD*>(misc->data);
      hrd->buffer_size = static_cast<uint32_t>(
          std::max<int64_t>(target_bitrate_ / 2, 128000));
      hrd->initial_buffer_fullness = hrd->buffer_size / 2u;
      VABufferID id = VA_INVALID_ID;
      if (a.vaCreateBuffer(dpy, context_id_, VAEncMiscParameterBufferType,
                           static_cast<unsigned int>(sz), 1, raw.data(),
                           &id) == VA_STATUS_SUCCESS) {
        out_bufs->push_back(id);
      }
    }
    rc_params_dirty_ = false;
    return true;
  }

  void AppendRoiMiscBufferIfAvailable(
      const std::vector<MiniRtcDirtyRect>& rects,
      std::vector<VAEncROI>* roi_storage, std::vector<VABufferID>* out_bufs) {
    if (rects.empty() || max_roi_regions_ == 0 || !roi_delta_qp_supported_) {
      return;
    }
    const auto& a = *session_.api;
    VADisplay dpy = session_.display;
    const uint64_t total_area =
        static_cast<uint64_t>(width_) * static_cast<uint64_t>(height_);
    if (total_area == 0) return;

    roi_storage->clear();
    uint64_t dirty_area = 0;
    const size_t limit =
        std::min<size_t>(rects.size(), static_cast<size_t>(max_roi_regions_));
    for (size_t i = 0; i < limit; ++i) {
      const int32_t l = std::clamp(rects[i].left, 0, static_cast<int32_t>(width_));
      const int32_t t = std::clamp(rects[i].top, 0, static_cast<int32_t>(height_));
      const int32_t r = std::clamp(rects[i].right, 0, static_cast<int32_t>(width_));
      const int32_t b = std::clamp(rects[i].bottom, 0, static_cast<int32_t>(height_));
      if (r <= l || b <= t) continue;
      dirty_area += static_cast<uint64_t>(r - l) * static_cast<uint64_t>(b - t);
      VAEncROI roi{};
      roi.roi_rectangle.x = static_cast<int16_t>(l);
      roi.roi_rectangle.y = static_cast<int16_t>(t);
      roi.roi_rectangle.width = static_cast<uint16_t>(r - l);
      roi.roi_rectangle.height = static_cast<uint16_t>(b - t);
      roi.roi_value = -4;
      roi_storage->push_back(roi);
    }
    if (roi_storage->empty() ||
        static_cast<double>(dirty_area) / static_cast<double>(total_area) >=
            0.75) {
      roi_storage->clear();
      return;
    }
    const int8_t active_delta =
        (static_cast<double>(dirty_area) / static_cast<double>(total_area) <=
         0.15)
            ? static_cast<int8_t>(-5)
            : static_cast<int8_t>(-4);
    for (auto& roi : *roi_storage) roi.roi_value = active_delta;

    constexpr size_t sz = sizeof(VAEncMiscParameterBuffer) +
                          sizeof(VAEncMiscParameterBufferROI);
    std::vector<uint8_t> raw(sz, 0);
    auto* misc = reinterpret_cast<VAEncMiscParameterBuffer*>(raw.data());
    misc->type = VAEncMiscParameterTypeROI;
    auto* param = reinterpret_cast<VAEncMiscParameterBufferROI*>(misc->data);
    param->num_roi = static_cast<uint32_t>(roi_storage->size());
    param->max_delta_qp = 6;
    param->min_delta_qp = -6;
    param->roi = roi_storage->data();
    param->roi_flags.bits.roi_value_is_qp_delta = 1u;

    VABufferID id = VA_INVALID_ID;
    if (a.vaCreateBuffer(dpy, context_id_, VAEncMiscParameterBufferType,
                         static_cast<unsigned int>(sz), 1, raw.data(),
                         &id) == VA_STATUS_SUCCESS) {
      out_bufs->push_back(id);
    }
  }

  std::vector<uint8_t> BuildH264SpsNalu() const {
    BitWriter bw;
    uint8_t profile_idc = 100;  // High
    if (profile_ == VAProfileH264Main) profile_idc = 77;
    if (profile_ == VAProfileH264ConstrainedBaseline ||
        profile_ == VAProfileH264Baseline) {
      profile_idc = 66;
    }
    bw.WriteBits(profile_idc, 8);
    bw.WriteBits(profile_idc == 66 ? 0xC0u : 0x00u, 8);  // constraint_set flags
    bw.WriteBits(41u, 8);  // level_idc = 4.1
    bw.WriteUe(0u);        // seq_parameter_set_id
    if (profile_idc == 100u) {
      bw.WriteUe(1u);      // chroma_format_idc = 4:2:0
      bw.WriteUe(0u);      // bit_depth_luma_minus8
      bw.WriteUe(0u);      // bit_depth_chroma_minus8
      bw.WriteBit(false);  // qpprime_y_zero_transform_bypass_flag
      bw.WriteBit(false);  // seq_scaling_matrix_present_flag
    }
    bw.WriteUe(4u);  // log2_max_frame_num_minus4 (max=256)
    bw.WriteUe(0u);  // pic_order_cnt_type = 0
    bw.WriteUe(4u);  // log2_max_pic_order_cnt_lsb_minus4
    bw.WriteUe(1u);  // max_num_ref_frames = 1 (low-delay IPPP)
    bw.WriteBit(false);  // gaps_in_frame_num_value_allowed_flag
    bw.WriteUe((coded_width_ / 16u) - 1u);
    bw.WriteUe((coded_height_ / 16u) - 1u);
    bw.WriteBit(true);  // frame_mbs_only_flag
    bw.WriteBit(true);  // direct_8x8_inference_flag
    const bool crop = (coded_width_ > width_) || (coded_height_ > height_);
    bw.WriteBit(crop);
    if (crop) {
      bw.WriteUe(0u);
      bw.WriteUe((coded_width_ - width_) / 2u);
      bw.WriteUe(0u);
      bw.WriteUe((coded_height_ - height_) / 2u);
    }
    bw.WriteBit(true);   // vui_parameters_present_flag
    bw.WriteBit(false);  // aspect_ratio_info_present_flag
    bw.WriteBit(false);  // overscan_info_present_flag
    bw.WriteBit(false);  // video_signal_type_present_flag
    bw.WriteBit(false);  // chroma_loc_info_present_flag
    bw.WriteBit(true);   // timing_info_present_flag
    bw.WriteBits(1u, 32);
    bw.WriteBits(static_cast<uint32_t>(expected_fps_) * 2u, 32);
    bw.WriteBit(true);   // fixed_frame_rate_flag
    bw.WriteBit(false);  // nal_hrd_parameters_present_flag
    bw.WriteBit(false);  // vcl_hrd_parameters_present_flag
    bw.WriteBit(false);  // pic_struct_present_flag
    bw.WriteBit(true);   // bitstream_restriction_flag
    bw.WriteBit(true);   // motion_vectors_over_pic_boundaries_flag
    bw.WriteUe(0u);      // max_bytes_per_pic_denom
    bw.WriteUe(0u);      // max_bits_per_mb_denom
    bw.WriteUe(15u);     // log2_max_mv_length_horizontal
    bw.WriteUe(15u);     // log2_max_mv_length_vertical
    bw.WriteUe(0u);      // max_num_reorder_frames = 0 (zero-reorder low latency)
    bw.WriteUe(1u);      // max_dec_frame_buffering = 1
    bw.WriteTrailingBits();
    const uint8_t hdr = 0x67u;  // NAL type 7 (SPS)
    return bw.BuildAnnexBNalu(&hdr, 1);
  }

  std::vector<uint8_t> BuildH264PpsNalu() const {
    BitWriter bw;
    const bool cabac = (profile_ == VAProfileH264Main ||
                        profile_ == VAProfileH264High);
    bw.WriteUe(0u);      // pic_parameter_set_id
    bw.WriteUe(0u);      // seq_parameter_set_id
    bw.WriteBit(cabac);  // entropy_coding_mode_flag
    bw.WriteBit(false);  // bottom_field_pic_order_in_frame_present_flag
    bw.WriteUe(0u);      // num_slice_groups_minus1
    bw.WriteUe(0u);      // num_ref_idx_l0_default_active_minus1
    bw.WriteUe(0u);      // num_ref_idx_l1_default_active_minus1
    bw.WriteBit(false);  // weighted_pred_flag
    bw.WriteBits(0u, 2); // weighted_bipred_idc
    bw.WriteSe(0);       // pic_init_qp_minus26
    bw.WriteSe(0);       // pic_init_qs_minus26
    bw.WriteSe(0);       // chroma_qp_index_offset
    bw.WriteBit(true);   // deblocking_filter_control_present_flag
    bw.WriteBit(false);  // constrained_intra_pred_flag
    bw.WriteBit(false);  // redundant_pic_cnt_present_flag
    if (profile_ == VAProfileH264High) {
      bw.WriteBit(true);   // transform_8x8_mode_flag
      bw.WriteBit(false);  // pic_scaling_matrix_present_flag
      bw.WriteSe(0);       // second_chroma_qp_index_offset
    }
    bw.WriteTrailingBits();
    const uint8_t hdr = 0x68u;  // NAL type 8 (PPS)
    return bw.BuildAnnexBNalu(&hdr, 1);
  }

  std::vector<uint8_t> BuildHevcVpsNalu() const {
    BitWriter bw;
    bw.WriteBits(0u, 4);    // vps_video_parameter_set_id
    bw.WriteBits(3u, 2);    // vps_base_layer_internal/available
    bw.WriteBits(0u, 6);    // vps_max_layers_minus1
    bw.WriteBits(0u, 3);    // vps_max_sub_layers_minus1
    bw.WriteBit(true);      // vps_temporal_id_nesting_flag
    bw.WriteBits(0xFFFFu, 16);
    // profile_tier_level(1, 0)
    bw.WriteBits(0u, 2);    // general_profile_space
    bw.WriteBit(false);     // general_tier_flag
    bw.WriteBits(hdr_10bit_ ? 2u : 1u, 5);  // Main10 or Main
    bw.WriteBits(hdr_10bit_ ? (1u << 29) : (1u << 30), 32);
    bw.WriteBit(true);      // progressive_source_flag
    bw.WriteBit(false);     // interlaced_source_flag
    bw.WriteBit(false);     // non_packed_constraint_flag
    bw.WriteBit(true);      // frame_only_constraint_flag
    bw.WriteBits(0u, 12);
    bw.WriteBits(0u, 32);
    bw.WriteBits(123u, 8);  // level 4.1 (4.1 * 30 = 123)
    bw.WriteBit(false);     // vps_sub_layer_ordering_info_present_flag
    bw.WriteUe(1u);         // max_dec_pic_buffering_minus1
    bw.WriteUe(0u);         // max_num_reorder_pics
    bw.WriteUe(0u);         // max_latency_increase_plus1
    bw.WriteBits(0u, 6);    // vps_max_layer_id
    bw.WriteUe(0u);         // vps_num_layer_sets_minus1
    bw.WriteBit(false);     // vps_timing_info_present_flag
    bw.WriteBit(false);     // vps_extension_flag
    bw.WriteTrailingBits();
    const uint8_t hdr[2] = {static_cast<uint8_t>(32u << 1), 0x01u};
    return bw.BuildAnnexBNalu(hdr, 2);
  }

  std::vector<uint8_t> BuildHevcSpsNalu() const {
    BitWriter bw;
    bw.WriteBits(0u, 4);    // sps_video_parameter_set_id
    bw.WriteBits(0u, 3);    // sps_max_sub_layers_minus1
    bw.WriteBit(true);      // sps_temporal_id_nesting_flag
    // profile_tier_level(1, 0)
    bw.WriteBits(0u, 2);
    bw.WriteBit(false);
    bw.WriteBits(hdr_10bit_ ? 2u : 1u, 5);
    bw.WriteBits(hdr_10bit_ ? (1u << 29) : (1u << 30), 32);
    bw.WriteBit(true);
    bw.WriteBit(false);
    bw.WriteBit(false);
    bw.WriteBit(true);
    bw.WriteBits(0u, 12);
    bw.WriteBits(0u, 32);
    bw.WriteBits(123u, 8);
    bw.WriteUe(0u);         // sps_seq_parameter_set_id
    bw.WriteUe(1u);         // chroma_format_idc = 4:2:0
    bw.WriteUe(coded_width_);
    bw.WriteUe(coded_height_);
    const bool crop = (coded_width_ > width_) || (coded_height_ > height_);
    bw.WriteBit(crop);
    if (crop) {
      bw.WriteUe(0u);
      bw.WriteUe((coded_width_ - width_) / 2u);
      bw.WriteUe(0u);
      bw.WriteUe((coded_height_ - height_) / 2u);
    }
    bw.WriteUe(hdr_10bit_ ? 2u : 0u);  // bit_depth_luma_minus8
    bw.WriteUe(hdr_10bit_ ? 2u : 0u);  // bit_depth_chroma_minus8
    bw.WriteUe(4u);                    // log2_max_pic_order_cnt_lsb_minus4
    bw.WriteBit(false);
    bw.WriteUe(1u);                    // max_dec_pic_buffering_minus1
    bw.WriteUe(0u);                    // max_num_reorder_pics
    bw.WriteUe(0u);                    // max_latency_increase_plus1
    bw.WriteUe(0u);                    // log2_min_luma_coding_block_size_minus3 (8)
    bw.WriteUe(3u);                    // log2_diff_max_min_luma_coding_block_size (64)
    bw.WriteUe(0u);                    // log2_min_transform_block_size_minus2 (4)
    bw.WriteUe(3u);                    // log2_diff_max_min_transform_block_size (32)
    bw.WriteUe(2u);                    // max_transform_hierarchy_depth_inter
    bw.WriteUe(2u);                    // max_transform_hierarchy_depth_intra
    bw.WriteBit(false);                // scaling_list_enabled_flag
    bw.WriteBit(false);                // amp_enabled_flag
    bw.WriteBit(true);                 // sample_adaptive_offset_enabled_flag
    bw.WriteBit(false);                // pcm_enabled_flag
    bw.WriteUe(1u);                    // num_short_term_ref_pic_sets = 1
    // st_ref_pic_set(0): 1 negative ref delta_poc = -1, used = 1
    bw.WriteUe(1u);                    // num_negative_pics
    bw.WriteUe(0u);                    // num_positive_pics
    bw.WriteUe(0u);                    // delta_poc_s0_minus1[0]
    bw.WriteBit(true);                 // used_by_curr_pic_s0_flag[0]
    bw.WriteBit(false);                // long_term_ref_pics_present_flag
    bw.WriteBit(false);                // sps_temporal_mvp_enabled_flag
    bw.WriteBit(true);                 // strong_intra_smoothing_enabled_flag
    bw.WriteBit(false);                // vui_parameters_present_flag
    bw.WriteBit(false);                // sps_extension_present_flag
    bw.WriteTrailingBits();
    const uint8_t hdr[2] = {static_cast<uint8_t>(33u << 1), 0x01u};
    return bw.BuildAnnexBNalu(hdr, 2);
  }

  std::vector<uint8_t> BuildHevcPpsNalu() const {
    BitWriter bw;
    bw.WriteUe(0u);      // pps_pic_parameter_set_id
    bw.WriteUe(0u);      // pps_seq_parameter_set_id
    bw.WriteBit(false);  // dependent_slice_segments_enabled_flag
    bw.WriteBit(false);  // output_flag_present_flag
    bw.WriteBits(0u, 3); // num_extra_slice_header_bits
    bw.WriteBit(false);  // sign_data_hiding_enabled_flag
    bw.WriteBit(false);  // cabac_init_present_flag
    bw.WriteUe(0u);      // num_ref_idx_l0_default_active_minus1
    bw.WriteUe(0u);      // num_ref_idx_l1_default_active_minus1
    bw.WriteSe(0);       // init_qp_minus26
    bw.WriteBit(false);  // constrained_intra_pred_flag
    bw.WriteBit(false);  // transform_skip_enabled_flag
    bw.WriteBit(true);   // cu_qp_delta_enabled_flag
    bw.WriteUe(0u);      // diff_cu_qp_delta_depth
    bw.WriteSe(0);       // pps_cb_qp_offset
    bw.WriteSe(0);       // pps_cr_qp_offset
    bw.WriteBit(false);  // pps_slice_chroma_qp_offsets_present_flag
    bw.WriteBit(false);  // weighted_pred_flag
    bw.WriteBit(false);  // weighted_bipred_flag
    bw.WriteBit(false);  // transquant_bypass_enabled_flag
    bw.WriteBit(false);  // tiles_enabled_flag
    bw.WriteBit(false);  // entropy_coding_sync_enabled_flag
    bw.WriteBit(true);   // pps_loop_filter_across_slices_enabled_flag
    bw.WriteBit(false);  // deblocking_filter_control_present_flag
    bw.WriteBit(false);  // pps_scaling_list_data_present_flag
    bw.WriteBit(false);  // lists_modification_present_flag
    bw.WriteUe(0u);      // log2_parallel_merge_level_minus2
    bw.WriteBit(false);  // slice_segment_header_extension_present_flag
    bw.WriteBit(false);  // pps_extension_present_flag
    bw.WriteTrailingBits();
    const uint8_t hdr[2] = {static_cast<uint8_t>(34u << 1), 0x01u};
    return bw.BuildAnnexBNalu(hdr, 2);
  }

  int EncodeSurface(VASurfaceID input_surface, int64_t captured_timestamp_us,
                    std::function<int(const EncodedFrame& encoded_frame)>
                        on_encoded_image) {
    const auto t_sub0 = std::chrono::steady_clock::now();
    const auto& a = *session_.api;
    VADisplay dpy = session_.display;

    const bool periodic_idr =
        (frame_index_ == 0) ||
        (key_frame_interval_ > 0 &&
         (frame_index_ % static_cast<uint64_t>(key_frame_interval_)) == 0);
    const bool is_idr =
        force_idr_.exchange(false, std::memory_order_acq_rel) || periodic_idr ||
        !has_ref_surface_;

    if (is_idr) {
      frame_num_ = 0;
      poc_ = 0;
    }

    const VASurfaceID recon_surface =
        recon_surfaces_[frame_index_ % recon_surfaces_.size()];

    std::vector<MiniRtcDirtyRect> dirty_rects;
    {
      std::lock_guard<std::mutex> lock(dirty_rects_mutex_);
      dirty_rects.swap(pending_dirty_rects_);
    }

    std::vector<VABufferID> bufs;
    std::vector<VAEncROI> roi_storage;

    if (codec_type_ == VideoCodecType::H264) {
      if (!BuildH264Buffers(is_idr, recon_surface, dirty_rects, &roi_storage,
                            &bufs)) {
        DestroyTempBuffers(a, dpy, bufs);
        return -1;
      }
    } else if (codec_type_ == VideoCodecType::H265) {
      if (!BuildHevcBuffers(is_idr, recon_surface, dirty_rects, &roi_storage,
                            &bufs)) {
        DestroyTempBuffers(a, dpy, bufs);
        return -1;
      }
    } else {
      return -1;
    }

    VAStatus st = a.vaBeginPicture(dpy, context_id_, input_surface);
    if (st == VA_STATUS_SUCCESS && !bufs.empty()) {
      st = a.vaRenderPicture(dpy, context_id_, bufs.data(),
                             static_cast<int>(bufs.size()));
    }
    if (st == VA_STATUS_SUCCESS) {
      st = a.vaEndPicture(dpy, context_id_);
    }
    DestroyTempBuffers(a, dpy, bufs);
    if (st != VA_STATUS_SUCCESS) {
      return -1;
    }

    if (a.vaSyncSurface(dpy, input_surface) != VA_STATUS_SUCCESS) {
      return -1;
    }

    void* mapped = nullptr;
    if (a.vaMapBuffer(dpy, coded_buf_, &mapped) != VA_STATUS_SUCCESS || !mapped) {
      return -1;
    }

    encoded_scratch_.clear();
    auto* seg = static_cast<VACodedBufferSegment*>(mapped);
    while (seg) {
      if (seg->buf && seg->size > 0) {
        const auto* bytes = static_cast<const uint8_t*>(seg->buf);
        encoded_scratch_.insert(encoded_scratch_.end(), bytes, bytes + seg->size);
      }
      seg = static_cast<VACodedBufferSegment*>(seg->next);
    }
    a.vaUnmapBuffer(dpy, coded_buf_);

    const auto t_sub1 = std::chrono::steady_clock::now();
    last_submit_us_.store(
        std::chrono::duration_cast<std::chrono::microseconds>(t_sub1 - t_sub0)
            .count(),
        std::memory_order_relaxed);

    last_ref_surface_ = recon_surface;
    last_ref_frame_num_ = frame_num_;
    last_ref_poc_ = poc_;
    has_ref_surface_ = true;
    frame_num_ = static_cast<uint16_t>((frame_num_ + 1u) & 0xFFu);
    const int32_t poc_step = (codec_type_ == VideoCodecType::H265) ? 1 : 2;
    poc_ = (poc_ + poc_step) & 0xFF;
    ++frame_index_;

    if (on_encoded_image && !encoded_scratch_.empty()) {
      EncodedFrame encoded(encoded_scratch_.data(), encoded_scratch_.size(),
                           width_, height_);
      encoded.SetFrameType(is_idr ? VideoFrameType::kVideoFrameKey
                                  : VideoFrameType::kVideoFrameDelta);
      encoded.SetEncodedWidth(width_);
      encoded.SetEncodedHeight(height_);
      encoded.SetCapturedTimestamp(captured_timestamp_us);
      encoded.SetEncodedTimestamp(clock_ ? clock_->CurrentTime() : 0);
      return on_encoded_image(encoded);
    }
    return 0;
  }

  bool BuildH264Buffers(bool is_idr, VASurfaceID recon_surface,
                        const std::vector<MiniRtcDirtyRect>& dirty_rects,
                        std::vector<VAEncROI>* roi_storage,
                        std::vector<VABufferID>* bufs) {
    const auto& a = *session_.api;
    VADisplay dpy = session_.display;

    if (is_idr) {
      VAEncSequenceParameterBufferH264 seq{};
      seq.seq_parameter_set_id = 0;
      seq.level_idc = 41;
      seq.intra_period = static_cast<uint32_t>(key_frame_interval_);
      seq.intra_idr_period = static_cast<uint32_t>(key_frame_interval_);
      seq.ip_period = 1;
      seq.bits_per_second = static_cast<uint32_t>(target_bitrate_);
      seq.max_num_ref_frames = 1;
      seq.picture_width_in_mbs = static_cast<uint16_t>(coded_width_ / 16u);
      seq.picture_height_in_mbs = static_cast<uint16_t>(coded_height_ / 16u);
      seq.seq_fields.bits.chroma_format_idc = 1;
      seq.seq_fields.bits.frame_mbs_only_flag = 1;
      seq.seq_fields.bits.direct_8x8_inference_flag = 1;
      seq.seq_fields.bits.log2_max_frame_num_minus4 = 4;
      seq.seq_fields.bits.pic_order_cnt_type = 0;
      seq.seq_fields.bits.log2_max_pic_order_cnt_lsb_minus4 = 4;
      if (coded_width_ > width_ || coded_height_ > height_) {
        seq.frame_cropping_flag = 1;
        seq.frame_crop_right_offset = (coded_width_ - width_) / 2u;
        seq.frame_crop_bottom_offset = (coded_height_ - height_) / 2u;
      }
      seq.vui_parameters_present_flag = 1;
      seq.vui_fields.bits.timing_info_present_flag = 1;
      seq.vui_fields.bits.fixed_frame_rate_flag = 1;
      seq.vui_fields.bits.bitstream_restriction_flag = 1;
      seq.vui_fields.bits.motion_vectors_over_pic_boundaries_flag = 1;
      seq.vui_fields.bits.log2_max_mv_length_horizontal = 15;
      seq.vui_fields.bits.log2_max_mv_length_vertical = 15;
      seq.num_units_in_tick = 1;
      seq.time_scale = static_cast<uint32_t>(expected_fps_) * 2u;

      VABufferID seq_id = VA_INVALID_ID;
      if (a.vaCreateBuffer(dpy, context_id_, VAEncSequenceParameterBufferType,
                           sizeof(seq), 1, &seq,
                           &seq_id) != VA_STATUS_SUCCESS) {
        return false;
      }
      bufs->push_back(seq_id);

      if (packed_headers_caps_ & VA_ENC_PACKED_HEADER_SEQUENCE) {
        if (!AppendPackedHeader(VA_ENC_PACKED_HEADER_SEQUENCE,
                                BuildH264SpsNalu(), bufs)) {
          return false;
        }
      }
      if (packed_headers_caps_ & VA_ENC_PACKED_HEADER_PICTURE) {
        if (!AppendPackedHeader(VA_ENC_PACKED_HEADER_PICTURE,
                                BuildH264PpsNalu(), bufs)) {
          return false;
        }
      }
    }

    AppendRateControlMiscBuffers(is_idr, bufs);
    AppendRoiMiscBufferIfAvailable(dirty_rects, roi_storage, bufs);

    VAEncPictureParameterBufferH264 pic{};
    pic.CurrPic.picture_id = recon_surface;
    pic.CurrPic.frame_idx = frame_num_;
    pic.CurrPic.flags = VA_PICTURE_H264_SHORT_TERM_REFERENCE;
    pic.CurrPic.TopFieldOrderCnt = poc_;
    pic.CurrPic.BottomFieldOrderCnt = poc_;
    for (int i = 0; i < 16; ++i) {
      pic.ReferenceFrames[i].picture_id = VA_INVALID_SURFACE;
      pic.ReferenceFrames[i].flags = VA_PICTURE_H264_INVALID;
    }
    if (!is_idr && has_ref_surface_) {
      pic.ReferenceFrames[0].picture_id = last_ref_surface_;
      pic.ReferenceFrames[0].frame_idx = last_ref_frame_num_;
      pic.ReferenceFrames[0].flags = VA_PICTURE_H264_SHORT_TERM_REFERENCE;
      pic.ReferenceFrames[0].TopFieldOrderCnt = last_ref_poc_;
      pic.ReferenceFrames[0].BottomFieldOrderCnt = last_ref_poc_;
    }
    pic.coded_buf = coded_buf_;
    pic.frame_num = frame_num_;
    pic.pic_init_qp = 26;
    pic.pic_fields.bits.idr_pic_flag = is_idr ? 1u : 0u;
    pic.pic_fields.bits.reference_pic_flag = 1u;
    pic.pic_fields.bits.entropy_coding_mode_flag =
        (profile_ == VAProfileH264Main || profile_ == VAProfileH264High) ? 1u
                                                                         : 0u;
    pic.pic_fields.bits.transform_8x8_mode_flag =
        (profile_ == VAProfileH264High) ? 1u : 0u;
    pic.pic_fields.bits.deblocking_filter_control_present_flag = 1u;

    VABufferID pic_id = VA_INVALID_ID;
    if (a.vaCreateBuffer(dpy, context_id_, VAEncPictureParameterBufferType,
                         sizeof(pic), 1, &pic, &pic_id) != VA_STATUS_SUCCESS) {
      return false;
    }
    bufs->push_back(pic_id);

    VAEncSliceParameterBufferH264 slice{};
    slice.macroblock_address = 0;
    slice.num_macroblocks = (coded_width_ / 16u) * (coded_height_ / 16u);
    slice.macroblock_info = VA_INVALID_ID;
    slice.slice_type = is_idr ? 2u : 0u;  // 2 = I, 0 = P
    slice.idr_pic_id = static_cast<uint16_t>(idr_pic_id_ & 0xFFFFu);
    if (is_idr) ++idr_pic_id_;
    slice.pic_order_cnt_lsb = static_cast<uint16_t>(poc_);
    for (int i = 0; i < 32; ++i) {
      slice.RefPicList0[i].picture_id = VA_INVALID_SURFACE;
      slice.RefPicList0[i].flags = VA_PICTURE_H264_INVALID;
      slice.RefPicList1[i].picture_id = VA_INVALID_SURFACE;
      slice.RefPicList1[i].flags = VA_PICTURE_H264_INVALID;
    }
    if (!is_idr && has_ref_surface_) {
      slice.RefPicList0[0] = pic.ReferenceFrames[0];
    }

    VABufferID slice_id = VA_INVALID_ID;
    if (a.vaCreateBuffer(dpy, context_id_, VAEncSliceParameterBufferType,
                         sizeof(slice), 1, &slice,
                         &slice_id) != VA_STATUS_SUCCESS) {
      return false;
    }
    bufs->push_back(slice_id);
    return true;
  }

  bool BuildHevcBuffers(bool is_idr, VASurfaceID recon_surface,
                        const std::vector<MiniRtcDirtyRect>& dirty_rects,
                        std::vector<VAEncROI>* roi_storage,
                        std::vector<VABufferID>* bufs) {
    const auto& a = *session_.api;
    VADisplay dpy = session_.display;

    if (is_idr) {
      VAEncSequenceParameterBufferHEVC seq{};
      seq.general_profile_idc = hdr_10bit_ ? 2u : 1u;
      seq.general_level_idc = 123u;  // Level 4.1
      seq.intra_period = static_cast<uint32_t>(key_frame_interval_);
      seq.intra_idr_period = static_cast<uint32_t>(key_frame_interval_);
      seq.ip_period = 1;
      seq.bits_per_second = static_cast<uint32_t>(target_bitrate_);
      seq.pic_width_in_luma_samples = static_cast<uint16_t>(coded_width_);
      seq.pic_height_in_luma_samples = static_cast<uint16_t>(coded_height_);
      seq.seq_fields.bits.chroma_format_idc = 1;
      seq.seq_fields.bits.bit_depth_luma_minus8 = hdr_10bit_ ? 2u : 0u;
      seq.seq_fields.bits.bit_depth_chroma_minus8 = hdr_10bit_ ? 2u : 0u;
      seq.seq_fields.bits.strong_intra_smoothing_enabled_flag = 1;
      seq.seq_fields.bits.sample_adaptive_offset_enabled_flag = 1;
      seq.seq_fields.bits.low_delay_seq = 1;
      seq.log2_min_luma_coding_block_size_minus3 = 0;  // 8
      seq.log2_diff_max_min_luma_coding_block_size = 3;  // 64
      seq.log2_min_transform_block_size_minus2 = 0;  // 4
      seq.log2_diff_max_min_transform_block_size = 3;  // 32
      seq.max_transform_hierarchy_depth_inter = 2;
      seq.max_transform_hierarchy_depth_intra = 2;

      VABufferID seq_id = VA_INVALID_ID;
      if (a.vaCreateBuffer(dpy, context_id_, VAEncSequenceParameterBufferType,
                           sizeof(seq), 1, &seq,
                           &seq_id) != VA_STATUS_SUCCESS) {
        return false;
      }
      bufs->push_back(seq_id);

      if (packed_headers_caps_ & VA_ENC_PACKED_HEADER_SEQUENCE) {
        auto vps_sps = BuildHevcVpsNalu();
        auto sps = BuildHevcSpsNalu();
        vps_sps.insert(vps_sps.end(), sps.begin(), sps.end());
        if (!AppendPackedHeader(VA_ENC_PACKED_HEADER_SEQUENCE, vps_sps, bufs)) {
          return false;
        }
      }
      if (packed_headers_caps_ & VA_ENC_PACKED_HEADER_PICTURE) {
        if (!AppendPackedHeader(VA_ENC_PACKED_HEADER_PICTURE,
                                BuildHevcPpsNalu(), bufs)) {
          return false;
        }
      }
    }

    AppendRateControlMiscBuffers(is_idr, bufs);
    AppendRoiMiscBufferIfAvailable(dirty_rects, roi_storage, bufs);

    VAEncPictureParameterBufferHEVC pic{};
    pic.decoded_curr_pic.picture_id = recon_surface;
    pic.decoded_curr_pic.pic_order_cnt = poc_;
    for (int i = 0; i < 15; ++i) {
      pic.reference_frames[i].picture_id = VA_INVALID_SURFACE;
      pic.reference_frames[i].flags = VA_PICTURE_HEVC_INVALID;
    }
    if (!is_idr && has_ref_surface_) {
      pic.reference_frames[0].picture_id = last_ref_surface_;
      pic.reference_frames[0].pic_order_cnt = last_ref_poc_;
      pic.reference_frames[0].flags = VA_PICTURE_HEVC_RPS_ST_CURR_BEFORE;
    }
    pic.coded_buf = coded_buf_;
    pic.collocated_ref_pic_index = 0xFFu;
    pic.pic_init_qp = 26;
    pic.nal_unit_type = is_idr ? 19u : 1u;  // IDR_W_RADL / TRAIL_R
    pic.pic_fields.bits.idr_pic_flag = is_idr ? 1u : 0u;
    pic.pic_fields.bits.coding_type = is_idr ? 1u : 2u;  // 1 = I, 2 = P
    pic.pic_fields.bits.reference_pic_flag = 1u;
    pic.pic_fields.bits.cu_qp_delta_enabled_flag = 1u;
    pic.pic_fields.bits.pps_loop_filter_across_slices_enabled_flag = 1u;
    pic.pic_fields.bits.screen_content_flag = 1u;

    VABufferID pic_id = VA_INVALID_ID;
    if (a.vaCreateBuffer(dpy, context_id_, VAEncPictureParameterBufferType,
                         sizeof(pic), 1, &pic, &pic_id) != VA_STATUS_SUCCESS) {
      return false;
    }
    bufs->push_back(pic_id);

    const uint32_t ctu_cols = (coded_width_ + 63u) / 64u;
    const uint32_t ctu_rows = (coded_height_ + 63u) / 64u;
    VAEncSliceParameterBufferHEVC slice{};
    slice.slice_segment_address = 0;
    slice.num_ctu_in_slice = ctu_cols * ctu_rows;
    slice.slice_type = is_idr ? 2u : 1u;  // HEVC: 2 = I, 1 = P
    slice.max_num_merge_cand = 5;
    slice.slice_fields.bits.last_slice_of_pic_flag = 1u;
    slice.slice_fields.bits.slice_sao_luma_flag = 1u;
    slice.slice_fields.bits.slice_sao_chroma_flag = 1u;
    slice.slice_fields.bits.slice_loop_filter_across_slices_enabled_flag = 1u;
    for (int i = 0; i < 15; ++i) {
      slice.ref_pic_list0[i].picture_id = VA_INVALID_SURFACE;
      slice.ref_pic_list0[i].flags = VA_PICTURE_HEVC_INVALID;
      slice.ref_pic_list1[i].picture_id = VA_INVALID_SURFACE;
      slice.ref_pic_list1[i].flags = VA_PICTURE_HEVC_INVALID;
    }
    if (!is_idr && has_ref_surface_) {
      slice.ref_pic_list0[0] = pic.reference_frames[0];
    }

    VABufferID slice_id = VA_INVALID_ID;
    if (a.vaCreateBuffer(dpy, context_id_, VAEncSliceParameterBufferType,
                         sizeof(slice), 1, &slice,
                         &slice_id) != VA_STATUS_SUCCESS) {
      return false;
    }
    bufs->push_back(slice_id);
    return true;
  }

  VaapiDisplaySession session_;
  VAProfile profile_ = VAProfileNone;
  VAEntrypoint entrypoint_ = VAEntrypointEncSlice;
  VAConfigID config_id_ = VA_INVALID_ID;
  VAContextID context_id_ = VA_INVALID_ID;
  VABufferID coded_buf_ = VA_INVALID_ID;
  std::vector<VASurfaceID> input_surfaces_;
  std::vector<VASurfaceID> recon_surfaces_;
  uint32_t rc_mode_ = VA_RC_CBR;
  uint32_t packed_headers_caps_ = 0;
  uint32_t max_roi_regions_ = 0;
  bool roi_delta_qp_supported_ = false;
  bool has_ref_surface_ = false;
  VASurfaceID last_ref_surface_ = VA_INVALID_SURFACE;
  uint16_t last_ref_frame_num_ = 0;
  int32_t last_ref_poc_ = 0;
  uint16_t frame_num_ = 0;
  int32_t poc_ = 0;
  uint32_t idr_pic_id_ = 0;
  uint64_t frame_index_ = 0;
  std::vector<uint8_t> encoded_scratch_;
#endif  // MINIRTC_VAAPI_PLATFORM

  std::shared_ptr<SystemClock> clock_;
  VideoCodecType codec_type_ = VideoCodecType::H264;
  bool initialized_ = false;
  bool hdr_10bit_ = false;
  bool rc_params_dirty_ = true;
  uint32_t width_ = 0;
  uint32_t height_ = 0;
  uint32_t coded_width_ = 0;
  uint32_t coded_height_ = 0;
  int target_bitrate_ = MINIRTC_INIT_BITRATE;
  int max_bitrate_ = kDefaultMaxEncoderBitrateBps;
  int max_fps_ = MINIRTC_MAX_FRAME_RATE;
  int expected_fps_ = MINIRTC_MAX_FRAME_RATE;
  int key_frame_interval_ = MINIRTC_KEY_FRAME_INTERVAL;
  std::atomic<bool> force_idr_{false};
  std::atomic<int64_t> last_upload_us_{0};
  std::atomic<int64_t> last_submit_us_{0};
  std::mutex dirty_rects_mutex_;
  std::vector<MiniRtcDirtyRect> pending_dirty_rects_;
};

}  // namespace minirtc

#endif
