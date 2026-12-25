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
    // Current VA-API decode pipeline allocates 8-bit VA_RT_FORMAT_YUV420
    // surfaces and downloads 8-bit NV12; do not report 10-bit decode support.
    if (ten_bit) {
      return false;
    }
    // Self-contained VLD parser supports H.264 and HEVC (8-bit).
    // AV1 software decoding uses dav1d unless full AV1 OBU->VA-API VLD is
    // built against system libva headers.
    if (codec_type == VideoCodecType::AV1) {
      return false;
    }
    return VaapiDynamicLoader::Instance().SupportsDecode(codec_type, false);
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
    h264_prev_poc_msb_ = 0;
    h264_prev_poc_lsb_ = 0;
    hevc_prev_poc_msb_ = 0;
    hevc_prev_poc_lsb_ = 0;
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

  // Bitstream reader over raw NAL payload bytes (after NAL header) that strips
  // 0x000003 emulation-prevention bytes on the fly while tracking exact RBSP
  // bit offsets and skipped emulation-prevention byte counts for VA-API.
  class SliceBitReader {
   public:
    SliceBitReader(const uint8_t* raw_data, size_t raw_size)
        : raw_data_(raw_data), raw_size_(raw_size) {}

    size_t RbspBitsRead() const { return rbsp_bits_read_; }
    size_t EmuPrevBytesSkipped() const { return emu_prev_bytes_; }

    bool ReadBit(bool* out) {
      uint32_t bit = 0;
      if (!ReadBits(1, &bit)) return false;
      if (out) *out = (bit != 0u);
      return true;
    }

    bool ReadBits(size_t count, uint32_t* out) {
      if (count > 32) return false;
      uint32_t val = 0;
      for (size_t i = 0; i < count; ++i) {
        if (bits_left_ == 0) {
          if (!FetchNextByte()) return false;
        }
        val = (val << 1) | ((cur_byte_ >> (bits_left_ - 1)) & 1u);
        --bits_left_;
        ++rbsp_bits_read_;
      }
      if (out) *out = val;
      return true;
    }

    bool SkipBits(size_t count) {
      while (count > 0) {
        const size_t chunk = std::min<size_t>(count, 32u);
        uint32_t ignored = 0;
        if (!ReadBits(chunk, &ignored)) return false;
        count -= chunk;
      }
      return true;
    }

    bool ReadUe(uint32_t* out) {
      size_t zeros = 0;
      bool bit = false;
      while (true) {
        if (!ReadBit(&bit)) return false;
        if (bit) break;
        ++zeros;
        if (zeros > 31) return false;
      }
      uint32_t suffix = 0;
      if (zeros > 0 && !ReadBits(zeros, &suffix)) return false;
      const uint64_t code_num = ((uint64_t{1} << zeros) - 1u) + suffix;
      if (code_num > 0xFFFFFFFFull) return false;
      if (out) *out = static_cast<uint32_t>(code_num);
      return true;
    }

    bool ReadSe(int32_t* out) {
      uint32_t code_num = 0;
      if (!ReadUe(&code_num)) return false;
      const int64_t mag = (static_cast<int64_t>(code_num) + 1) / 2;
      const int64_t val = (code_num & 1u) ? mag : -mag;
      if (val < -2147483648LL || val > 2147483647LL) return false;
      if (out) *out = static_cast<int32_t>(val);
      return true;
    }

    bool ByteAlign() {
      bool align_one = false;
      if (!ReadBit(&align_one) || !align_one) return false;
      while ((rbsp_bits_read_ & 7u) != 0u) {
        bool zero = true;
        if (!ReadBit(&zero) || zero) return false;
      }
      return true;
    }

   private:
    bool FetchNextByte() {
      while (raw_pos_ < raw_size_) {
        const uint8_t b = raw_data_[raw_pos_++];
        if (zero_count_ == 2 && b == 0x03u) {
          ++emu_prev_bytes_;
          zero_count_ = 0;
          continue;
        }
        zero_count_ = (b == 0x00u) ? (zero_count_ < 2 ? zero_count_ + 1 : 2) : 0;
        cur_byte_ = b;
        bits_left_ = 8;
        return true;
      }
      return false;
    }

    const uint8_t* raw_data_ = nullptr;
    size_t raw_size_ = 0;
    size_t raw_pos_ = 0;
    int zero_count_ = 0;
    uint8_t cur_byte_ = 0;
    int bits_left_ = 0;
    size_t rbsp_bits_read_ = 0;
    size_t emu_prev_bytes_ = 0;
  };

  struct H264SpsState {
    bool valid = false;
    uint32_t width = 0;
    uint32_t height = 0;
    uint16_t pic_width_in_mbs_minus1 = 0;
    uint16_t pic_height_in_mbs_minus1 = 0;
    uint8_t chroma_format_idc = 1;
    bool separate_colour_plane_flag = false;
    uint8_t bit_depth_luma_minus8 = 0;
    uint8_t bit_depth_chroma_minus8 = 0;
    uint8_t num_ref_frames = 1;
    uint8_t log2_max_frame_num_minus4 = 0;
    uint8_t pic_order_cnt_type = 0;
    uint8_t log2_max_pic_order_cnt_lsb_minus4 = 0;
    bool delta_pic_order_always_zero_flag = false;
    bool frame_mbs_only_flag = true;
    bool direct_8x8_inference_flag = true;
    bool gaps_in_frame_num_allowed = false;
  };

  struct H264PpsState {
    bool valid = false;
    uint32_t pps_id = 0;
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

  struct H264SliceHeader {
    uint16_t slice_data_bit_offset = 0;
    uint16_t first_mb_in_slice = 0;
    uint8_t slice_type = 0;
    uint32_t pic_parameter_set_id = 0;
    uint8_t colour_plane_id = 0;
    uint32_t frame_num = 0;
    bool field_pic_flag = false;
    bool bottom_field_flag = false;
    uint32_t idr_pic_id = 0;
    uint32_t pic_order_cnt_lsb = 0;
    int32_t delta_pic_order_cnt_bottom = 0;
    int32_t delta_pic_order_cnt[2] = {0, 0};
    uint32_t redundant_pic_cnt = 0;
    uint8_t direct_spatial_mv_pred_flag = 0;
    uint8_t num_ref_idx_l0_active_minus1 = 0;
    uint8_t num_ref_idx_l1_active_minus1 = 0;
    uint8_t cabac_init_idc = 0;
    int8_t slice_qp_delta = 0;
    uint8_t disable_deblocking_filter_idc = 0;
    int8_t slice_alpha_c0_offset_div2 = 0;
    int8_t slice_beta_offset_div2 = 0;
    uint8_t luma_log2_weight_denom = 0;
    uint8_t chroma_log2_weight_denom = 0;
    uint8_t luma_weight_l0_flag = 0;
    int16_t luma_weight_l0[32] = {};
    int16_t luma_offset_l0[32] = {};
    uint8_t chroma_weight_l0_flag = 0;
    int16_t chroma_weight_l0[32][2] = {};
    int16_t chroma_offset_l0[32][2] = {};
    uint8_t luma_weight_l1_flag = 0;
    int16_t luma_weight_l1[32] = {};
    int16_t luma_offset_l1[32] = {};
    uint8_t chroma_weight_l1_flag = 0;
    int16_t chroma_weight_l1[32][2] = {};
    int16_t chroma_offset_l1[32][2] = {};
    uint16_t emu_prev_bytes = 0;
  };

  struct HevcSpsState {
    bool valid = false;
    uint32_t coded_width = 0;
    uint32_t coded_height = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint8_t chroma_format_idc = 1;
    bool separate_colour_plane_flag = false;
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
    uint8_t pcm_sample_bit_depth_luma_minus1 = 0;
    uint8_t pcm_sample_bit_depth_chroma_minus1 = 0;
    uint8_t log2_min_pcm_cb_size_minus3 = 0;
    uint8_t log2_diff_max_min_pcm_cb_size = 0;
    bool pcm_loop_filter_disabled = false;
    bool strong_intra_smoothing_enabled = false;
    bool temporal_mvp_enabled = false;
    bool long_term_ref_pics_present = false;
    uint8_t num_short_term_rps = 0;
    std::array<uint32_t, 64> st_rps_num_delta_pocs{};
    std::array<uint32_t, 64> st_rps_num_used{};
    uint8_t num_long_term_ref_pics_sps = 0;
    std::array<bool, 32> lt_ref_pic_used{};
  };

  struct HevcPpsState {
    bool valid = false;
    uint32_t pps_id = 0;
    uint32_t sps_id = 0;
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
    uint8_t num_tile_columns_minus1 = 0;
    uint8_t num_tile_rows_minus1 = 0;
    std::array<uint16_t, 19> column_width_minus1{};
    std::array<uint16_t, 21> row_height_minus1{};
    bool loop_filter_across_tiles_enabled = true;
    bool loop_filter_across_slices_enabled = true;
    bool deblocking_filter_control_present = false;
    bool deblocking_filter_override_enabled = false;
    bool pps_disable_deblocking_filter = false;
    int8_t pps_beta_offset_div2 = 0;
    int8_t pps_tc_offset_div2 = 0;
    bool lists_modification_present = false;
    uint8_t log2_parallel_merge_level_minus2 = 0;
    bool slice_segment_header_extension_present = false;
  };

  struct HevcSliceHeader {
    uint32_t slice_data_byte_offset = 0;
    uint16_t slice_data_num_emu_prevn_bytes = 0;
    bool first_slice_segment_in_pic_flag = true;
    bool dependent_slice_segment_flag = false;
    uint32_t slice_pic_parameter_set_id = 0;
    uint32_t slice_segment_address = 0;
    uint8_t slice_type = 2;  // 0=B, 1=P, 2=I
    uint8_t colour_plane_id = 0;
    bool has_poc_lsb = false;
    uint32_t slice_pic_order_cnt_lsb = 0;
    uint32_t st_rps_bits = 0;
    bool slice_sao_luma_flag = false;
    bool slice_sao_chroma_flag = false;
    uint8_t num_ref_idx_l0_active_minus1 = 0;
    uint8_t num_ref_idx_l1_active_minus1 = 0;
    bool mvd_l1_zero_flag = false;
    bool cabac_init_flag = false;
    bool slice_temporal_mvp_enabled_flag = false;
    bool collocated_from_l0_flag = true;
    uint8_t collocated_ref_idx = 0xFFu;
    uint8_t five_minus_max_num_merge_cand = 0;
    int8_t slice_qp_delta = 0;
    int8_t slice_cb_qp_offset = 0;
    int8_t slice_cr_qp_offset = 0;
    bool slice_deblocking_filter_disabled_flag = false;
    int8_t slice_beta_offset_div2 = 0;
    int8_t slice_tc_offset_div2 = 0;
    bool slice_loop_filter_across_slices_enabled_flag = true;
    uint16_t num_entry_point_offsets = 0;
    uint8_t luma_log2_weight_denom = 0;
    int8_t delta_chroma_log2_weight_denom = 0;
    int8_t delta_luma_weight_l0[15] = {};
    int8_t luma_offset_l0[15] = {};
    int8_t delta_chroma_weight_l0[15][2] = {};
    int8_t chroma_offset_l0[15][2] = {};
    int8_t delta_luma_weight_l1[15] = {};
    int8_t luma_offset_l1[15] = {};
    int8_t delta_chroma_weight_l1[15][2] = {};
    int8_t chroma_offset_l1[15][2] = {};
  };

  static uint32_t CeilLog2(uint32_t v) {
    if (v <= 1u) return 0u;
    uint32_t bits = 0;
    uint32_t n = v - 1u;
    while (n > 0u) {
      ++bits;
      n >>= 1;
    }
    return bits;
  }

  static bool ParseH264Sps(const uint8_t* nalu, size_t size, H264SpsState* s) {
    if (!nalu || size <= 1 || !s) return false;
    SliceBitReader br(nalu + 1, size - 1);
    uint32_t profile_idc = 0, tmp = 0;
    if (!br.ReadBits(8, &profile_idc) || !br.SkipBits(16) || !br.ReadUe(&tmp)) {
      return false;
    }
    H264SpsState st{};
    if (profile_idc == 100 || profile_idc == 110 || profile_idc == 122 ||
        profile_idc == 244 || profile_idc == 44 || profile_idc == 83 ||
        profile_idc == 86 || profile_idc == 118 || profile_idc == 128) {
      uint32_t chroma = 1, bdl = 0, bdc = 0;
      bool qpprime = false, scaling = false;
      if (!br.ReadUe(&chroma)) return false;
      if (chroma == 3 && !br.ReadBit(&st.separate_colour_plane_flag)) {
        return false;
      }
      if (!br.ReadUe(&bdl) || !br.ReadUe(&bdc) || !br.ReadBit(&qpprime) ||
          !br.ReadBit(&scaling)) {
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
                if (!br.ReadSe(&delta)) return false;
                next = (last + delta + 256) % 256;
              }
              last = (next == 0) ? last : next;
            }
          }
        }
      }
    }
    uint32_t log2_fn = 0, poc_type = 0, log2_poc = 0, max_ref = 1;
    if (!br.ReadUe(&log2_fn) || log2_fn > 12u || !br.ReadUe(&poc_type) ||
        poc_type > 2u) {
      return false;
    }
    if (poc_type == 0) {
      if (!br.ReadUe(&log2_poc) || log2_poc > 12u) return false;
    } else if (poc_type == 1) {
      int32_t stmp = 0;
      uint32_t cycle = 0;
      if (!br.ReadBit(&st.delta_pic_order_always_zero_flag) ||
          !br.ReadSe(&stmp) || !br.ReadSe(&stmp) || !br.ReadUe(&cycle) ||
          cycle > 255u) {
        return false;
      }
      for (uint32_t i = 0; i < cycle; ++i) {
        if (!br.ReadSe(&stmp)) return false;
      }
    }
    bool gaps = false, frame_mbs_only = true, direct_8x8 = true;
    uint32_t w_mbs = 0, h_mbs = 0;
    if (!br.ReadUe(&max_ref) || !br.ReadBit(&gaps) || !br.ReadUe(&w_mbs) ||
        !br.ReadUe(&h_mbs) || !br.ReadBit(&frame_mbs_only)) {
      return false;
    }
    if (!frame_mbs_only && !br.SkipBits(1)) return false;
    if (!br.ReadBit(&direct_8x8)) return false;

    uint32_t crop_l = 0, crop_r = 0, crop_t = 0, crop_b = 0;
    bool cropping = false;
    if (!br.ReadBit(&cropping)) return false;
    if (cropping) {
      if (!br.ReadUe(&crop_l) || !br.ReadUe(&crop_r) || !br.ReadUe(&crop_t) ||
          !br.ReadUe(&crop_b)) {
        return false;
      }
    }
    const uint32_t coded_w = (w_mbs + 1u) * 16u;
    const uint32_t coded_h =
        (2u - (frame_mbs_only ? 1u : 0u)) * (h_mbs + 1u) * 16u;
    const uint32_t chroma_array_type =
        st.separate_colour_plane_flag ? 0u : st.chroma_format_idc;
    const uint32_t crop_ux =
        (chroma_array_type == 1u || chroma_array_type == 2u) ? 2u : 1u;
    const uint32_t crop_uy =
        (chroma_array_type == 1u ? 2u : 1u) * (2u - (frame_mbs_only ? 1u : 0u));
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
    SliceBitReader br(nalu + 1, size - 1);
    uint32_t pps_id = 0, sps_id = 0, sg_minus1 = 0, l0 = 0, l1 = 0, bipred = 0;
    int32_t init_qp = 0, init_qs = 0, chroma_off = 0;
    H264PpsState st{};
    if (!br.ReadUe(&pps_id) || !br.ReadUe(&sps_id) ||
        !br.ReadBit(&st.entropy_coding_mode_flag) ||
        !br.ReadBit(&st.pic_order_present_flag) || !br.ReadUe(&sg_minus1) ||
        sg_minus1 != 0 || !br.ReadUe(&l0) || !br.ReadUe(&l1) ||
        !br.ReadBit(&st.weighted_pred_flag) || !br.ReadBits(2, &bipred) ||
        !br.ReadSe(&init_qp) || !br.ReadSe(&init_qs) ||
        !br.ReadSe(&chroma_off) ||
        !br.ReadBit(&st.deblocking_filter_control_present_flag) ||
        !br.ReadBit(&st.constrained_intra_pred_flag) ||
        !br.ReadBit(&st.redundant_pic_cnt_present_flag)) {
      return false;
    }
    st.pps_id = pps_id;
    st.weighted_bipred_idc = static_cast<uint8_t>(bipred);
    st.num_ref_idx_l0_default_active_minus1 =
        static_cast<uint8_t>(std::min<uint32_t>(l0, 31u));
    st.num_ref_idx_l1_default_active_minus1 =
        static_cast<uint8_t>(std::min<uint32_t>(l1, 31u));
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
        if (br.ReadSe(&second_off)) {
          st.second_chroma_qp_index_offset = static_cast<int8_t>(second_off);
        }
      }
    }
    st.valid = true;
    *p = st;
    return true;
  }

  static bool ParseH264SliceHeader(const uint8_t* nalu, size_t size,
                                   const H264SpsState& sps,
                                   const H264PpsState& pps,
                                   H264SliceHeader* out) {
    if (!nalu || size <= 1 || !sps.valid || !pps.valid || !out) return false;
    const uint8_t nal_ref_idc = (nalu[0] >> 5) & 0x03u;
    const uint8_t nal_type = nalu[0] & 0x1Fu;
    const bool is_idr = (nal_type == 5u);

    SliceBitReader br(nalu + 1, size - 1);
    H264SliceHeader sh{};
    uint32_t first_mb = 0, slice_type_raw = 0, pps_id = 0, frame_num = 0;
    if (!br.ReadUe(&first_mb) || !br.ReadUe(&slice_type_raw) ||
        slice_type_raw > 9u || !br.ReadUe(&pps_id)) {
      return false;
    }
    const uint8_t stype = static_cast<uint8_t>(slice_type_raw % 5u);
    const bool is_p = (stype == 0u || stype == 3u);
    const bool is_b = (stype == 1u);
    const bool is_i = (stype == 2u || stype == 4u);
    const bool is_sp_or_si = (stype == 3u || stype == 4u);

    sh.first_mb_in_slice = static_cast<uint16_t>(first_mb);
    sh.slice_type = stype;
    sh.pic_parameter_set_id = pps_id;

    if (sps.separate_colour_plane_flag) {
      uint32_t cp = 0;
      if (!br.ReadBits(2, &cp)) return false;
      sh.colour_plane_id = static_cast<uint8_t>(cp);
    }
    if (!br.ReadBits(sps.log2_max_frame_num_minus4 + 4u, &frame_num)) {
      return false;
    }
    sh.frame_num = frame_num;

    if (!sps.frame_mbs_only_flag) {
      if (!br.ReadBit(&sh.field_pic_flag)) return false;
      if (sh.field_pic_flag && !br.ReadBit(&sh.bottom_field_flag)) return false;
    }
    if (is_idr) {
      if (!br.ReadUe(&sh.idr_pic_id)) return false;
    }
    if (sps.pic_order_cnt_type == 0u) {
      if (!br.ReadBits(sps.log2_max_pic_order_cnt_lsb_minus4 + 4u,
                       &sh.pic_order_cnt_lsb)) {
        return false;
      }
      if (pps.pic_order_present_flag && !sh.field_pic_flag) {
        if (!br.ReadSe(&sh.delta_pic_order_cnt_bottom)) return false;
      }
    } else if (sps.pic_order_cnt_type == 1u &&
               !sps.delta_pic_order_always_zero_flag) {
      if (!br.ReadSe(&sh.delta_pic_order_cnt[0])) return false;
      if (pps.pic_order_present_flag && !sh.field_pic_flag) {
        if (!br.ReadSe(&sh.delta_pic_order_cnt[1])) return false;
      }
    }
    if (pps.redundant_pic_cnt_present_flag) {
      if (!br.ReadUe(&sh.redundant_pic_cnt)) return false;
    }
    if (is_b) {
      bool direct_spatial = false;
      if (!br.ReadBit(&direct_spatial)) return false;
      sh.direct_spatial_mv_pred_flag = direct_spatial ? 1u : 0u;
    }

    sh.num_ref_idx_l0_active_minus1 = pps.num_ref_idx_l0_default_active_minus1;
    sh.num_ref_idx_l1_active_minus1 = pps.num_ref_idx_l1_default_active_minus1;
    if (is_p || is_b) {
      bool override_flag = false;
      if (!br.ReadBit(&override_flag)) return false;
      if (override_flag) {
        uint32_t l0 = 0;
        if (!br.ReadUe(&l0) || l0 > 31u) return false;
        sh.num_ref_idx_l0_active_minus1 = static_cast<uint8_t>(l0);
        if (is_b) {
          uint32_t l1 = 0;
          if (!br.ReadUe(&l1) || l1 > 31u) return false;
          sh.num_ref_idx_l1_active_minus1 = static_cast<uint8_t>(l1);
        }
      }
    }

    // ref_pic_list_modification() (H.264 7.3.3.1).
    auto skip_rplm = [&br]() -> bool {
      bool mod_flag = false;
      if (!br.ReadBit(&mod_flag)) return false;
      if (!mod_flag) return true;
      for (int iter = 0; iter < 64; ++iter) {
        uint32_t idc = 0;
        if (!br.ReadUe(&idc)) return false;
        if (idc == 3u) return true;
        if (idc <= 2u) {
          uint32_t val = 0;
          if (!br.ReadUe(&val)) return false;
        } else {
          return false;
        }
      }
      return false;
    };
    if (!is_i && !skip_rplm()) return false;
    if (is_b && !skip_rplm()) return false;

    // pred_weight_table() (H.264 7.3.3.2).
    if ((pps.weighted_pred_flag && is_p) ||
        (pps.weighted_bipred_idc == 1u && is_b)) {
      uint32_t luma_denom = 0, chroma_denom = 0;
      const uint32_t chroma_array_type =
          sps.separate_colour_plane_flag ? 0u : sps.chroma_format_idc;
      if (!br.ReadUe(&luma_denom) || luma_denom > 7u) return false;
      sh.luma_log2_weight_denom = static_cast<uint8_t>(luma_denom);
      if (chroma_array_type != 0u) {
        if (!br.ReadUe(&chroma_denom) || chroma_denom > 7u) return false;
        sh.chroma_log2_weight_denom = static_cast<uint8_t>(chroma_denom);
      }
      const int16_t def_luma = static_cast<int16_t>(1 << luma_denom);
      const int16_t def_chroma = static_cast<int16_t>(1 << chroma_denom);
      for (uint32_t i = 0; i <= sh.num_ref_idx_l0_active_minus1; ++i) {
        sh.luma_weight_l0[i] = def_luma;
        sh.chroma_weight_l0[i][0] = def_chroma;
        sh.chroma_weight_l0[i][1] = def_chroma;
        bool lw = false;
        if (!br.ReadBit(&lw)) return false;
        if (lw) {
          int32_t w = 0, o = 0;
          if (!br.ReadSe(&w) || !br.ReadSe(&o)) return false;
          sh.luma_weight_l0_flag = 1u;
          sh.luma_weight_l0[i] = static_cast<int16_t>(w);
          sh.luma_offset_l0[i] = static_cast<int16_t>(o);
        }
        if (chroma_array_type != 0u) {
          bool cw = false;
          if (!br.ReadBit(&cw)) return false;
          if (cw) {
            sh.chroma_weight_l0_flag = 1u;
            for (int j = 0; j < 2; ++j) {
              int32_t w = 0, o = 0;
              if (!br.ReadSe(&w) || !br.ReadSe(&o)) return false;
              sh.chroma_weight_l0[i][j] = static_cast<int16_t>(w);
              sh.chroma_offset_l0[i][j] = static_cast<int16_t>(o);
            }
          }
        }
      }
      if (is_b) {
        for (uint32_t i = 0; i <= sh.num_ref_idx_l1_active_minus1; ++i) {
          sh.luma_weight_l1[i] = def_luma;
          sh.chroma_weight_l1[i][0] = def_chroma;
          sh.chroma_weight_l1[i][1] = def_chroma;
          bool lw = false;
          if (!br.ReadBit(&lw)) return false;
          if (lw) {
            int32_t w = 0, o = 0;
            if (!br.ReadSe(&w) || !br.ReadSe(&o)) return false;
            sh.luma_weight_l1_flag = 1u;
            sh.luma_weight_l1[i] = static_cast<int16_t>(w);
            sh.luma_offset_l1[i] = static_cast<int16_t>(o);
          }
          if (chroma_array_type != 0u) {
            bool cw = false;
            if (!br.ReadBit(&cw)) return false;
            if (cw) {
              sh.chroma_weight_l1_flag = 1u;
              for (int j = 0; j < 2; ++j) {
                int32_t w = 0, o = 0;
                if (!br.ReadSe(&w) || !br.ReadSe(&o)) return false;
                sh.chroma_weight_l1[i][j] = static_cast<int16_t>(w);
                sh.chroma_offset_l1[i][j] = static_cast<int16_t>(o);
              }
            }
          }
        }
      }
    }

    // dec_ref_pic_marking() (H.264 7.3.3.3).
    if (nal_ref_idc != 0u) {
      if (is_idr) {
        if (!br.SkipBits(2)) return false;
      } else {
        bool adaptive = false;
        if (!br.ReadBit(&adaptive)) return false;
        if (adaptive) {
          bool done = false;
          for (int iter = 0; iter < 64; ++iter) {
            uint32_t mmco = 0;
            if (!br.ReadUe(&mmco)) return false;
            if (mmco == 0u) {
              done = true;
              break;
            }
            uint32_t tmp = 0;
            if (mmco == 1u || mmco == 3u) {
              if (!br.ReadUe(&tmp)) return false;
            }
            if (mmco == 2u) {
              if (!br.ReadUe(&tmp)) return false;
            }
            if (mmco == 3u || mmco == 6u) {
              if (!br.ReadUe(&tmp)) return false;
            }
            if (mmco == 4u) {
              if (!br.ReadUe(&tmp)) return false;
            }
            if (mmco > 6u) return false;
          }
          if (!done) return false;
        }
      }
    }

    if (pps.entropy_coding_mode_flag && !is_i) {
      uint32_t cabac_idc = 0;
      if (!br.ReadUe(&cabac_idc) || cabac_idc > 2u) return false;
      sh.cabac_init_idc = static_cast<uint8_t>(cabac_idc);
    }

    int32_t qp_delta = 0;
    if (!br.ReadSe(&qp_delta) || qp_delta < -51 || qp_delta > 51) return false;
    sh.slice_qp_delta = static_cast<int8_t>(qp_delta);

    if (is_sp_or_si) {
      if (stype == 3u && !br.SkipBits(1)) return false;
      int32_t qs_delta = 0;
      if (!br.ReadSe(&qs_delta)) return false;
    }

    if (pps.deblocking_filter_control_present_flag) {
      uint32_t deblock_idc = 0;
      if (!br.ReadUe(&deblock_idc) || deblock_idc > 2u) return false;
      sh.disable_deblocking_filter_idc = static_cast<uint8_t>(deblock_idc);
      if (deblock_idc != 1u) {
        int32_t alpha = 0, beta = 0;
        if (!br.ReadSe(&alpha) || !br.ReadSe(&beta)) return false;
        sh.slice_alpha_c0_offset_div2 = static_cast<int8_t>(alpha);
        sh.slice_beta_offset_div2 = static_cast<int8_t>(beta);
      }
    }

    const size_t total_bits = 8u + br.RbspBitsRead();
    if (total_bits > 0xFFFFu) return false;
    sh.slice_data_bit_offset = static_cast<uint16_t>(total_bits);
    sh.emu_prev_bytes = static_cast<uint16_t>(br.EmuPrevBytesSkipped());
    *out = sh;
    return true;
  }

  static bool SkipHevcScalingList(SliceBitReader& br) {
    for (unsigned size_id = 0; size_id < 4u; ++size_id) {
      const unsigned step = (size_id == 3u) ? 3u : 1u;
      for (unsigned matrix_id = 0; matrix_id < 6u; matrix_id += step) {
        bool pred_mode = false;
        if (!br.ReadBit(&pred_mode)) return false;
        if (!pred_mode) {
          uint32_t delta = 0;
          if (!br.ReadUe(&delta)) return false;
        } else {
          const unsigned raw_count = 1u << (4u + (size_id << 1u));
          const unsigned coef_num = raw_count < 64u ? raw_count : 64u;
          if (size_id > 1u) {
            int32_t dc = 0;
            if (!br.ReadSe(&dc)) return false;
          }
          for (unsigned k = 0; k < coef_num; ++k) {
            int32_t delta_coef = 0;
            if (!br.ReadSe(&delta_coef)) return false;
          }
        }
      }
    }
    return true;
  }

  static bool ParseHevcStRps(SliceBitReader& br, uint32_t st_rps_idx,
                             uint32_t num_short_term_rps,
                             const std::array<uint32_t, 64>& prev_delta_pocs,
                             uint32_t* out_num_delta_pocs,
                             uint32_t* out_num_used) {
    bool inter_pred = false;
    if (st_rps_idx != 0u && !br.ReadBit(&inter_pred)) return false;
    if (inter_pred) {
      uint32_t delta_idx_minus1 = 0;
      if (st_rps_idx == num_short_term_rps) {
        if (!br.ReadUe(&delta_idx_minus1) ||
            delta_idx_minus1 + 1u > st_rps_idx) {
          return false;
        }
      }
      const uint32_t ref_idx = st_rps_idx - (delta_idx_minus1 + 1u);
      if (ref_idx >= 64u) return false;
      bool sign = false;
      uint32_t abs_delta_minus1 = 0;
      if (!br.ReadBit(&sign) || !br.ReadUe(&abs_delta_minus1)) return false;
      const uint32_t ref_pocs = prev_delta_pocs[ref_idx];
      uint32_t total = 0, used_cnt = 0;
      for (uint32_t j = 0; j <= ref_pocs; ++j) {
        bool used = false;
        if (!br.ReadBit(&used)) return false;
        bool use_delta = true;
        if (!used && !br.ReadBit(&use_delta)) return false;
        if (used) ++used_cnt;
        if (used || use_delta) ++total;
      }
      *out_num_delta_pocs = total;
      *out_num_used = used_cnt;
      return true;
    }

    uint32_t num_neg = 0, num_pos = 0;
    if (!br.ReadUe(&num_neg) || !br.ReadUe(&num_pos) || num_neg > 64u ||
        num_pos > 64u) {
      return false;
    }
    uint32_t used_cnt = 0;
    for (uint32_t i = 0; i < num_neg; ++i) {
      uint32_t delta = 0;
      bool used = false;
      if (!br.ReadUe(&delta) || !br.ReadBit(&used)) return false;
      if (used) ++used_cnt;
    }
    for (uint32_t i = 0; i < num_pos; ++i) {
      uint32_t delta = 0;
      bool used = false;
      if (!br.ReadUe(&delta) || !br.ReadBit(&used)) return false;
      if (used) ++used_cnt;
    }
    *out_num_delta_pocs = num_neg + num_pos;
    *out_num_used = used_cnt;
    return true;
  }

  static bool ParseHevcSps(const uint8_t* nalu, size_t size, HevcSpsState* s) {
    if (!nalu || size <= 2 || !s) return false;
    const uint8_t nal_type = (nalu[0] >> 1) & 0x3Fu;
    if (nal_type != 33u) return false;

    SliceBitReader br(nalu + 2, size - 2);
    uint32_t vps_id = 0, max_sub_layers_minus1 = 0, sps_id = 0, chroma = 0;
    bool temporal_nesting = false;
    if (!br.ReadBits(4, &vps_id) || !br.ReadBits(3, &max_sub_layers_minus1) ||
        max_sub_layers_minus1 > 6u || !br.ReadBit(&temporal_nesting)) {
      return false;
    }
    // profile_tier_level(1, max_sub_layers_minus1) (H.265 7.3.3).
    if (!br.SkipBits(88 + 8)) return false;
    uint32_t sub_flags[6]{};
    for (uint32_t i = 0; i < max_sub_layers_minus1; ++i) {
      if (!br.ReadBits(2, &sub_flags[i])) return false;
    }
    if (max_sub_layers_minus1 > 0u &&
        !br.SkipBits((8u - max_sub_layers_minus1) * 2u)) {
      return false;
    }
    for (uint32_t i = 0; i < max_sub_layers_minus1; ++i) {
      if ((sub_flags[i] & 2u) && !br.SkipBits(88)) return false;
      if ((sub_flags[i] & 1u) && !br.SkipBits(8)) return false;
    }

    HevcSpsState st{};
    if (!br.ReadUe(&sps_id) || sps_id > 15u || !br.ReadUe(&chroma) ||
        chroma > 3u) {
      return false;
    }
    st.chroma_format_idc = static_cast<uint8_t>(chroma);
    if (chroma == 3u && !br.ReadBit(&st.separate_colour_plane_flag)) {
      return false;
    }

    uint32_t coded_w = 0, coded_h = 0;
    if (!br.ReadUe(&coded_w) || !br.ReadUe(&coded_h) || coded_w == 0u ||
        coded_h == 0u) {
      return false;
    }
    st.coded_width = coded_w;
    st.coded_height = coded_h;

    uint32_t crop_l = 0, crop_r = 0, crop_t = 0, crop_b = 0;
    bool conf_win = false;
    if (!br.ReadBit(&conf_win)) return false;
    if (conf_win) {
      if (!br.ReadUe(&crop_l) || !br.ReadUe(&crop_r) || !br.ReadUe(&crop_t) ||
          !br.ReadUe(&crop_b)) {
        return false;
      }
    }
    const uint32_t sub_w = (chroma == 1u || chroma == 2u) ? 2u : 1u;
    const uint32_t sub_h = (chroma == 1u) ? 2u : 1u;
    if (coded_w <= (crop_l + crop_r) * sub_w ||
        coded_h <= (crop_t + crop_b) * sub_h) {
      return false;
    }
    st.width = coded_w - (crop_l + crop_r) * sub_w;
    st.height = coded_h - (crop_t + crop_b) * sub_h;

    uint32_t bdl = 0, bdc = 0, log2_poc = 0;
    bool sub_ordering = false;
    if (!br.ReadUe(&bdl) || !br.ReadUe(&bdc) || bdl > 8u || bdc > 8u ||
        !br.ReadUe(&log2_poc) || log2_poc > 12u || !br.ReadBit(&sub_ordering)) {
      return false;
    }
    st.bit_depth_luma_minus8 = static_cast<uint8_t>(bdl);
    st.bit_depth_chroma_minus8 = static_cast<uint8_t>(bdc);
    st.log2_max_poc_lsb_minus4 = static_cast<uint8_t>(log2_poc);

    for (uint32_t i = sub_ordering ? 0u : max_sub_layers_minus1;
         i <= max_sub_layers_minus1; ++i) {
      uint32_t max_buf = 0, max_reord = 0, max_lat = 0;
      if (!br.ReadUe(&max_buf) || !br.ReadUe(&max_reord) ||
          !br.ReadUe(&max_lat)) {
        return false;
      }
      if (i == max_sub_layers_minus1) {
        st.max_dec_pic_buffering_minus1 =
            static_cast<uint8_t>(std::min<uint32_t>(max_buf, 15u));
      }
    }

    uint32_t min_cb = 0, diff_cb = 0, min_tb = 0, diff_tb = 0;
    uint32_t depth_inter = 0, depth_intra = 0;
    if (!br.ReadUe(&min_cb) || !br.ReadUe(&diff_cb) || !br.ReadUe(&min_tb) ||
        !br.ReadUe(&diff_tb) || !br.ReadUe(&depth_inter) ||
        !br.ReadUe(&depth_intra)) {
      return false;
    }
    st.log2_min_luma_cb_size_minus3 = static_cast<uint8_t>(min_cb);
    st.log2_diff_max_min_luma_cb_size = static_cast<uint8_t>(diff_cb);
    st.log2_min_tb_size_minus2 = static_cast<uint8_t>(min_tb);
    st.log2_diff_max_min_tb_size = static_cast<uint8_t>(diff_tb);
    st.max_transform_hierarchy_depth_inter = static_cast<uint8_t>(depth_inter);
    st.max_transform_hierarchy_depth_intra = static_cast<uint8_t>(depth_intra);

    if (!br.ReadBit(&st.scaling_list_enabled)) return false;
    if (st.scaling_list_enabled) {
      bool present = false;
      if (!br.ReadBit(&present)) return false;
      if (present && !SkipHevcScalingList(br)) return false;
    }
    if (!br.ReadBit(&st.amp_enabled) || !br.ReadBit(&st.sao_enabled) ||
        !br.ReadBit(&st.pcm_enabled)) {
      return false;
    }
    if (st.pcm_enabled) {
      uint32_t pcm_l = 0, pcm_c = 0, pcm_min = 0, pcm_diff = 0;
      if (!br.ReadBits(4, &pcm_l) || !br.ReadBits(4, &pcm_c) ||
          !br.ReadUe(&pcm_min) || !br.ReadUe(&pcm_diff) ||
          !br.ReadBit(&st.pcm_loop_filter_disabled)) {
        return false;
      }
      st.pcm_sample_bit_depth_luma_minus1 = static_cast<uint8_t>(pcm_l);
      st.pcm_sample_bit_depth_chroma_minus1 = static_cast<uint8_t>(pcm_c);
      st.log2_min_pcm_cb_size_minus3 = static_cast<uint8_t>(pcm_min);
      st.log2_diff_max_min_pcm_cb_size = static_cast<uint8_t>(pcm_diff);
    }

    uint32_t num_st_rps = 0;
    if (!br.ReadUe(&num_st_rps) || num_st_rps > 64u) return false;
    st.num_short_term_rps = static_cast<uint8_t>(num_st_rps);
    for (uint32_t i = 0; i < num_st_rps; ++i) {
      if (!ParseHevcStRps(br, i, num_st_rps, st.st_rps_num_delta_pocs,
                          &st.st_rps_num_delta_pocs[i],
                          &st.st_rps_num_used[i])) {
        return false;
      }
    }

    if (!br.ReadBit(&st.long_term_ref_pics_present)) return false;
    if (st.long_term_ref_pics_present) {
      uint32_t num_lt = 0;
      if (!br.ReadUe(&num_lt) || num_lt > 32u) return false;
      st.num_long_term_ref_pics_sps = static_cast<uint8_t>(num_lt);
      const size_t poc_bits = static_cast<size_t>(st.log2_max_poc_lsb_minus4) + 4u;
      for (uint32_t i = 0; i < num_lt; ++i) {
        bool used = false;
        if (!br.SkipBits(poc_bits) || !br.ReadBit(&used)) return false;
        st.lt_ref_pic_used[i] = used;
      }
    }
    if (!br.ReadBit(&st.temporal_mvp_enabled) ||
        !br.ReadBit(&st.strong_intra_smoothing_enabled)) {
      return false;
    }

    st.valid = true;
    *s = st;
    return true;
  }

  static bool ParseHevcPps(const uint8_t* nalu, size_t size, HevcPpsState* p) {
    if (!nalu || size <= 2 || !p) return false;
    SliceBitReader br(nalu + 2, size - 2);
    uint32_t pps_id = 0, sps_id = 0, extra_bits = 0, l0 = 0, l1 = 0;
    int32_t init_qp = 0, cb_off = 0, cr_off = 0;
    HevcPpsState st{};
    if (!br.ReadUe(&pps_id) || !br.ReadUe(&sps_id) ||
        !br.ReadBit(&st.dependent_slice_segments_enabled) ||
        !br.ReadBit(&st.output_flag_present) || !br.ReadBits(3, &extra_bits) ||
        !br.ReadBit(&st.sign_data_hiding_enabled) ||
        !br.ReadBit(&st.cabac_init_present) || !br.ReadUe(&l0) ||
        !br.ReadUe(&l1) || !br.ReadSe(&init_qp) ||
        !br.ReadBit(&st.constrained_intra_pred) ||
        !br.ReadBit(&st.transform_skip_enabled) ||
        !br.ReadBit(&st.cu_qp_delta_enabled)) {
      return false;
    }
    if (st.cu_qp_delta_enabled) {
      uint32_t d = 0;
      if (!br.ReadUe(&d)) return false;
      st.diff_cu_qp_delta_depth = static_cast<uint8_t>(d);
    }
    if (!br.ReadSe(&cb_off) || !br.ReadSe(&cr_off) ||
        !br.ReadBit(&st.pps_slice_chroma_qp_offsets_present) ||
        !br.ReadBit(&st.weighted_pred) || !br.ReadBit(&st.weighted_bipred) ||
        !br.ReadBit(&st.transquant_bypass_enabled) ||
        !br.ReadBit(&st.tiles_enabled) ||
        !br.ReadBit(&st.entropy_coding_sync_enabled)) {
      return false;
    }
    if (st.tiles_enabled) {
      uint32_t num_cols = 0, num_rows = 0;
      bool uniform = false;
      if (!br.ReadUe(&num_cols) || !br.ReadUe(&num_rows) ||
          num_cols > 19u || num_rows > 21u || !br.ReadBit(&uniform)) {
        return false;
      }
      st.num_tile_columns_minus1 = static_cast<uint8_t>(num_cols);
      st.num_tile_rows_minus1 = static_cast<uint8_t>(num_rows);
      if (!uniform) {
        for (uint32_t i = 0; i < num_cols; ++i) {
          uint32_t cw = 0;
          if (!br.ReadUe(&cw)) return false;
          if (i < st.column_width_minus1.size()) {
            st.column_width_minus1[i] = static_cast<uint16_t>(cw);
          }
        }
        for (uint32_t i = 0; i < num_rows; ++i) {
          uint32_t rh = 0;
          if (!br.ReadUe(&rh)) return false;
          if (i < st.row_height_minus1.size()) {
            st.row_height_minus1[i] = static_cast<uint16_t>(rh);
          }
        }
      }
      if (!br.ReadBit(&st.loop_filter_across_tiles_enabled)) return false;
    }
    if (!br.ReadBit(&st.loop_filter_across_slices_enabled) ||
        !br.ReadBit(&st.deblocking_filter_control_present)) {
      return false;
    }
    if (st.deblocking_filter_control_present) {
      if (!br.ReadBit(&st.deblocking_filter_override_enabled) ||
          !br.ReadBit(&st.pps_disable_deblocking_filter)) {
        return false;
      }
      if (!st.pps_disable_deblocking_filter) {
        int32_t beta = 0, tc = 0;
        if (!br.ReadSe(&beta) || !br.ReadSe(&tc)) return false;
        st.pps_beta_offset_div2 = static_cast<int8_t>(beta);
        st.pps_tc_offset_div2 = static_cast<int8_t>(tc);
      }
    }
    bool scaling_present = false;
    if (!br.ReadBit(&scaling_present)) return false;
    if (scaling_present && !SkipHevcScalingList(br)) return false;
    uint32_t log2_merge = 0;
    if (!br.ReadBit(&st.lists_modification_present) ||
        !br.ReadUe(&log2_merge) ||
        !br.ReadBit(&st.slice_segment_header_extension_present)) {
      return false;
    }
    st.pps_id = pps_id;
    st.sps_id = sps_id;
    st.num_extra_slice_header_bits = static_cast<uint8_t>(extra_bits);
    st.num_ref_idx_l0_default_active_minus1 =
        static_cast<uint8_t>(std::min<uint32_t>(l0, 14u));
    st.num_ref_idx_l1_default_active_minus1 =
        static_cast<uint8_t>(std::min<uint32_t>(l1, 14u));
    st.init_qp_minus26 = static_cast<int8_t>(init_qp);
    st.pps_cb_qp_offset = static_cast<int8_t>(cb_off);
    st.pps_cr_qp_offset = static_cast<int8_t>(cr_off);
    st.log2_parallel_merge_level_minus2 = static_cast<uint8_t>(log2_merge);
    st.valid = true;
    *p = st;
    return true;
  }

  static bool ParseHevcSliceHeader(const uint8_t* nalu, size_t size,
                                   const HevcSpsState& sps,
                                   const HevcPpsState& pps,
                                   HevcSliceHeader* out,
                                   const HevcSliceHeader* prev_independent = nullptr) {
    if (!nalu || size <= 2 || !sps.valid || !pps.valid || !out) return false;
    const uint8_t nal_type = (nalu[0] >> 1) & 0x3Fu;
    const bool is_idr = (nal_type == 19u || nal_type == 20u);
    const bool is_irap = (nal_type >= 16u && nal_type <= 23u);

    SliceBitReader br(nalu + 2, size - 2);
    HevcSliceHeader sh{};
    if (!br.ReadBit(&sh.first_slice_segment_in_pic_flag)) return false;
    if (is_irap) {
      bool no_out = false;
      if (!br.ReadBit(&no_out)) return false;
    }
    if (!br.ReadUe(&sh.slice_pic_parameter_set_id)) return false;

    const uint32_t ctb_log2 =
        static_cast<uint32_t>(sps.log2_min_luma_cb_size_minus3) + 3u +
        static_cast<uint32_t>(sps.log2_diff_max_min_luma_cb_size);
    if (ctb_log2 < 3u || ctb_log2 > 6u) return false;
    const uint32_t ctb_size = 1u << ctb_log2;
    const uint32_t pic_ctbs =
        ((sps.coded_width + ctb_size - 1u) / ctb_size) *
        ((sps.coded_height + ctb_size - 1u) / ctb_size);

    if (!sh.first_slice_segment_in_pic_flag) {
      if (pps.dependent_slice_segments_enabled &&
          !br.ReadBit(&sh.dependent_slice_segment_flag)) {
        return false;
      }
      const uint32_t addr_bits = CeilLog2(pic_ctbs);
      if (addr_bits > 0u && !br.ReadBits(addr_bits, &sh.slice_segment_address)) {
        return false;
      }
    }

    if (sh.dependent_slice_segment_flag) {
      if (!prev_independent) return false;
      const bool first_flag = sh.first_slice_segment_in_pic_flag;
      const uint32_t pps_id = sh.slice_pic_parameter_set_id;
      const uint32_t seg_addr = sh.slice_segment_address;
      sh = *prev_independent;
      sh.first_slice_segment_in_pic_flag = first_flag;
      sh.dependent_slice_segment_flag = true;
      sh.slice_pic_parameter_set_id = pps_id;
      sh.slice_segment_address = seg_addr;
      sh.num_entry_point_offsets = 0;
    } else {
      if (pps.num_extra_slice_header_bits > 0u &&
          !br.SkipBits(pps.num_extra_slice_header_bits)) {
        return false;
      }
      uint32_t slice_type = 0;
      if (!br.ReadUe(&slice_type) || slice_type > 2u) return false;
      sh.slice_type = static_cast<uint8_t>(slice_type);
      if (pps.output_flag_present && !br.SkipBits(1)) return false;
      if (sps.separate_colour_plane_flag) {
        uint32_t cp = 0;
        if (!br.ReadBits(2, &cp)) return false;
        sh.colour_plane_id = static_cast<uint8_t>(cp);
      }

      uint32_t num_pic_total_curr = 0;
      if (!is_idr) {
        const size_t poc_bits =
            static_cast<size_t>(sps.log2_max_poc_lsb_minus4) + 4u;
        if (!br.ReadBits(poc_bits, &sh.slice_pic_order_cnt_lsb)) return false;
        sh.has_poc_lsb = true;

        const size_t st_rps_start = br.RbspBitsRead();
        bool st_rps_sps_flag = false;
        if (!br.ReadBit(&st_rps_sps_flag)) return false;
        if (!st_rps_sps_flag) {
          uint32_t inline_pocs = 0, inline_used = 0;
          if (!ParseHevcStRps(br, sps.num_short_term_rps,
                              sps.num_short_term_rps, sps.st_rps_num_delta_pocs,
                              &inline_pocs, &inline_used)) {
            return false;
          }
          num_pic_total_curr += inline_used;
        } else if (sps.num_short_term_rps > 1u) {
          uint32_t rps_idx = 0;
          if (!br.ReadBits(CeilLog2(sps.num_short_term_rps), &rps_idx) ||
              rps_idx >= sps.num_short_term_rps) {
            return false;
          }
          num_pic_total_curr += sps.st_rps_num_used[rps_idx];
        } else if (sps.num_short_term_rps == 1u) {
          num_pic_total_curr += sps.st_rps_num_used[0];
        }
        sh.st_rps_bits =
            static_cast<uint32_t>(br.RbspBitsRead() - st_rps_start);

        if (sps.long_term_ref_pics_present) {
          uint32_t num_lt_sps = 0, num_lt_pics = 0;
          if (sps.num_long_term_ref_pics_sps > 0u &&
              !br.ReadUe(&num_lt_sps)) {
            return false;
          }
          if (!br.ReadUe(&num_lt_pics) || num_lt_sps + num_lt_pics > 32u) {
            return false;
          }
          for (uint32_t i = 0; i < num_lt_sps + num_lt_pics; ++i) {
            if (i < num_lt_sps) {
              uint32_t lt_idx = 0;
              if (sps.num_long_term_ref_pics_sps > 1u &&
                  !br.ReadBits(CeilLog2(sps.num_long_term_ref_pics_sps),
                               &lt_idx)) {
                return false;
              }
              if (lt_idx < sps.lt_ref_pic_used.size() &&
                  sps.lt_ref_pic_used[lt_idx]) {
                ++num_pic_total_curr;
              }
            } else {
              bool used_lt = false;
              if (!br.SkipBits(poc_bits) || !br.ReadBit(&used_lt)) return false;
              if (used_lt) ++num_pic_total_curr;
            }
            bool delta_msb = false;
            if (!br.ReadBit(&delta_msb)) return false;
            if (delta_msb) {
              uint32_t cycle = 0;
              if (!br.ReadUe(&cycle)) return false;
            }
          }
        }
        if (sps.temporal_mvp_enabled &&
            !br.ReadBit(&sh.slice_temporal_mvp_enabled_flag)) {
          return false;
        }
      }

      const uint32_t chroma_array_type =
          sps.separate_colour_plane_flag ? 0u : sps.chroma_format_idc;
      if (sps.sao_enabled) {
        if (!br.ReadBit(&sh.slice_sao_luma_flag)) return false;
        if (chroma_array_type != 0u && !br.ReadBit(&sh.slice_sao_chroma_flag)) {
          return false;
        }
      }

      sh.num_ref_idx_l0_active_minus1 = pps.num_ref_idx_l0_default_active_minus1;
      sh.num_ref_idx_l1_active_minus1 = pps.num_ref_idx_l1_default_active_minus1;
      if (sh.slice_type == 1u || sh.slice_type == 0u) {
        bool override_ref = false;
        if (!br.ReadBit(&override_ref)) return false;
        if (override_ref) {
          uint32_t l0 = 0;
          if (!br.ReadUe(&l0) || l0 > 14u) return false;
          sh.num_ref_idx_l0_active_minus1 = static_cast<uint8_t>(l0);
          if (sh.slice_type == 0u) {
            uint32_t l1 = 0;
            if (!br.ReadUe(&l1) || l1 > 14u) return false;
            sh.num_ref_idx_l1_active_minus1 = static_cast<uint8_t>(l1);
          }
        }
        if (pps.lists_modification_present && num_pic_total_curr > 1u) {
          const uint32_t list_bits = CeilLog2(num_pic_total_curr);
          bool mod_l0 = false;
          if (!br.ReadBit(&mod_l0)) return false;
          if (mod_l0 &&
              !br.SkipBits(static_cast<size_t>(sh.num_ref_idx_l0_active_minus1 +
                                               1u) *
                           list_bits)) {
            return false;
          }
          if (sh.slice_type == 0u) {
            bool mod_l1 = false;
            if (!br.ReadBit(&mod_l1)) return false;
            if (mod_l1 &&
                !br.SkipBits(
                    static_cast<size_t>(sh.num_ref_idx_l1_active_minus1 + 1u) *
                    list_bits)) {
              return false;
            }
          }
        }
        if (sh.slice_type == 0u && !br.ReadBit(&sh.mvd_l1_zero_flag)) {
          return false;
        }
        if (pps.cabac_init_present && !br.ReadBit(&sh.cabac_init_flag)) {
          return false;
        }
        if (sh.slice_temporal_mvp_enabled_flag) {
          if (sh.slice_type == 0u && !br.ReadBit(&sh.collocated_from_l0_flag)) {
            return false;
          }
          if ((sh.collocated_from_l0_flag &&
               sh.num_ref_idx_l0_active_minus1 > 0u) ||
              (!sh.collocated_from_l0_flag &&
               sh.num_ref_idx_l1_active_minus1 > 0u)) {
            uint32_t col_idx = 0;
            if (!br.ReadUe(&col_idx) || col_idx > 14u) return false;
            sh.collocated_ref_idx = static_cast<uint8_t>(col_idx);
          } else {
            sh.collocated_ref_idx = 0u;
          }
        }
        if ((pps.weighted_pred && sh.slice_type == 1u) ||
            (pps.weighted_bipred && sh.slice_type == 0u)) {
          uint32_t luma_denom = 0;
          int32_t delta_chroma_denom = 0;
          if (!br.ReadUe(&luma_denom) || luma_denom > 7u) return false;
          sh.luma_log2_weight_denom = static_cast<uint8_t>(luma_denom);
          if (chroma_array_type != 0u) {
            if (!br.ReadSe(&delta_chroma_denom)) return false;
            sh.delta_chroma_log2_weight_denom =
                static_cast<int8_t>(delta_chroma_denom);
          }
          const int chroma_denom = std::clamp<int>(
              static_cast<int>(luma_denom) + delta_chroma_denom, 0, 7);
          auto parse_list_weights = [&](uint8_t count_minus1, int8_t* dlw,
                                        int8_t* lo, int8_t (*dcw)[2],
                                        int8_t (*co)[2]) -> bool {
            std::array<bool, 15> lwf{};
            std::array<bool, 15> cwf{};
            for (uint32_t i = 0; i <= count_minus1; ++i) {
              if (!br.ReadBit(&lwf[i])) return false;
            }
            if (chroma_array_type != 0u) {
              for (uint32_t i = 0; i <= count_minus1; ++i) {
                if (!br.ReadBit(&cwf[i])) return false;
              }
            }
            for (uint32_t i = 0; i <= count_minus1; ++i) {
              if (lwf[i]) {
                int32_t dw = 0, off = 0;
                if (!br.ReadSe(&dw) || !br.ReadSe(&off)) return false;
                dlw[i] = static_cast<int8_t>(dw);
                lo[i] = static_cast<int8_t>(off);
              }
              if (cwf[i]) {
                for (int j = 0; j < 2; ++j) {
                  int32_t dw = 0, doff = 0;
                  if (!br.ReadSe(&dw) || !br.ReadSe(&doff)) return false;
                  dcw[i][j] = static_cast<int8_t>(dw);
                  const int w = (1 << chroma_denom) + dw;
                  const int pred =
                      128 + doff - ((128 * w) >> chroma_denom);
                  co[i][j] = static_cast<int8_t>(std::clamp(pred, -128, 127));
                }
              }
            }
            return true;
          };
          if (!parse_list_weights(sh.num_ref_idx_l0_active_minus1,
                                  sh.delta_luma_weight_l0, sh.luma_offset_l0,
                                  sh.delta_chroma_weight_l0,
                                  sh.chroma_offset_l0)) {
            return false;
          }
          if (sh.slice_type == 0u &&
              !parse_list_weights(sh.num_ref_idx_l1_active_minus1,
                                  sh.delta_luma_weight_l1, sh.luma_offset_l1,
                                  sh.delta_chroma_weight_l1,
                                  sh.chroma_offset_l1)) {
            return false;
          }
        }
        uint32_t five_minus_merge = 0;
        if (!br.ReadUe(&five_minus_merge) || five_minus_merge > 4u) {
          return false;
        }
        sh.five_minus_max_num_merge_cand =
            static_cast<uint8_t>(five_minus_merge);
      }

      int32_t qp_delta = 0;
      if (!br.ReadSe(&qp_delta) || qp_delta < -75 || qp_delta > 75) {
        return false;
      }
      sh.slice_qp_delta = static_cast<int8_t>(qp_delta);
      if (pps.pps_slice_chroma_qp_offsets_present) {
        int32_t cb = 0, cr = 0;
        if (!br.ReadSe(&cb) || !br.ReadSe(&cr)) return false;
        sh.slice_cb_qp_offset = static_cast<int8_t>(cb);
        sh.slice_cr_qp_offset = static_cast<int8_t>(cr);
      }

      sh.slice_deblocking_filter_disabled_flag =
          pps.pps_disable_deblocking_filter;
      sh.slice_beta_offset_div2 = pps.pps_beta_offset_div2;
      sh.slice_tc_offset_div2 = pps.pps_tc_offset_div2;
      bool deblock_override = false;
      if (pps.deblocking_filter_override_enabled &&
          !br.ReadBit(&deblock_override)) {
        return false;
      }
      if (deblock_override) {
        if (!br.ReadBit(&sh.slice_deblocking_filter_disabled_flag)) {
          return false;
        }
        if (!sh.slice_deblocking_filter_disabled_flag) {
          int32_t beta = 0, tc = 0;
          if (!br.ReadSe(&beta) || !br.ReadSe(&tc)) return false;
          sh.slice_beta_offset_div2 = static_cast<int8_t>(beta);
          sh.slice_tc_offset_div2 = static_cast<int8_t>(tc);
        }
      }
      sh.slice_loop_filter_across_slices_enabled_flag =
          pps.loop_filter_across_slices_enabled;
      if (pps.loop_filter_across_slices_enabled &&
          (sh.slice_sao_luma_flag || sh.slice_sao_chroma_flag ||
           !sh.slice_deblocking_filter_disabled_flag)) {
        if (!br.ReadBit(&sh.slice_loop_filter_across_slices_enabled_flag)) {
          return false;
        }
      }
    }

    if (pps.tiles_enabled || pps.entropy_coding_sync_enabled) {
      uint32_t num_entries = 0;
      if (!br.ReadUe(&num_entries) || num_entries > 4096u) return false;
      sh.num_entry_point_offsets = static_cast<uint16_t>(num_entries);
      if (num_entries > 0u) {
        uint32_t len_minus1 = 0;
        if (!br.ReadUe(&len_minus1) || len_minus1 > 31u) return false;
        if (!br.SkipBits(static_cast<size_t>(num_entries) *
                         static_cast<size_t>(len_minus1 + 1u))) {
          return false;
        }
      }
    }
    if (pps.slice_segment_header_extension_present) {
      uint32_t ext_len = 0;
      if (!br.ReadUe(&ext_len) || ext_len > 4096u) return false;
      if (!br.SkipBits(static_cast<size_t>(ext_len) * 8u)) return false;
    }
    if (!br.ByteAlign()) return false;

    sh.slice_data_byte_offset =
        static_cast<uint32_t>(2u + (br.RbspBitsRead() / 8u));
    sh.slice_data_num_emu_prevn_bytes =
        static_cast<uint16_t>(br.EmuPrevBytesSkipped());
    *out = sh;
    return true;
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

  struct H264DpbEntry {
    VASurfaceID surface = VA_INVALID_SURFACE;
    uint32_t frame_num = 0;
    int32_t poc = 0;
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
    h264_prev_poc_msb_ = 0;
    h264_prev_poc_lsb_ = 0;
    hevc_prev_poc_msb_ = 0;
    hevc_prev_poc_lsb_ = 0;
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
      h264_prev_poc_msb_ = 0;
      h264_prev_poc_lsb_ = 0;
    }

    std::vector<H264SliceHeader> parsed_slices(slices.size());
    for (size_t i = 0; i < slices.size(); ++i) {
      if (!ParseH264SliceHeader(slices[i].data, slices[i].size, h264_sps_,
                                h264_pps_, &parsed_slices[i])) {
        return -1;
      }
    }

    const auto& first_sh = parsed_slices[0];
    const uint32_t frame_num = first_sh.frame_num;
    int32_t curr_poc = 0;
    if (h264_sps_.pic_order_cnt_type == 0u) {
      const int32_t max_poc_lsb =
          1 << (h264_sps_.log2_max_pic_order_cnt_lsb_minus4 + 4u);
      const int32_t poc_lsb = static_cast<int32_t>(first_sh.pic_order_cnt_lsb);
      int32_t poc_msb = is_idr ? 0 : h264_prev_poc_msb_;
      if (!is_idr) {
        if (poc_lsb < h264_prev_poc_lsb_ &&
            (h264_prev_poc_lsb_ - poc_lsb) >= (max_poc_lsb / 2)) {
          poc_msb = h264_prev_poc_msb_ + max_poc_lsb;
        } else if (poc_lsb > h264_prev_poc_lsb_ &&
                   (poc_lsb - h264_prev_poc_lsb_) > (max_poc_lsb / 2)) {
          poc_msb = h264_prev_poc_msb_ - max_poc_lsb;
        }
      }
      curr_poc = poc_msb + poc_lsb;
      if (is_ref) {
        h264_prev_poc_msb_ = poc_msb;
        h264_prev_poc_lsb_ = poc_lsb;
      }
    } else if (h264_sps_.pic_order_cnt_type == 2u) {
      curr_poc = static_cast<int32_t>(frame_num * 2u);
    }

    const VASurfaceID dst_surface = AcquireOutputSurface();

    VAPictureParameterBufferH264 pic{};
    pic.CurrPic.picture_id = dst_surface;
    pic.CurrPic.frame_idx = frame_num;
    pic.CurrPic.flags = is_ref ? VA_PICTURE_H264_SHORT_TERM_REFERENCE : 0u;
    if (first_sh.field_pic_flag) {
      pic.CurrPic.flags |= first_sh.bottom_field_flag
                               ? VA_PICTURE_H264_BOTTOM_FIELD
                               : VA_PICTURE_H264_TOP_FIELD;
    }
    pic.CurrPic.TopFieldOrderCnt = curr_poc;
    pic.CurrPic.BottomFieldOrderCnt =
        curr_poc + first_sh.delta_pic_order_cnt_bottom;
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
    pic.seq_fields.bits.residual_colour_transform_flag =
        h264_sps_.separate_colour_plane_flag ? 1u : 0u;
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
    pic.seq_fields.bits.delta_pic_order_always_zero_flag =
        h264_sps_.delta_pic_order_always_zero_flag ? 1u : 0u;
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
    pic.pic_fields.bits.field_pic_flag = first_sh.field_pic_flag ? 1u : 0u;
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

    for (size_t idx = 0; idx < slices.size(); ++idx) {
      const auto& sl = slices[idx];
      const auto& sh = parsed_slices[idx];
      VASliceParameterBufferH264 sp{};
      sp.slice_data_size = static_cast<uint32_t>(sl.size);
      sp.slice_data_offset = 0;
      sp.slice_data_flag = VA_SLICE_DATA_FLAG_ALL;
      sp.slice_data_bit_offset = sh.slice_data_bit_offset;
      sp.first_mb_in_slice = sh.first_mb_in_slice;
      sp.slice_type = sh.slice_type;
      sp.direct_spatial_mv_pred_flag = sh.direct_spatial_mv_pred_flag;
      sp.num_ref_idx_l0_active_minus1 = sh.num_ref_idx_l0_active_minus1;
      sp.num_ref_idx_l1_active_minus1 = sh.num_ref_idx_l1_active_minus1;
      sp.cabac_init_idc = sh.cabac_init_idc;
      sp.slice_qp_delta = sh.slice_qp_delta;
      sp.disable_deblocking_filter_idc = sh.disable_deblocking_filter_idc;
      sp.slice_alpha_c0_offset_div2 = sh.slice_alpha_c0_offset_div2;
      sp.slice_beta_offset_div2 = sh.slice_beta_offset_div2;
      sp.luma_log2_weight_denom = sh.luma_log2_weight_denom;
      sp.chroma_log2_weight_denom = sh.chroma_log2_weight_denom;
      sp.luma_weight_l0_flag = sh.luma_weight_l0_flag;
      sp.chroma_weight_l0_flag = sh.chroma_weight_l0_flag;
      sp.luma_weight_l1_flag = sh.luma_weight_l1_flag;
      sp.chroma_weight_l1_flag = sh.chroma_weight_l1_flag;
      std::memcpy(sp.luma_weight_l0, sh.luma_weight_l0,
                  sizeof(sp.luma_weight_l0));
      std::memcpy(sp.luma_offset_l0, sh.luma_offset_l0,
                  sizeof(sp.luma_offset_l0));
      std::memcpy(sp.chroma_weight_l0, sh.chroma_weight_l0,
                  sizeof(sp.chroma_weight_l0));
      std::memcpy(sp.chroma_offset_l0, sh.chroma_offset_l0,
                  sizeof(sp.chroma_offset_l0));
      std::memcpy(sp.luma_weight_l1, sh.luma_weight_l1,
                  sizeof(sp.luma_weight_l1));
      std::memcpy(sp.luma_offset_l1, sh.luma_offset_l1,
                  sizeof(sp.luma_offset_l1));
      std::memcpy(sp.chroma_weight_l1, sh.chroma_weight_l1,
                  sizeof(sp.chroma_weight_l1));
      std::memcpy(sp.chroma_offset_l1, sh.chroma_offset_l1,
                  sizeof(sp.chroma_offset_l1));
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
      hevc_prev_poc_msb_ = 0;
      hevc_prev_poc_lsb_ = 0;
    }

    std::vector<HevcSliceHeader> parsed_slices(slices.size());
    const HevcSliceHeader* last_indep = nullptr;
    for (size_t i = 0; i < slices.size(); ++i) {
      if (!ParseHevcSliceHeader(slices[i].data, slices[i].size, hevc_sps_,
                                hevc_pps_, &parsed_slices[i], last_indep)) {
        return -1;
      }
      if (!parsed_slices[i].dependent_slice_segment_flag) {
        last_indep = &parsed_slices[i];
      }
    }
    const auto& first_sh = parsed_slices[0];

    // Derive HEVC PicOrderCntVal from parsed slice_pic_order_cnt_lsb (H.265 8.3.1).
    int32_t curr_poc = 0;
    if (!is_idr && first_sh.has_poc_lsb) {
      const int32_t max_poc_lsb =
          1 << (hevc_sps_.log2_max_poc_lsb_minus4 + 4u);
      const int32_t poc_lsb =
          static_cast<int32_t>(first_sh.slice_pic_order_cnt_lsb);
      int32_t poc_msb = hevc_prev_poc_msb_;
      if (poc_lsb < hevc_prev_poc_lsb_ &&
          (hevc_prev_poc_lsb_ - poc_lsb) >= (max_poc_lsb / 2)) {
        poc_msb = hevc_prev_poc_msb_ + max_poc_lsb;
      } else if (poc_lsb > hevc_prev_poc_lsb_ &&
                 (poc_lsb - hevc_prev_poc_lsb_) > (max_poc_lsb / 2)) {
        poc_msb = hevc_prev_poc_msb_ - max_poc_lsb;
      }
      curr_poc = poc_msb + poc_lsb;
      const uint8_t first_nal_type = (slices[0].data[0] >> 1) & 0x3Fu;
      const uint8_t tid_plus1 = slices[0].data[1] & 0x07u;
      if (tid_plus1 == 1u && first_nal_type != 6u && first_nal_type != 7u &&
          first_nal_type != 8u && first_nal_type != 9u &&
          (first_nal_type >= 16u || (first_nal_type & 1u) != 0u)) {
        hevc_prev_poc_msb_ = poc_msb;
        hevc_prev_poc_lsb_ = poc_lsb;
      }
    }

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
      pic.ReferenceFrames[i].flags =
          (hevc_dpb_[i].poc <= curr_poc) ? VA_PICTURE_HEVC_RPS_ST_CURR_BEFORE
                                         : VA_PICTURE_HEVC_RPS_ST_CURR_AFTER;
    }
    pic.pic_width_in_luma_samples =
        static_cast<uint16_t>(hevc_sps_.coded_width);
    pic.pic_height_in_luma_samples =
        static_cast<uint16_t>(hevc_sps_.coded_height);
    pic.pic_fields.bits.chroma_format_idc = hevc_sps_.chroma_format_idc;
    pic.pic_fields.bits.separate_colour_plane_flag =
        hevc_sps_.separate_colour_plane_flag ? 1u : 0u;
    pic.pic_fields.bits.pcm_enabled_flag = hevc_sps_.pcm_enabled ? 1u : 0u;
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
    pic.pic_fields.bits.loop_filter_across_tiles_enabled_flag =
        hevc_pps_.loop_filter_across_tiles_enabled ? 1u : 0u;
    pic.pic_fields.bits.pcm_loop_filter_disabled_flag =
        hevc_sps_.pcm_loop_filter_disabled ? 1u : 0u;
    pic.pic_fields.bits.NoPicReorderingFlag = 1u;
    pic.pic_fields.bits.NoBiPredFlag = (first_sh.slice_type != 0u) ? 1u : 0u;
    pic.sps_max_dec_pic_buffering_minus1 =
        hevc_sps_.max_dec_pic_buffering_minus1;
    pic.bit_depth_luma_minus8 = hevc_sps_.bit_depth_luma_minus8;
    pic.bit_depth_chroma_minus8 = hevc_sps_.bit_depth_chroma_minus8;
    pic.pcm_sample_bit_depth_luma_minus1 =
        hevc_sps_.pcm_sample_bit_depth_luma_minus1;
    pic.pcm_sample_bit_depth_chroma_minus1 =
        hevc_sps_.pcm_sample_bit_depth_chroma_minus1;
    pic.log2_min_luma_coding_block_size_minus3 =
        hevc_sps_.log2_min_luma_cb_size_minus3;
    pic.log2_diff_max_min_luma_coding_block_size =
        hevc_sps_.log2_diff_max_min_luma_cb_size;
    pic.log2_min_transform_block_size_minus2 = hevc_sps_.log2_min_tb_size_minus2;
    pic.log2_diff_max_min_transform_block_size =
        hevc_sps_.log2_diff_max_min_tb_size;
    pic.log2_min_pcm_luma_coding_block_size_minus3 =
        hevc_sps_.log2_min_pcm_cb_size_minus3;
    pic.log2_diff_max_min_pcm_luma_coding_block_size =
        hevc_sps_.log2_diff_max_min_pcm_cb_size;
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
    pic.num_tile_columns_minus1 = hevc_pps_.num_tile_columns_minus1;
    pic.num_tile_rows_minus1 = hevc_pps_.num_tile_rows_minus1;
    for (size_t i = 0; i < 19u; ++i) {
      pic.column_width_minus1[i] = hevc_pps_.column_width_minus1[i];
    }
    for (size_t i = 0; i < 21u; ++i) {
      pic.row_height_minus1[i] = hevc_pps_.row_height_minus1[i];
    }
    pic.slice_parsing_fields.bits.lists_modification_present_flag =
        hevc_pps_.lists_modification_present ? 1u : 0u;
    pic.slice_parsing_fields.bits.long_term_ref_pics_present_flag =
        hevc_sps_.long_term_ref_pics_present ? 1u : 0u;
    pic.slice_parsing_fields.bits.sps_temporal_mvp_enabled_flag =
        hevc_sps_.temporal_mvp_enabled ? 1u : 0u;
    pic.slice_parsing_fields.bits.cabac_init_present_flag =
        hevc_pps_.cabac_init_present ? 1u : 0u;
    pic.slice_parsing_fields.bits.output_flag_present_flag =
        hevc_pps_.output_flag_present ? 1u : 0u;
    pic.slice_parsing_fields.bits.dependent_slice_segments_enabled_flag =
        hevc_pps_.dependent_slice_segments_enabled ? 1u : 0u;
    pic.slice_parsing_fields.bits.pps_slice_chroma_qp_offsets_present_flag =
        hevc_pps_.pps_slice_chroma_qp_offsets_present ? 1u : 0u;
    pic.slice_parsing_fields.bits.sample_adaptive_offset_enabled_flag =
        hevc_sps_.sao_enabled ? 1u : 0u;
    pic.slice_parsing_fields.bits.deblocking_filter_override_enabled_flag =
        hevc_pps_.deblocking_filter_override_enabled ? 1u : 0u;
    pic.slice_parsing_fields.bits.pps_disable_deblocking_filter_flag =
        hevc_pps_.pps_disable_deblocking_filter ? 1u : 0u;
    pic.slice_parsing_fields.bits.slice_segment_header_extension_present_flag =
        hevc_pps_.slice_segment_header_extension_present ? 1u : 0u;
    pic.slice_parsing_fields.bits.RapPicFlag = is_rap ? 1u : 0u;
    pic.slice_parsing_fields.bits.IdrPicFlag = is_idr ? 1u : 0u;
    pic.slice_parsing_fields.bits.IntraPicFlag =
        (first_sh.slice_type == 2u) ? 1u : 0u;
    pic.log2_max_pic_order_cnt_lsb_minus4 = hevc_sps_.log2_max_poc_lsb_minus4;
    pic.num_short_term_ref_pic_sets = hevc_sps_.num_short_term_rps;
    pic.num_long_term_ref_pic_sps = hevc_sps_.num_long_term_ref_pics_sps;
    pic.num_ref_idx_l0_default_active_minus1 =
        hevc_pps_.num_ref_idx_l0_default_active_minus1;
    pic.num_ref_idx_l1_default_active_minus1 =
        hevc_pps_.num_ref_idx_l1_default_active_minus1;
    pic.pps_beta_offset_div2 = hevc_pps_.pps_beta_offset_div2;
    pic.pps_tc_offset_div2 = hevc_pps_.pps_tc_offset_div2;
    pic.num_extra_slice_header_bits = hevc_pps_.num_extra_slice_header_bits;
    pic.st_rps_bits = first_sh.st_rps_bits;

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
      const auto& sh = parsed_slices[idx];
      VASliceParameterBufferHEVC sp{};
      sp.slice_data_size = static_cast<uint32_t>(sl.size);
      sp.slice_data_offset = 0;
      sp.slice_data_flag = VA_SLICE_DATA_FLAG_ALL;
      sp.slice_data_byte_offset = sh.slice_data_byte_offset;
      sp.slice_segment_address = sh.slice_segment_address;
      sp.LongSliceFlags.fields.LastSliceOfPic =
          (idx + 1 == slices.size()) ? 1u : 0u;
      sp.LongSliceFlags.fields.dependent_slice_segment_flag =
          sh.dependent_slice_segment_flag ? 1u : 0u;
      sp.LongSliceFlags.fields.slice_type = sh.slice_type;
      sp.LongSliceFlags.fields.color_plane_id = sh.colour_plane_id;
      sp.LongSliceFlags.fields.slice_sao_luma_flag =
          sh.slice_sao_luma_flag ? 1u : 0u;
      sp.LongSliceFlags.fields.slice_sao_chroma_flag =
          sh.slice_sao_chroma_flag ? 1u : 0u;
      sp.LongSliceFlags.fields.mvd_l1_zero_flag = sh.mvd_l1_zero_flag ? 1u : 0u;
      sp.LongSliceFlags.fields.cabac_init_flag = sh.cabac_init_flag ? 1u : 0u;
      sp.LongSliceFlags.fields.slice_temporal_mvp_enabled_flag =
          sh.slice_temporal_mvp_enabled_flag ? 1u : 0u;
      sp.LongSliceFlags.fields.slice_deblocking_filter_disabled_flag =
          sh.slice_deblocking_filter_disabled_flag ? 1u : 0u;
      sp.LongSliceFlags.fields.collocated_from_l0_flag =
          sh.collocated_from_l0_flag ? 1u : 0u;
      sp.LongSliceFlags.fields.slice_loop_filter_across_slices_enabled_flag =
          sh.slice_loop_filter_across_slices_enabled_flag ? 1u : 0u;
      sp.collocated_ref_idx = sh.collocated_ref_idx;
      sp.num_ref_idx_l0_active_minus1 = sh.num_ref_idx_l0_active_minus1;
      sp.num_ref_idx_l1_active_minus1 = sh.num_ref_idx_l1_active_minus1;
      sp.slice_qp_delta = sh.slice_qp_delta;
      sp.slice_cb_qp_offset = sh.slice_cb_qp_offset;
      sp.slice_cr_qp_offset = sh.slice_cr_qp_offset;
      sp.slice_beta_offset_div2 = sh.slice_beta_offset_div2;
      sp.slice_tc_offset_div2 = sh.slice_tc_offset_div2;
      sp.luma_log2_weight_denom = sh.luma_log2_weight_denom;
      sp.delta_chroma_log2_weight_denom = sh.delta_chroma_log2_weight_denom;
      std::memcpy(sp.delta_luma_weight_l0, sh.delta_luma_weight_l0,
                  sizeof(sp.delta_luma_weight_l0));
      std::memcpy(sp.luma_offset_l0, sh.luma_offset_l0,
                  sizeof(sp.luma_offset_l0));
      std::memcpy(sp.delta_chroma_weight_l0, sh.delta_chroma_weight_l0,
                  sizeof(sp.delta_chroma_weight_l0));
      std::memcpy(sp.ChromaOffsetL0, sh.chroma_offset_l0,
                  sizeof(sp.ChromaOffsetL0));
      std::memcpy(sp.delta_luma_weight_l1, sh.delta_luma_weight_l1,
                  sizeof(sp.delta_luma_weight_l1));
      std::memcpy(sp.luma_offset_l1, sh.luma_offset_l1,
                  sizeof(sp.luma_offset_l1));
      std::memcpy(sp.delta_chroma_weight_l1, sh.delta_chroma_weight_l1,
                  sizeof(sp.delta_chroma_weight_l1));
      std::memcpy(sp.ChromaOffsetL1, sh.chroma_offset_l1,
                  sizeof(sp.ChromaOffsetL1));
      sp.five_minus_max_num_merge_cand = sh.five_minus_max_num_merge_cand;
      sp.num_entry_point_offsets = sh.num_entry_point_offsets;
      sp.slice_data_num_emu_prevn_bytes = sh.slice_data_num_emu_prevn_bytes;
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
  int32_t h264_prev_poc_msb_ = 0;
  int32_t h264_prev_poc_lsb_ = 0;
  HevcSpsState hevc_sps_;
  HevcPpsState hevc_pps_;
  std::vector<HevcDpbEntry> hevc_dpb_;
  int32_t hevc_prev_poc_msb_ = 0;
  int32_t hevc_prev_poc_lsb_ = 0;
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
