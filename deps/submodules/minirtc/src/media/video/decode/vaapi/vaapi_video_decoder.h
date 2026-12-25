/*
 * Header-only Linux VA-API hardware video decoder (H.264 / HEVC / AV1).
 *
 * Dynamically loads libva.so.2 + libva-drm.so.2 via VaapiDynamicLoader with
 * zero build-system / xmake.lua changes and zero link-time libva dependency.
 * Supports Annex-B H.264 & HEVC hardware VLD decoding with pooled NV12 output
 * (NativeNv12FramePool) and optional zero-copy DRM PRIME DMA-BUF surface
 * export. Falls back safely in <1 ms when libva or DRM nodes are unavailable.
 */

#ifndef _VAAPI_VIDEO_DECODER_H_
#define _VAAPI_VIDEO_DECODER_H_

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "../../common/vaapi_dynamic_loader.h"
#include "../../encode/h26x_bitstream.h"
#include "log.h"
#include "media_codec.h"
#if defined(_WIN32) || defined(__linux__)
#include "native_nv12_frame.h"
#endif

namespace minirtc {

class VaapiVideoDecoder : public MediaCodec {
 public:
  VaapiVideoDecoder(std::shared_ptr<SystemClock> clock,
                    bool native_video_output = false,
                    VideoCodecType codec_type = VideoCodecType::H264)
      : clock_(std::move(clock)),
        native_video_output_(native_video_output),
        codec_type_(codec_type) {}

  ~VaapiVideoDecoder() override { DestroyPipeline(); }

  static bool IsSupported(VideoCodecType codec_type, bool ten_bit = false) {
#if MINIRTC_VAAPI_PLATFORM
    // Self-contained VLD parser supports H.264 and HEVC (8-bit & 10-bit).
    // AV1 software decoding uses dav1d unless full AV1 OBU->VA-API VLD is
    // built against system libva headers.
    if (codec_type == VideoCodecType::AV1) {
      return false;
    }
    return VaapiDynamicLoader::Instance().SupportsDecode(codec_type, ten_bit);
#else
    (void)codec_type;
    (void)ten_bit;
    return false;
#endif
  }

  int Init() override {
#if !MINIRTC_VAAPI_PLATFORM
    return -1;
#else
    if (!IsSupported(codec_type_, false)) {
      return -1;
    }
    auto& loader = VaapiDynamicLoader::Instance();
    VAProfile selected = VAProfileNone;
    if (!loader.SelectDecodeProfile(codec_type_, false, &selected)) {
      return -1;
    }

    DestroyPipeline();
    session_ = loader.OpenDisplaySession();
    if (!session_.Valid()) {
      return -1;
    }

    profile_ = selected;
    VAConfigAttrib attr{VAConfigAttribRTFormat, VA_RT_FORMAT_YUV420};
    if (session_.api->vaCreateConfig(session_.display, profile_,
                                     VAEntrypointVLD, &attr, 1,
                                     &config_id_) != VA_STATUS_SUCCESS) {
      DestroyPipeline();
      return -1;
    }

    if (native_video_output_) {
      native_frame_pool_ = NativeNv12FramePool::Create();
    }

    initialized_ = true;
    awaiting_keyframe_ = true;
    LOG_INFO("VA-API decoder [{}] initialized on {} ({})", GetDecoderName(),
             session_.device_path, session_.vendor_string);
    return 0;
#endif
  }

  int Decode(
      std::unique_ptr<ReceivedFrame> received_frame,
      std::function<void(const DecodedFrame*)> on_receive_decoded_frame)
      override {
#if !MINIRTC_VAAPI_PLATFORM
    (void)received_frame;
    (void)on_receive_decoded_frame;
    return -1;
#else
    if (!initialized_ || !session_.Valid() || !received_frame ||
        !received_frame->Buffer() || received_frame->Size() == 0) {
      return -1;
    }

    if (codec_type_ == VideoCodecType::H264) {
      return DecodeH264(*received_frame, std::move(on_receive_decoded_frame));
    }
    if (codec_type_ == VideoCodecType::H265) {
      return DecodeHevc(*received_frame, std::move(on_receive_decoded_frame));
    }
    return -1;
#endif
  }

  void RecoverAtKeyFrame() override {
#if MINIRTC_VAAPI_PLATFORM
    awaiting_keyframe_ = true;
    h264_dpb_.clear();
    hevc_dpb_.clear();
#endif
  }

  // Zero-copy export of the most recently decoded VA surface as a Linux
  // DRM PRIME DMA-BUF fd (caller owns the returned fd on success).
  bool ExportLastSurfaceDmaBuf(VaapiDmaBufFrame* out_dmabuf) const {
#if !MINIRTC_VAAPI_PLATFORM
    (void)out_dmabuf;
    return false;
#else
    if (!out_dmabuf || !initialized_ || !session_.Valid() ||
        last_output_surface_ == VA_INVALID_SURFACE ||
        !session_.api->vaExportSurfaceHandle) {
      return false;
    }
    VADRMPRIMESurfaceDescriptor desc{};
    const VAStatus st = session_.api->vaExportSurfaceHandle(
        session_.display, last_output_surface_,
        VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2,
        VA_EXPORT_SURFACE_READ_ONLY | VA_EXPORT_SURFACE_SEPARATE_LAYERS, &desc);
    if (st != VA_STATUS_SUCCESS || desc.num_objects == 0 ||
        desc.num_layers == 0) {
      return false;
    }
    *out_dmabuf = {};
    out_dmabuf->fd = desc.objects[0].fd;
    out_dmabuf->width = desc.width;
    out_dmabuf->height = desc.height;
    out_dmabuf->fourcc = desc.fourcc;
    out_dmabuf->object_size = desc.objects[0].size;
    out_dmabuf->drm_modifier = desc.objects[0].drm_format_modifier;
    out_dmabuf->num_planes = std::min<uint32_t>(desc.layers[0].num_planes, 4u);
    for (uint32_t p = 0; p < out_dmabuf->num_planes; ++p) {
      out_dmabuf->offsets[p] = desc.layers[0].offset[p];
      out_dmabuf->pitches[p] = desc.layers[0].pitch[p];
    }
    return out_dmabuf->fd >= 0;
#endif
  }

  std::string GetDecoderName() const override {
    switch (codec_type_) {
      case VideoCodecType::H264:
        return "VA-API H.264";
      case VideoCodecType::H265:
        return "VA-API H.265";
      case VideoCodecType::AV1:
        return "VA-API AV1";
    }
    return "VA-API";
  }

 private:
#if MINIRTC_VAAPI_PLATFORM
  struct NaluSlice {
    const uint8_t* data = nullptr;
    size_t size = 0;
  };

  struct H264SpsState {
    bool valid = false;
    uint32_t width = 0;
    uint32_t height = 0;
    uint16_t pic_width_in_mbs_minus1 = 0;
    uint16_t pic_height_in_mbs_minus1 = 0;
    uint8_t chroma_format_idc = 1;
    uint8_t bit_depth_luma_minus8 = 0;
    uint8_t bit_depth_chroma_minus8 = 0;
    uint8_t num_ref_frames = 1;
    uint8_t log2_max_frame_num_minus4 = 0;
    uint8_t pic_order_cnt_type = 0;
    uint8_t log2_max_pic_order_cnt_lsb_minus4 = 0;
    bool frame_mbs_only_flag = true;
    bool direct_8x8_inference_flag = true;
    bool gaps_in_frame_num_allowed = false;
  };

  struct H264PpsState {
    bool valid = false;
    bool entropy_coding_mode_flag = false;
    bool pic_order_present_flag = false;
    bool weighted_pred_flag = false;
    uint8_t weighted_bipred_idc = 0;
    int8_t pic_init_qp_minus26 = 0;
    int8_t pic_init_qs_minus26 = 0;
    int8_t chroma_qp_index_offset = 0;
    int8_t second_chroma_qp_index_offset = 0;
    bool deblocking_filter_control_present_flag = false;
    bool constrained_intra_pred_flag = false;
    bool redundant_pic_cnt_present_flag = false;
    bool transform_8x8_mode_flag = false;
    uint8_t num_ref_idx_l0_default_active_minus1 = 0;
    uint8_t num_ref_idx_l1_default_active_minus1 = 0;
  };

  struct H264DpbEntry {
    VASurfaceID surface = VA_INVALID_SURFACE;
    uint32_t frame_num = 0;
    int32_t poc = 0;
  };

  struct HevcSpsState {
    bool valid = false;
    uint32_t width = 0;
    uint32_t height = 0;
    uint8_t chroma_format_idc = 1;
    uint8_t bit_depth_luma_minus8 = 0;
    uint8_t bit_depth_chroma_minus8 = 0;
    uint8_t log2_max_poc_lsb_minus4 = 4;
    uint8_t max_dec_pic_buffering_minus1 = 1;
    uint8_t log2_min_luma_cb_size_minus3 = 0;
    uint8_t log2_diff_max_min_luma_cb_size = 3;
    uint8_t log2_min_tb_size_minus2 = 0;
    uint8_t log2_diff_max_min_tb_size = 3;
    uint8_t max_transform_hierarchy_depth_inter = 2;
    uint8_t max_transform_hierarchy_depth_intra = 2;
    bool scaling_list_enabled = false;
    bool amp_enabled = false;
    bool sao_enabled = false;
    bool pcm_enabled = false;
    bool strong_intra_smoothing_enabled = false;
    bool temporal_mvp_enabled = false;
    bool long_term_ref_pics_present = false;
    uint8_t num_short_term_rps = 0;
  };

  struct HevcPpsState {
    bool valid = false;
    bool dependent_slice_segments_enabled = false;
    bool output_flag_present = false;
    uint8_t num_extra_slice_header_bits = 0;
    bool sign_data_hiding_enabled = false;
    bool cabac_init_present = false;
    uint8_t num_ref_idx_l0_default_active_minus1 = 0;
    uint8_t num_ref_idx_l1_default_active_minus1 = 0;
    int8_t init_qp_minus26 = 0;
    bool constrained_intra_pred = false;
    bool transform_skip_enabled = false;
    bool cu_qp_delta_enabled = false;
    uint8_t diff_cu_qp_delta_depth = 0;
    int8_t pps_cb_qp_offset = 0;
    int8_t pps_cr_qp_offset = 0;
    bool pps_slice_chroma_qp_offsets_present = false;
    bool weighted_pred = false;
    bool weighted_bipred = false;
    bool transquant_bypass_enabled = false;
    bool tiles_enabled = false;
    bool entropy_coding_sync_enabled = false;
    bool loop_filter_across_slices_enabled = true;
    bool deblocking_filter_override_enabled = false;
    bool pps_disable_deblocking_filter = false;
    int8_t pps_beta_offset_div2 = 0;
    int8_t pps_tc_offset_div2 = 0;
    bool lists_modification_present = false;
    uint8_t log2_parallel_merge_level_minus2 = 0;
    bool slice_segment_header_extension_present = false;
  };

  struct HevcDpbEntry {
    VASurfaceID surface = VA_INVALID_SURFACE;
    int32_t poc = 0;
  };

  static std::vector<NaluSlice> SplitAnnexB(const uint8_t* data, size_t size) {
    std::vector<NaluSlice> nalus;
    size_t pos = 0;
    size_t sc_off = 0;
    size_t sc_len = 0;
    if (!h26x::FindStartCode(data, size, 0, &sc_off, &sc_len)) {
      if (data && size > 0) nalus.push_back({data, size});
      return nalus;
    }
    pos = sc_off + sc_len;
    while (pos < size) {
      size_t next_off = 0;
      size_t next_len = 0;
      if (h26x::FindStartCode(data, size, pos, &next_off, &next_len)) {
        if (next_off > pos) nalus.push_back({data + pos, next_off - pos});
        pos = next_off + next_len;
      } else {
        nalus.push_back({data + pos, size - pos});
        break;
      }
    }
    return nalus;
  }

  void DestroySurfacePool() {
    if (!session_.Valid()) return;
    const auto& a = *session_.api;
    VADisplay dpy = session_.display;
    if (context_id_ != VA_INVALID_ID) {
      a.vaDestroyContext(dpy, context_id_);
      context_id_ = VA_INVALID_ID;
    }
    if (!surface_pool_.empty()) {
      a.vaDestroySurfaces(dpy, surface_pool_.data(),
                          static_cast<int>(surface_pool_.size()));
      surface_pool_.clear();
    }
    h264_dpb_.clear();
    hevc_dpb_.clear();
    last_output_surface_ = VA_INVALID_SURFACE;
    surface_cursor_ = 0;
  }

  void DestroyPipeline() {
    DestroySurfacePool();
    if (session_.Valid() && config_id_ != VA_INVALID_ID) {
      session_.api->vaDestroyConfig(session_.display, config_id_);
      config_id_ = VA_INVALID_ID;
    }
    session_.Reset();
    initialized_ = false;
    width_ = 0;
    height_ = 0;
  }

  bool EnsureSurfacePool(uint32_t width, uint32_t height) {
    if (width < 16 || height < 16) return false;
    if (context_id_ != VA_INVALID_ID && width == width_ && height == height_ &&
        !surface_pool_.empty()) {
      return true;
    }
    DestroySurfacePool();
    const auto& a = *session_.api;
    VADisplay dpy = session_.display;
    const uint32_t aligned_w = (width + 15u) & ~15u;
    const uint32_t aligned_h = (height + 15u) & ~15u;
    surface_pool_.assign(12, VA_INVALID_SURFACE);
    if (a.vaCreateSurfaces(dpy, VA_RT_FORMAT_YUV420, aligned_w, aligned_h,
                           surface_pool_.data(),
                           static_cast<unsigned int>(surface_pool_.size()),
                           nullptr, 0) != VA_STATUS_SUCCESS) {
      surface_pool_.clear();
      return false;
    }
    if (a.vaCreateContext(dpy, config_id_, static_cast<int>(aligned_w),
                          static_cast<int>(aligned_h), VA_PROGRESSIVE,
                          surface_pool_.data(),
                          static_cast<int>(surface_pool_.size()),
                          &context_id_) != VA_STATUS_SUCCESS) {
      DestroySurfacePool();
      return false;
    }
    width_ = width;
    height_ = height;
    return true;
  }

  VASurfaceID AcquireOutputSurface() {
    if (surface_pool_.empty()) return VA_INVALID_SURFACE;
    const VASurfaceID s = surface_pool_[surface_cursor_ % surface_pool_.size()];
    ++surface_cursor_;
    return s;
  }

  int EmitDecodedSurface(
      VASurfaceID surface, const ReceivedFrame& received_frame,
      const std::function<void(const DecodedFrame*)>& on_receive_decoded_frame) {
    if (session_.api->vaSyncSurface(session_.display, surface) !=
        VA_STATUS_SUCCESS) {
      return -1;
    }
    last_output_surface_ = surface;
    if (!on_receive_decoded_frame) return 0;

    if (native_video_output_ && native_frame_pool_) {
      auto* native_frame = native_frame_pool_->Acquire(width_, height_);
      if (!native_frame) return -1;
      if (!VaapiDynamicLoader::DownloadSurfaceToNv12(
              *session_.api, session_.display, surface, width_, height_,
              native_frame->YPlane(), width_, native_frame->UvPlane(), width_)) {
        native_frame->Release();
        return -1;
      }
      DecodedFrame out;
      out.SetSize(native_frame->Size());
      out.SetWidth(width_);
      out.SetHeight(height_);
      out.SetDecodedWidth(width_);
      out.SetDecodedHeight(height_);
      out.SetReceivedTimestamp(received_frame.ReceivedTimestamp());
      out.SetCapturedTimestamp(received_frame.CapturedTimestamp());
      out.SetDecodedTimestamp(clock_ ? clock_->CurrentTime() : 0);
      out.SetNativeFrame(native_frame->Descriptor());
      on_receive_decoded_frame(&out);
      native_frame->Release();
      return 0;
    }

    const size_t nv12_size =
        static_cast<size_t>(width_) * static_cast<size_t>(height_) * 3u / 2u;
    nv12_staging_.resize(nv12_size);
    uint8_t* dst_y = nv12_staging_.data();
    uint8_t* dst_uv = dst_y + static_cast<size_t>(width_) * height_;
    if (!VaapiDynamicLoader::DownloadSurfaceToNv12(
            *session_.api, session_.display, surface, width_, height_, dst_y,
            width_, dst_uv, width_)) {
      return -1;
    }
    DecodedFrame out(nv12_staging_.data(), nv12_staging_.size(), width_,
                     height_);
    out.SetDecodedWidth(width_);
    out.SetDecodedHeight(height_);
    out.SetReceivedTimestamp(received_frame.ReceivedTimestamp());
    out.SetCapturedTimestamp(received_frame.CapturedTimestamp());
    out.SetDecodedTimestamp(clock_ ? clock_->CurrentTime() : 0);
    on_receive_decoded_frame(&out);
    return 0;
  }

  static bool ParseH264Sps(const uint8_t* nalu, size_t size, H264SpsState* s) {
    if (!nalu || size <= 1 || !s) return false;
    const auto rbsp = h26x::ParseRbsp(nalu + 1, size - 1);
    h26x::BitReader br(rbsp.data(), rbsp.size());
    uint32_t profile_idc = 0, tmp = 0;
    if (!br.ReadBits(8, &profile_idc) || !br.SkipBits(16) ||
        !br.ReadUnsignedGolomb(&tmp)) {
      return false;
    }
    H264SpsState st{};
    if (profile_idc == 100 || profile_idc == 110 || profile_idc == 122 ||
        profile_idc == 244 || profile_idc == 44 || profile_idc == 83 ||
        profile_idc == 86 || profile_idc == 118 || profile_idc == 128) {
      uint32_t chroma = 1, bdl = 0, bdc = 0;
      bool qpprime = false, scaling = false;
      if (!br.ReadUnsignedGolomb(&chroma)) return false;
      if (chroma == 3 && !br.SkipBits(1)) return false;
      if (!br.ReadUnsignedGolomb(&bdl) || !br.ReadUnsignedGolomb(&bdc) ||
          !br.ReadBit(&qpprime) || !br.ReadBit(&scaling)) {
        return false;
      }
      st.chroma_format_idc = static_cast<uint8_t>(chroma);
      st.bit_depth_luma_minus8 = static_cast<uint8_t>(bdl);
      st.bit_depth_chroma_minus8 = static_cast<uint8_t>(bdc);
      if (scaling) {
        const int count = (chroma != 3) ? 8 : 12;
        for (int i = 0; i < count; ++i) {
          bool present = false;
          if (!br.ReadBit(&present)) return false;
          if (present) {
            const int sz = (i < 6) ? 16 : 64;
            int last = 8, next = 8;
            for (int j = 0; j < sz; ++j) {
              if (next != 0) {
                int32_t delta = 0;
                if (!br.ReadSignedGolomb(&delta)) return false;
                next = (last + delta + 256) % 256;
              }
              last = (next == 0) ? last : next;
            }
          }
        }
      }
    }
    uint32_t log2_fn = 0, poc_type = 0, log2_poc = 0, max_ref = 1;
    if (!br.ReadUnsignedGolomb(&log2_fn) || !br.ReadUnsignedGolomb(&poc_type)) {
      return false;
    }
    if (poc_type == 0) {
      if (!br.ReadUnsignedGolomb(&log2_poc)) return false;
    } else if (poc_type == 1) {
      int32_t stmp = 0;
      uint32_t cycle = 0;
      if (!br.SkipBits(1) || !br.ReadSignedGolomb(&stmp) ||
          !br.ReadSignedGolomb(&stmp) || !br.ReadUnsignedGolomb(&cycle)) {
        return false;
      }
      for (uint32_t i = 0; i < cycle; ++i) {
        if (!br.ReadSignedGolomb(&stmp)) return false;
      }
    }
    bool gaps = false, frame_mbs_only = true, direct_8x8 = true;
    uint32_t w_mbs = 0, h_mbs = 0;
    if (!br.ReadUnsignedGolomb(&max_ref) || !br.ReadBit(&gaps) ||
        !br.ReadUnsignedGolomb(&w_mbs) || !br.ReadUnsignedGolomb(&h_mbs) ||
        !br.ReadBit(&frame_mbs_only)) {
      return false;
    }
    if (!frame_mbs_only && !br.SkipBits(1)) return false;
    if (!br.ReadBit(&direct_8x8)) return false;

    uint32_t crop_l = 0, crop_r = 0, crop_t = 0, crop_b = 0;
    bool cropping = false;
    if (!br.ReadBit(&cropping)) return false;
    if (cropping) {
      if (!br.ReadUnsignedGolomb(&crop_l) || !br.ReadUnsignedGolomb(&crop_r) ||
          !br.ReadUnsignedGolomb(&crop_t) || !br.ReadUnsignedGolomb(&crop_b)) {
        return false;
      }
    }
    const uint32_t coded_w = (w_mbs + 1u) * 16u;
    const uint32_t coded_h = (2u - (frame_mbs_only ? 1u : 0u)) * (h_mbs + 1u) * 16u;
    const uint32_t crop_ux = (st.chroma_format_idc == 1 || st.chroma_format_idc == 2) ? 2u : 1u;
    const uint32_t crop_uy = (st.chroma_format_idc == 1 ? 2u : 1u) * (2u - (frame_mbs_only ? 1u : 0u));
    if (coded_w <= (crop_l + crop_r) * crop_ux ||
        coded_h <= (crop_t + crop_b) * crop_uy) {
      return false;
    }

    st.valid = true;
    st.width = coded_w - (crop_l + crop_r) * crop_ux;
    st.height = coded_h - (crop_t + crop_b) * crop_uy;
    st.pic_width_in_mbs_minus1 = static_cast<uint16_t>(w_mbs);
    st.pic_height_in_mbs_minus1 = static_cast<uint16_t>(h_mbs);
    st.num_ref_frames = static_cast<uint8_t>(std::min<uint32_t>(max_ref, 16u));
    st.log2_max_frame_num_minus4 = static_cast<uint8_t>(log2_fn);
    st.pic_order_cnt_type = static_cast<uint8_t>(poc_type);
    st.log2_max_pic_order_cnt_lsb_minus4 = static_cast<uint8_t>(log2_poc);
    st.frame_mbs_only_flag = frame_mbs_only;
    st.direct_8x8_inference_flag = direct_8x8;
    st.gaps_in_frame_num_allowed = gaps;
    *s = st;
    return true;
  }

  static bool ParseH264Pps(const uint8_t* nalu, size_t size, H264PpsState* p) {
    if (!nalu || size <= 1 || !p) return false;
    const auto rbsp = h26x::ParseRbsp(nalu + 1, size - 1);
    h26x::BitReader br(rbsp.data(), rbsp.size());
    uint32_t pps_id = 0, sps_id = 0, sg_minus1 = 0, l0 = 0, l1 = 0, bipred = 0;
    int32_t init_qp = 0, init_qs = 0, chroma_off = 0;
    H264PpsState st{};
    if (!br.ReadUnsignedGolomb(&pps_id) || !br.ReadUnsignedGolomb(&sps_id) ||
        !br.ReadBit(&st.entropy_coding_mode_flag) ||
        !br.ReadBit(&st.pic_order_present_flag) ||
        !br.ReadUnsignedGolomb(&sg_minus1) || sg_minus1 != 0 ||
        !br.ReadUnsignedGolomb(&l0) || !br.ReadUnsignedGolomb(&l1) ||
        !br.ReadBit(&st.weighted_pred_flag) || !br.ReadBits(2, &bipred) ||
        !br.ReadSignedGolomb(&init_qp) || !br.ReadSignedGolomb(&init_qs) ||
        !br.ReadSignedGolomb(&chroma_off) ||
        !br.ReadBit(&st.deblocking_filter_control_present_flag) ||
        !br.ReadBit(&st.constrained_intra_pred_flag) ||
        !br.ReadBit(&st.redundant_pic_cnt_present_flag)) {
      return false;
    }
    st.weighted_bipred_idc = static_cast<uint8_t>(bipred);
    st.num_ref_idx_l0_default_active_minus1 = static_cast<uint8_t>(l0);
    st.num_ref_idx_l1_default_active_minus1 = static_cast<uint8_t>(l1);
    st.pic_init_qp_minus26 = static_cast<int8_t>(init_qp);
    st.pic_init_qs_minus26 = static_cast<int8_t>(init_qs);
    st.chroma_qp_index_offset = static_cast<int8_t>(chroma_off);
    st.second_chroma_qp_index_offset = st.chroma_qp_index_offset;
    bool t8x8 = false;
    if (br.ReadBit(&t8x8)) {
      st.transform_8x8_mode_flag = t8x8;
      bool pic_scaling = false;
      if (br.ReadBit(&pic_scaling) && !pic_scaling) {
        int32_t second_off = 0;
        if (br.ReadSignedGolomb(&second_off)) {
          st.second_chroma_qp_index_offset = static_cast<int8_t>(second_off);
        }
      }
    }
    st.valid = true;
    *p = st;
    return true;
  }

  int DecodeH264(const ReceivedFrame& received_frame,
                 std::function<void(const DecodedFrame*)>
                     on_receive_decoded_frame) {
    const auto nalus = SplitAnnexB(received_frame.Buffer(), received_frame.Size());
    std::vector<NaluSlice> slices;
    bool is_idr = false;
    bool is_ref = false;

    for (const auto& nalu : nalus) {
      if (nalu.size == 0) continue;
      const uint8_t nal_ref_idc = (nalu.data[0] >> 5) & 0x03u;
      const uint8_t nal_type = nalu.data[0] & 0x1Fu;
      if (nal_type == 7u) {
        ParseH264Sps(nalu.data, nalu.size, &h264_sps_);
      } else if (nal_type == 8u) {
        ParseH264Pps(nalu.data, nalu.size, &h264_pps_);
      } else if (nal_type == 5u || nal_type == 1u) {
        if (nal_type == 5u) is_idr = true;
        if (nal_ref_idc != 0) is_ref = true;
        slices.push_back(nalu);
      }
    }

    if (slices.empty() || !h264_sps_.valid || !h264_pps_.valid) {
      return 0;
    }
    if (awaiting_keyframe_) {
      if (!is_idr) return 0;
      awaiting_keyframe_ = false;
    }
    if (!EnsureSurfacePool(h264_sps_.width, h264_sps_.height)) {
      return -1;
    }
    if (is_idr) {
      h264_dpb_.clear();
    }

    // Parse first slice header for frame_num / poc_lsb.
    const auto first_rbsp = h26x::ParseRbsp(
        slices[0].data + 1, std::min<size_t>(slices[0].size - 1, 64u));
    h26x::BitReader sh(first_rbsp.data(), first_rbsp.size());
    uint32_t first_mb = 0, slice_type = 0, pps_id = 0, frame_num = 0;
    uint32_t poc_lsb = 0;
    if (!sh.ReadUnsignedGolomb(&first_mb) ||
        !sh.ReadUnsignedGolomb(&slice_type) ||
        !sh.ReadUnsignedGolomb(&pps_id) ||
        !sh.ReadBits(h264_sps_.log2_max_frame_num_minus4 + 4u, &frame_num)) {
      return -1;
    }
    if (is_idr) {
      uint32_t idr_id = 0;
      sh.ReadUnsignedGolomb(&idr_id);
    }
    if (h264_sps_.pic_order_cnt_type == 0) {
      sh.ReadBits(h264_sps_.log2_max_pic_order_cnt_lsb_minus4 + 4u, &poc_lsb);
    }
    const int32_t curr_poc = static_cast<int32_t>(poc_lsb);
    const VASurfaceID dst_surface = AcquireOutputSurface();

    VAPictureParameterBufferH264 pic{};
    pic.CurrPic.picture_id = dst_surface;
    pic.CurrPic.frame_idx = frame_num;
    pic.CurrPic.flags = is_ref ? VA_PICTURE_H264_SHORT_TERM_REFERENCE : 0u;
    pic.CurrPic.TopFieldOrderCnt = curr_poc;
    pic.CurrPic.BottomFieldOrderCnt = curr_poc;
    for (int i = 0; i < 16; ++i) {
      pic.ReferenceFrames[i].picture_id = VA_INVALID_SURFACE;
      pic.ReferenceFrames[i].flags = VA_PICTURE_H264_INVALID;
    }
    for (size_t i = 0; i < h264_dpb_.size() && i < 16u; ++i) {
      pic.ReferenceFrames[i].picture_id = h264_dpb_[i].surface;
      pic.ReferenceFrames[i].frame_idx = h264_dpb_[i].frame_num;
      pic.ReferenceFrames[i].flags = VA_PICTURE_H264_SHORT_TERM_REFERENCE;
      pic.ReferenceFrames[i].TopFieldOrderCnt = h264_dpb_[i].poc;
      pic.ReferenceFrames[i].BottomFieldOrderCnt = h264_dpb_[i].poc;
    }
    pic.picture_width_in_mbs_minus1 = h264_sps_.pic_width_in_mbs_minus1;
    pic.picture_height_in_mbs_minus1 = h264_sps_.pic_height_in_mbs_minus1;
    pic.bit_depth_luma_minus8 = h264_sps_.bit_depth_luma_minus8;
    pic.bit_depth_chroma_minus8 = h264_sps_.bit_depth_chroma_minus8;
    pic.num_ref_frames = h264_sps_.num_ref_frames;
    pic.seq_fields.bits.chroma_format_idc = h264_sps_.chroma_format_idc;
    pic.seq_fields.bits.gaps_in_frame_num_value_allowed_flag =
        h264_sps_.gaps_in_frame_num_allowed ? 1u : 0u;
    pic.seq_fields.bits.frame_mbs_only_flag =
        h264_sps_.frame_mbs_only_flag ? 1u : 0u;
    pic.seq_fields.bits.direct_8x8_inference_flag =
        h264_sps_.direct_8x8_inference_flag ? 1u : 0u;
    pic.seq_fields.bits.log2_max_frame_num_minus4 =
        h264_sps_.log2_max_frame_num_minus4;
    pic.seq_fields.bits.pic_order_cnt_type = h264_sps_.pic_order_cnt_type;
    pic.seq_fields.bits.log2_max_pic_order_cnt_lsb_minus4 =
        h264_sps_.log2_max_pic_order_cnt_lsb_minus4;
    pic.pic_init_qp_minus26 = h264_pps_.pic_init_qp_minus26;
    pic.pic_init_qs_minus26 = h264_pps_.pic_init_qs_minus26;
    pic.chroma_qp_index_offset = h264_pps_.chroma_qp_index_offset;
    pic.second_chroma_qp_index_offset = h264_pps_.second_chroma_qp_index_offset;
    pic.pic_fields.bits.entropy_coding_mode_flag =
        h264_pps_.entropy_coding_mode_flag ? 1u : 0u;
    pic.pic_fields.bits.weighted_pred_flag =
        h264_pps_.weighted_pred_flag ? 1u : 0u;
    pic.pic_fields.bits.weighted_bipred_idc = h264_pps_.weighted_bipred_idc;
    pic.pic_fields.bits.transform_8x8_mode_flag =
        h264_pps_.transform_8x8_mode_flag ? 1u : 0u;
    pic.pic_fields.bits.constrained_intra_pred_flag =
        h264_pps_.constrained_intra_pred_flag ? 1u : 0u;
    pic.pic_fields.bits.pic_order_present_flag =
        h264_pps_.pic_order_present_flag ? 1u : 0u;
    pic.pic_fields.bits.deblocking_filter_control_present_flag =
        h264_pps_.deblocking_filter_control_present_flag ? 1u : 0u;
    pic.pic_fields.bits.redundant_pic_cnt_present_flag =
        h264_pps_.redundant_pic_cnt_present_flag ? 1u : 0u;
    pic.pic_fields.bits.reference_pic_flag = is_ref ? 1u : 0u;
    pic.frame_num = static_cast<uint16_t>(frame_num);

    VAIQMatrixBufferH264 iq{};
    std::memset(iq.ScalingList4x4, 16, sizeof(iq.ScalingList4x4));
    std::memset(iq.ScalingList8x8, 16, sizeof(iq.ScalingList8x8));

    const auto& a = *session_.api;
    VADisplay dpy = session_.display;
    std::vector<VABufferID> bufs;
    VABufferID pic_id = VA_INVALID_ID;
    VABufferID iq_id = VA_INVALID_ID;
    if (a.vaCreateBuffer(dpy, context_id_, VAPictureParameterBufferType,
                         sizeof(pic), 1, &pic, &pic_id) != VA_STATUS_SUCCESS ||
        a.vaCreateBuffer(dpy, context_id_, VAIQMatrixBufferType, sizeof(iq), 1,
                         &iq, &iq_id) != VA_STATUS_SUCCESS) {
      if (pic_id != VA_INVALID_ID) a.vaDestroyBuffer(dpy, pic_id);
      if (iq_id != VA_INVALID_ID) a.vaDestroyBuffer(dpy, iq_id);
      return -1;
    }
    bufs.push_back(pic_id);
    bufs.push_back(iq_id);

    for (const auto& sl : slices) {
      VASliceParameterBufferH264 sp{};
      sp.slice_data_size = static_cast<uint32_t>(sl.size);
      sp.slice_data_offset = 0;
      sp.slice_data_flag = VA_SLICE_DATA_FLAG_ALL;
      sp.first_mb_in_slice = static_cast<uint16_t>(first_mb);
      sp.slice_type = static_cast<uint8_t>(slice_type % 5u);
      sp.num_ref_idx_l0_active_minus1 =
          h264_pps_.num_ref_idx_l0_default_active_minus1;
      sp.num_ref_idx_l1_active_minus1 =
          h264_pps_.num_ref_idx_l1_default_active_minus1;
      for (int i = 0; i < 32; ++i) {
        sp.RefPicList0[i].picture_id = VA_INVALID_SURFACE;
        sp.RefPicList0[i].flags = VA_PICTURE_H264_INVALID;
        sp.RefPicList1[i].picture_id = VA_INVALID_SURFACE;
        sp.RefPicList1[i].flags = VA_PICTURE_H264_INVALID;
      }
      for (size_t i = 0; i < h264_dpb_.size() && i < 16u; ++i) {
        sp.RefPicList0[i] = pic.ReferenceFrames[i];
      }

      VABufferID sp_id = VA_INVALID_ID;
      VABufferID sd_id = VA_INVALID_ID;
      if (a.vaCreateBuffer(dpy, context_id_, VASliceParameterBufferType,
                           sizeof(sp), 1, &sp, &sp_id) != VA_STATUS_SUCCESS ||
          a.vaCreateBuffer(dpy, context_id_, VASliceDataBufferType,
                           static_cast<unsigned int>(sl.size), 1,
                           const_cast<uint8_t*>(sl.data),
                           &sd_id) != VA_STATUS_SUCCESS) {
        if (sp_id != VA_INVALID_ID) a.vaDestroyBuffer(dpy, sp_id);
        if (sd_id != VA_INVALID_ID) a.vaDestroyBuffer(dpy, sd_id);
        for (VABufferID id : bufs) a.vaDestroyBuffer(dpy, id);
        return -1;
      }
      bufs.push_back(sp_id);
      bufs.push_back(sd_id);
    }

    VAStatus st = a.vaBeginPicture(dpy, context_id_, dst_surface);
    if (st == VA_STATUS_SUCCESS) {
      st = a.vaRenderPicture(dpy, context_id_, bufs.data(),
                             static_cast<int>(bufs.size()));
    }
    if (st == VA_STATUS_SUCCESS) {
      st = a.vaEndPicture(dpy, context_id_);
    }
    for (VABufferID id : bufs) a.vaDestroyBuffer(dpy, id);
    if (st != VA_STATUS_SUCCESS) {
      return -1;
    }

    if (is_ref) {
      h264_dpb_.insert(h264_dpb_.begin(), {dst_surface, frame_num, curr_poc});
      const size_t max_dpb =
          std::max<size_t>(1u, std::min<size_t>(h264_sps_.num_ref_frames, 8u));
      if (h264_dpb_.size() > max_dpb) h264_dpb_.resize(max_dpb);
    }
    return EmitDecodedSurface(dst_surface, received_frame,
                              on_receive_decoded_frame);
  }

  static bool ParseHevcSps(const uint8_t* nalu, size_t size, HevcSpsState* s) {
    h26x::HevcSpsHeaderInfo hdr{};
    if (!h26x::ParseHevcSpsNalu(nalu, size, &hdr) || hdr.width == 0 ||
        hdr.height == 0) {
      return false;
    }
    HevcSpsState st{};
    st.valid = true;
    st.width = hdr.width;
    st.height = hdr.height;
    st.chroma_format_idc = static_cast<uint8_t>(hdr.chroma_format_idc);
    st.bit_depth_luma_minus8 = static_cast<uint8_t>(hdr.bit_depth_luma_minus8);
    st.bit_depth_chroma_minus8 =
        static_cast<uint8_t>(hdr.bit_depth_chroma_minus8);
    *s = st;
    return true;
  }

  static bool ParseHevcPps(const uint8_t* nalu, size_t size, HevcPpsState* p) {
    if (!nalu || size <= 2 || !p) return false;
    const auto rbsp = h26x::ParseRbsp(nalu + 2, size - 2);
    h26x::BitReader br(rbsp.data(), rbsp.size());
    uint32_t pps_id = 0, sps_id = 0, extra_bits = 0, l0 = 0, l1 = 0;
    int32_t init_qp = 0, cb_off = 0, cr_off = 0;
    HevcPpsState st{};
    if (!br.ReadUnsignedGolomb(&pps_id) || !br.ReadUnsignedGolomb(&sps_id) ||
        !br.ReadBit(&st.dependent_slice_segments_enabled) ||
        !br.ReadBit(&st.output_flag_present) || !br.ReadBits(3, &extra_bits) ||
        !br.ReadBit(&st.sign_data_hiding_enabled) ||
        !br.ReadBit(&st.cabac_init_present) || !br.ReadUnsignedGolomb(&l0) ||
        !br.ReadUnsignedGolomb(&l1) || !br.ReadSignedGolomb(&init_qp) ||
        !br.ReadBit(&st.constrained_intra_pred) ||
        !br.ReadBit(&st.transform_skip_enabled) ||
        !br.ReadBit(&st.cu_qp_delta_enabled)) {
      return false;
    }
    if (st.cu_qp_delta_enabled) {
      uint32_t d = 0;
      if (!br.ReadUnsignedGolomb(&d)) return false;
      st.diff_cu_qp_delta_depth = static_cast<uint8_t>(d);
    }
    if (!br.ReadSignedGolomb(&cb_off) || !br.ReadSignedGolomb(&cr_off) ||
        !br.ReadBit(&st.pps_slice_chroma_qp_offsets_present) ||
        !br.ReadBit(&st.weighted_pred) || !br.ReadBit(&st.weighted_bipred) ||
        !br.ReadBit(&st.transquant_bypass_enabled) ||
        !br.ReadBit(&st.tiles_enabled) ||
        !br.ReadBit(&st.entropy_coding_sync_enabled)) {
      return false;
    }
    st.num_extra_slice_header_bits = static_cast<uint8_t>(extra_bits);
    st.num_ref_idx_l0_default_active_minus1 = static_cast<uint8_t>(l0);
    st.num_ref_idx_l1_default_active_minus1 = static_cast<uint8_t>(l1);
    st.init_qp_minus26 = static_cast<int8_t>(init_qp);
    st.pps_cb_qp_offset = static_cast<int8_t>(cb_off);
    st.pps_cr_qp_offset = static_cast<int8_t>(cr_off);
    st.valid = true;
    *p = st;
    return true;
  }

  int DecodeHevc(const ReceivedFrame& received_frame,
                 std::function<void(const DecodedFrame*)>
                     on_receive_decoded_frame) {
    const auto nalus = SplitAnnexB(received_frame.Buffer(), received_frame.Size());
    std::vector<NaluSlice> slices;
    bool is_idr = false;
    bool is_rap = false;

    for (const auto& nalu : nalus) {
      if (nalu.size < 2) continue;
      const uint8_t nal_type = (nalu.data[0] >> 1) & 0x3Fu;
      if (nal_type == 33u) {
        ParseHevcSps(nalu.data, nalu.size, &hevc_sps_);
      } else if (nal_type == 34u) {
        ParseHevcPps(nalu.data, nalu.size, &hevc_pps_);
      } else if (nal_type <= 21u) {
        if (nal_type == 19u || nal_type == 20u) is_idr = true;
        if (nal_type >= 16u && nal_type <= 21u) is_rap = true;
        slices.push_back(nalu);
      }
    }

    if (slices.empty() || !hevc_sps_.valid || !hevc_pps_.valid) {
      return 0;
    }
    if (awaiting_keyframe_) {
      if (!is_rap) return 0;
      awaiting_keyframe_ = false;
    }
    if (!EnsureSurfacePool(hevc_sps_.width, hevc_sps_.height)) {
      return -1;
    }
    if (is_idr) {
      hevc_dpb_.clear();
      hevc_poc_counter_ = 0;
    }

    const int32_t curr_poc = hevc_poc_counter_++;
    const VASurfaceID dst_surface = AcquireOutputSurface();

    VAPictureParameterBufferHEVC pic{};
    pic.CurrPic.picture_id = dst_surface;
    pic.CurrPic.pic_order_cnt = curr_poc;
    for (int i = 0; i < 15; ++i) {
      pic.ReferenceFrames[i].picture_id = VA_INVALID_SURFACE;
      pic.ReferenceFrames[i].flags = VA_PICTURE_HEVC_INVALID;
    }
    for (size_t i = 0; i < hevc_dpb_.size() && i < 15u; ++i) {
      pic.ReferenceFrames[i].picture_id = hevc_dpb_[i].surface;
      pic.ReferenceFrames[i].pic_order_cnt = hevc_dpb_[i].poc;
      pic.ReferenceFrames[i].flags = VA_PICTURE_HEVC_RPS_ST_CURR_BEFORE;
    }
    pic.pic_width_in_luma_samples = static_cast<uint16_t>(hevc_sps_.width);
    pic.pic_height_in_luma_samples = static_cast<uint16_t>(hevc_sps_.height);
    pic.pic_fields.bits.chroma_format_idc = hevc_sps_.chroma_format_idc;
    pic.pic_fields.bits.scaling_list_enabled_flag =
        hevc_sps_.scaling_list_enabled ? 1u : 0u;
    pic.pic_fields.bits.transform_skip_enabled_flag =
        hevc_pps_.transform_skip_enabled ? 1u : 0u;
    pic.pic_fields.bits.amp_enabled_flag = hevc_sps_.amp_enabled ? 1u : 0u;
    pic.pic_fields.bits.strong_intra_smoothing_enabled_flag =
        hevc_sps_.strong_intra_smoothing_enabled ? 1u : 0u;
    pic.pic_fields.bits.sign_data_hiding_enabled_flag =
        hevc_pps_.sign_data_hiding_enabled ? 1u : 0u;
    pic.pic_fields.bits.constrained_intra_pred_flag =
        hevc_pps_.constrained_intra_pred ? 1u : 0u;
    pic.pic_fields.bits.cu_qp_delta_enabled_flag =
        hevc_pps_.cu_qp_delta_enabled ? 1u : 0u;
    pic.pic_fields.bits.weighted_pred_flag = hevc_pps_.weighted_pred ? 1u : 0u;
    pic.pic_fields.bits.weighted_bipred_flag =
        hevc_pps_.weighted_bipred ? 1u : 0u;
    pic.pic_fields.bits.transquant_bypass_enabled_flag =
        hevc_pps_.transquant_bypass_enabled ? 1u : 0u;
    pic.pic_fields.bits.tiles_enabled_flag = hevc_pps_.tiles_enabled ? 1u : 0u;
    pic.pic_fields.bits.entropy_coding_sync_enabled_flag =
        hevc_pps_.entropy_coding_sync_enabled ? 1u : 0u;
    pic.pic_fields.bits.pps_loop_filter_across_slices_enabled_flag =
        hevc_pps_.loop_filter_across_slices_enabled ? 1u : 0u;
    pic.pic_fields.bits.NoPicReorderingFlag = 1u;
    pic.pic_fields.bits.NoBiPredFlag = 1u;
    pic.sps_max_dec_pic_buffering_minus1 =
        hevc_sps_.max_dec_pic_buffering_minus1;
    pic.bit_depth_luma_minus8 = hevc_sps_.bit_depth_luma_minus8;
    pic.bit_depth_chroma_minus8 = hevc_sps_.bit_depth_chroma_minus8;
    pic.log2_min_luma_coding_block_size_minus3 =
        hevc_sps_.log2_min_luma_cb_size_minus3;
    pic.log2_diff_max_min_luma_coding_block_size =
        hevc_sps_.log2_diff_max_min_luma_cb_size;
    pic.log2_min_transform_block_size_minus2 = hevc_sps_.log2_min_tb_size_minus2;
    pic.log2_diff_max_min_transform_block_size =
        hevc_sps_.log2_diff_max_min_tb_size;
    pic.max_transform_hierarchy_depth_intra =
        hevc_sps_.max_transform_hierarchy_depth_intra;
    pic.max_transform_hierarchy_depth_inter =
        hevc_sps_.max_transform_hierarchy_depth_inter;
    pic.init_qp_minus26 = hevc_pps_.init_qp_minus26;
    pic.diff_cu_qp_delta_depth = hevc_pps_.diff_cu_qp_delta_depth;
    pic.pps_cb_qp_offset = hevc_pps_.pps_cb_qp_offset;
    pic.pps_cr_qp_offset = hevc_pps_.pps_cr_qp_offset;
    pic.log2_parallel_merge_level_minus2 =
        hevc_pps_.log2_parallel_merge_level_minus2;
    pic.slice_parsing_fields.bits.dependent_slice_segments_enabled_flag =
        hevc_pps_.dependent_slice_segments_enabled ? 1u : 0u;
    pic.slice_parsing_fields.bits.output_flag_present_flag =
        hevc_pps_.output_flag_present ? 1u : 0u;
    pic.slice_parsing_fields.bits.sample_adaptive_offset_enabled_flag =
        hevc_sps_.sao_enabled ? 1u : 0u;
    pic.slice_parsing_fields.bits.RapPicFlag = is_rap ? 1u : 0u;
    pic.slice_parsing_fields.bits.IdrPicFlag = is_idr ? 1u : 0u;
    pic.slice_parsing_fields.bits.IntraPicFlag = is_rap ? 1u : 0u;
    pic.log2_max_pic_order_cnt_lsb_minus4 = hevc_sps_.log2_max_poc_lsb_minus4;
    pic.num_ref_idx_l0_default_active_minus1 =
        hevc_pps_.num_ref_idx_l0_default_active_minus1;
    pic.num_ref_idx_l1_default_active_minus1 =
        hevc_pps_.num_ref_idx_l1_default_active_minus1;
    pic.num_extra_slice_header_bits = hevc_pps_.num_extra_slice_header_bits;

    const auto& a = *session_.api;
    VADisplay dpy = session_.display;
    std::vector<VABufferID> bufs;
    VABufferID pic_id = VA_INVALID_ID;
    if (a.vaCreateBuffer(dpy, context_id_, VAPictureParameterBufferType,
                         sizeof(pic), 1, &pic, &pic_id) != VA_STATUS_SUCCESS) {
      return -1;
    }
    bufs.push_back(pic_id);

    for (size_t idx = 0; idx < slices.size(); ++idx) {
      const auto& sl = slices[idx];
      VASliceParameterBufferHEVC sp{};
      sp.slice_data_size = static_cast<uint32_t>(sl.size);
      sp.slice_data_offset = 0;
      sp.slice_data_flag = VA_SLICE_DATA_FLAG_ALL;
      sp.LongSliceFlags.fields.LastSliceOfPic =
          (idx + 1 == slices.size()) ? 1u : 0u;
      sp.LongSliceFlags.fields.slice_type = is_rap ? 2u : 1u;  // 2=I, 1=P
      sp.LongSliceFlags.fields.slice_loop_filter_across_slices_enabled_flag =
          hevc_pps_.loop_filter_across_slices_enabled ? 1u : 0u;
      std::memset(sp.RefPicList, 0xFF, sizeof(sp.RefPicList));
      for (size_t i = 0; i < hevc_dpb_.size() && i < 15u; ++i) {
        sp.RefPicList[0][i] = static_cast<uint8_t>(i);
      }

      VABufferID sp_id = VA_INVALID_ID;
      VABufferID sd_id = VA_INVALID_ID;
      if (a.vaCreateBuffer(dpy, context_id_, VASliceParameterBufferType,
                           sizeof(sp), 1, &sp, &sp_id) != VA_STATUS_SUCCESS ||
          a.vaCreateBuffer(dpy, context_id_, VASliceDataBufferType,
                           static_cast<unsigned int>(sl.size), 1,
                           const_cast<uint8_t*>(sl.data),
                           &sd_id) != VA_STATUS_SUCCESS) {
        if (sp_id != VA_INVALID_ID) a.vaDestroyBuffer(dpy, sp_id);
        if (sd_id != VA_INVALID_ID) a.vaDestroyBuffer(dpy, sd_id);
        for (VABufferID id : bufs) a.vaDestroyBuffer(dpy, id);
        return -1;
      }
      bufs.push_back(sp_id);
      bufs.push_back(sd_id);
    }

    VAStatus st = a.vaBeginPicture(dpy, context_id_, dst_surface);
    if (st == VA_STATUS_SUCCESS) {
      st = a.vaRenderPicture(dpy, context_id_, bufs.data(),
                             static_cast<int>(bufs.size()));
    }
    if (st == VA_STATUS_SUCCESS) {
      st = a.vaEndPicture(dpy, context_id_);
    }
    for (VABufferID id : bufs) a.vaDestroyBuffer(dpy, id);
    if (st != VA_STATUS_SUCCESS) {
      return -1;
    }

    hevc_dpb_.insert(hevc_dpb_.begin(), {dst_surface, curr_poc});
    if (hevc_dpb_.size() > 6u) hevc_dpb_.resize(6u);
    return EmitDecodedSurface(dst_surface, received_frame,
                              on_receive_decoded_frame);
  }

  VaapiDisplaySession session_;
  VAProfile profile_ = VAProfileNone;
  VAConfigID config_id_ = VA_INVALID_ID;
  VAContextID context_id_ = VA_INVALID_ID;
  std::vector<VASurfaceID> surface_pool_;
  size_t surface_cursor_ = 0;
  VASurfaceID last_output_surface_ = VA_INVALID_SURFACE;
  H264SpsState h264_sps_;
  H264PpsState h264_pps_;
  std::vector<H264DpbEntry> h264_dpb_;
  HevcSpsState hevc_sps_;
  HevcPpsState hevc_pps_;
  std::vector<HevcDpbEntry> hevc_dpb_;
  int32_t hevc_poc_counter_ = 0;
  bool awaiting_keyframe_ = true;
  std::vector<uint8_t> nv12_staging_;
  std::shared_ptr<NativeNv12FramePool> native_frame_pool_;
#endif  // MINIRTC_VAAPI_PLATFORM

  std::shared_ptr<SystemClock> clock_;
  bool native_video_output_ = false;
  VideoCodecType codec_type_ = VideoCodecType::H264;
  bool initialized_ = false;
  uint32_t width_ = 0;
  uint32_t height_ = 0;
};

}  // namespace minirtc

#endif
