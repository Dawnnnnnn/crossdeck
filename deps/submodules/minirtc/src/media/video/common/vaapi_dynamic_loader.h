/*
 * Linux dynamic dlopen() VA-API loader (libva.so.2 + libva-drm.so.2).
 *
 * Header-only, zero build-system / xmake.lua changes, zero link-time libva
 * dependency. Uses system <va/va.h> when present on the build host, and
 * otherwise provides ABI-exact libva 1.x/2.x C declarations so minimal Linux
 * containers and cross-platform builds compile cleanly without libva-dev.
 *
 * Probes /dev/dri/renderD128..renderD135 (or MINIRTC_VAAPI_DRM_DEVICE) once
 * and caches supported H.264 / HEVC / AV1 encode & decode profiles. Falls back
 * in <1 ms when libva or DRM render nodes are unavailable.
 */

#ifndef _VAAPI_DYNAMIC_LOADER_H_
#define _VAAPI_DYNAMIC_LOADER_H_

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#include "log.h"
#include "media_codec.h"

#if defined(__linux__) && !defined(__ANDROID__) && !defined(__OHOS__)
#define MINIRTC_VAAPI_PLATFORM 1
#include <dlfcn.h>
#include <fcntl.h>
#include <unistd.h>
#include <cstdlib>

#if defined(__has_include)
#if __has_include(<va/va.h>) && __has_include(<va/va_drm.h>) &&        \
    __has_include(<va/va_drmcommon.h>) &&                              \
    __has_include(<va/va_enc_h264.h>) &&                               \
    __has_include(<va/va_enc_hevc.h>) &&                               \
    __has_include(<va/va_enc_av1.h>) &&                                \
    __has_include(<va/va_dec_hevc.h>) &&                               \
    __has_include(<va/va_dec_av1.h>)
#define MINIRTC_HAS_SYSTEM_VA_HEADERS 1
#include <va/va.h>
#include <va/va_dec_av1.h>
#include <va/va_dec_hevc.h>
#include <va/va_drm.h>
#include <va/va_drmcommon.h>
#include <va/va_enc_av1.h>
#include <va/va_enc_h264.h>
#include <va/va_enc_hevc.h>
#else
#define MINIRTC_HAS_SYSTEM_VA_HEADERS 0
#endif
#else
#define MINIRTC_HAS_SYSTEM_VA_HEADERS 0
#endif

#if !MINIRTC_HAS_SYSTEM_VA_HEADERS
// Self-contained ABI-exact libva 1.x / 2.x C declarations (matching upstream
// intel/libva va.h, va_drm.h, va_drmcommon.h, va_enc_*.h, va_dec_*.h).
extern "C" {

typedef void* VADisplay;
typedef int VAStatus;
typedef unsigned int VAGenericID;
typedef VAGenericID VAConfigID;
typedef VAGenericID VAContextID;
typedef VAGenericID VASurfaceID;
typedef VAGenericID VABufferID;
typedef VAGenericID VAImageID;
typedef int VABool;

#define VA_STATUS_SUCCESS 0x00000000
#define VA_INVALID_ID 0xffffffffu
#define VA_INVALID_SURFACE VA_INVALID_ID
#define VA_PADDING_LOW 4
#define VA_PADDING_MEDIUM 8
#define VA_PADDING_HIGH 16
#define VA_PADDING_LARGE 32

#define VA_PROGRESSIVE 0x00000001u
#define VA_RT_FORMAT_YUV420 0x00000001u
#define VA_RT_FORMAT_YUV420_10 0x00000100u

#define VA_FOURCC(ch0, ch1, ch2, ch3)                        \
  ((uint32_t)(uint8_t)(ch0) | ((uint32_t)(uint8_t)(ch1) << 8) | \
   ((uint32_t)(uint8_t)(ch2) << 16) | ((uint32_t)(uint8_t)(ch3) << 24))
#define VA_FOURCC_NV12 VA_FOURCC('N', 'V', '1', '2')
#define VA_FOURCC_P010 VA_FOURCC('P', '0', '1', '0')
#define VA_FOURCC_I420 VA_FOURCC('I', '4', '2', '0')

#define VA_RC_NONE 0x00000001u
#define VA_RC_CBR 0x00000002u
#define VA_RC_VBR 0x00000004u
#define VA_RC_CQP 0x00000010u
#define VA_ATTRIB_NOT_SUPPORTED 0x80000000u

#define VA_ENC_PACKED_HEADER_NONE 0x00000000u
#define VA_ENC_PACKED_HEADER_SEQUENCE 0x00000001u
#define VA_ENC_PACKED_HEADER_PICTURE 0x00000002u
#define VA_ENC_PACKED_HEADER_SLICE 0x00000004u
#define VA_ENC_PACKED_HEADER_RAW_DATA 0x00000010u

#define VA_SURFACE_ATTRIB_SETTABLE 0x00000002u
#define VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME 0x20000000u
#define VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2 0x40000000u
#define VA_EXPORT_SURFACE_READ_ONLY 0x0001u
#define VA_EXPORT_SURFACE_SEPARATE_LAYERS 0x0004u

#define VA_SLICE_DATA_FLAG_ALL 0x00u

#define VA_PICTURE_H264_INVALID 0x00000001u
#define VA_PICTURE_H264_TOP_FIELD 0x00000002u
#define VA_PICTURE_H264_BOTTOM_FIELD 0x00000004u
#define VA_PICTURE_H264_SHORT_TERM_REFERENCE 0x00000008u
#define VA_PICTURE_H264_LONG_TERM_REFERENCE 0x00000010u

#define VA_PICTURE_HEVC_INVALID 0x00000001u
#define VA_PICTURE_HEVC_FIELD_PIC 0x00000002u
#define VA_PICTURE_HEVC_BOTTOM_FIELD 0x00000004u
#define VA_PICTURE_HEVC_LONG_TERM_REFERENCE 0x00000008u
#define VA_PICTURE_HEVC_RPS_ST_CURR_BEFORE 0x00000010u
#define VA_PICTURE_HEVC_RPS_ST_CURR_AFTER 0x00000020u
#define VA_PICTURE_HEVC_RPS_LT_CURR 0x00000040u

typedef enum {
  VAProfileNone = -1,
  VAProfileH264Baseline = 5,
  VAProfileH264Main = 6,
  VAProfileH264High = 7,
  VAProfileH264ConstrainedBaseline = 13,
  VAProfileHEVCMain = 17,
  VAProfileHEVCMain10 = 18,
  VAProfileAV1Profile0 = 32,
  VAProfileAV1Profile1 = 33,
} VAProfile;

typedef enum {
  VAEntrypointVLD = 1,
  VAEntrypointEncSlice = 6,
  VAEntrypointEncPicture = 7,
  VAEntrypointEncSliceLP = 8,
} VAEntrypoint;

typedef enum {
  VAConfigAttribRTFormat = 0,
  VAConfigAttribRateControl = 5,
  VAConfigAttribEncPackedHeaders = 10,
  VAConfigAttribEncMaxRefFrames = 13,
  VAConfigAttribEncROI = 25,
} VAConfigAttribType;

typedef struct _VAConfigAttrib {
  VAConfigAttribType type;
  uint32_t value;
} VAConfigAttrib;

typedef enum {
  VASurfaceRendering = 1,
  VASurfaceDisplaying = 2,
  VASurfaceReady = 4,
  VASurfaceSkipped = 8,
} VASurfaceStatus;

typedef enum {
  VAGenericValueTypeInteger = 1,
  VAGenericValueTypeFloat = 2,
  VAGenericValueTypePointer = 3,
  VAGenericValueTypeFunc = 4,
} VAGenericValueType;

typedef struct _VAGenericValue {
  VAGenericValueType type;
  union {
    int32_t i;
    float f;
    void* p;
    void (*fn)(void);
  } value;
} VAGenericValue;

typedef enum {
  VASurfaceAttribNone = 0,
  VASurfaceAttribPixelFormat = 1,
  VASurfaceAttribMinWidth = 2,
  VASurfaceAttribMaxWidth = 3,
  VASurfaceAttribMinHeight = 4,
  VASurfaceAttribMaxHeight = 5,
  VASurfaceAttribMemoryType = 6,
  VASurfaceAttribExternalBufferDescriptor = 7,
  VASurfaceAttribUsageHint = 8,
} VASurfaceAttribType;

typedef struct _VASurfaceAttrib {
  VASurfaceAttribType type;
  uint32_t flags;
  VAGenericValue value;
} VASurfaceAttrib;

typedef enum {
  VAPictureParameterBufferType = 0,
  VAIQMatrixBufferType = 1,
  VABitPlaneBufferType = 2,
  VASliceGroupMapBufferType = 3,
  VASliceParameterBufferType = 4,
  VASliceDataBufferType = 5,
  VAImageBufferType = 17,
  VAEncCodedBufferType = 21,
  VAEncSequenceParameterBufferType = 22,
  VAEncPictureParameterBufferType = 23,
  VAEncSliceParameterBufferType = 24,
  VAEncPackedHeaderParameterBufferType = 25,
  VAEncPackedHeaderDataBufferType = 26,
  VAEncMiscParameterBufferType = 27,
} VABufferType;

typedef enum {
  VAEncMiscParameterTypeFrameRate = 0,
  VAEncMiscParameterTypeRateControl = 1,
  VAEncMiscParameterTypeMaxSliceSize = 2,
  VAEncMiscParameterTypeAIR = 3,
  VAEncMiscParameterTypeMaxFrameSize = 4,
  VAEncMiscParameterTypeHRD = 5,
  VAEncMiscParameterTypeQualityLevel = 6,
  VAEncMiscParameterTypeRIR = 7,
  VAEncMiscParameterTypeQuantization = 8,
  VAEncMiscParameterTypeSkipFrame = 9,
  VAEncMiscParameterTypeROI = 10,
} VAEncMiscParameterType;

typedef struct _VARectangle {
  int16_t x;
  int16_t y;
  uint16_t width;
  uint16_t height;
} VARectangle;

typedef struct _VAEncMiscParameterBuffer {
  VAEncMiscParameterType type;
  uint32_t data[1];
} VAEncMiscParameterBuffer;

typedef struct _VAEncMiscParameterRateControl {
  uint32_t bits_per_second;
  uint32_t target_percentage;
  uint32_t window_size;
  uint32_t initial_qp;
  uint32_t min_qp;
  uint32_t basic_unit_size;
  union {
    struct {
      uint32_t reset : 1;
      uint32_t disable_frame_skip : 1;
      uint32_t disable_bit_stuffing : 1;
      uint32_t mb_rate_control : 4;
      uint32_t temporal_id : 8;
      uint32_t cfs_I_frames : 1;
      uint32_t enable_parallel_brc : 1;
      uint32_t enable_dynamic_scaling : 1;
      uint32_t frame_tolerance_mode : 2;
      uint32_t reserved : 12;
    } bits;
    uint32_t value;
  } rc_flags;
  uint32_t ICQ_quality_factor;
  uint32_t max_qp;
  uint32_t quality_factor;
  uint32_t target_frame_size;
  uint32_t va_reserved[VA_PADDING_LOW];
} VAEncMiscParameterRateControl;

typedef struct _VAEncMiscParameterFrameRate {
  uint32_t framerate;
  union {
    struct {
      uint32_t temporal_id : 8;
      uint32_t reserved : 24;
    } bits;
    uint32_t value;
  } framerate_flags;
  uint32_t va_reserved[VA_PADDING_LOW];
} VAEncMiscParameterFrameRate;

typedef struct _VAEncMiscParameterHRD {
  uint32_t initial_buffer_fullness;
  uint32_t buffer_size;
  uint32_t va_reserved[VA_PADDING_LOW];
} VAEncMiscParameterHRD;

typedef struct _VAEncROI {
  VARectangle roi_rectangle;
  int8_t roi_value;
} VAEncROI;

typedef struct _VAEncMiscParameterBufferROI {
  uint32_t num_roi;
  int8_t max_delta_qp;
  int8_t min_delta_qp;
  VAEncROI* roi;
  union {
    struct {
      uint32_t roi_value_is_qp_delta : 1;
      uint32_t reserved : 31;
    } bits;
    uint32_t value;
  } roi_flags;
  uint32_t va_reserved[VA_PADDING_LOW];
} VAEncMiscParameterBufferROI;

typedef struct _VAEncPackedHeaderParameterBuffer {
  uint32_t type;
  uint32_t bit_length;
  uint8_t has_emulation_bytes;
  uint32_t va_reserved[VA_PADDING_LOW];
} VAEncPackedHeaderParameterBuffer;

typedef struct _VACodedBufferSegment {
  uint32_t size;
  uint32_t bit_offset;
  uint32_t status;
  uint32_t reserved;
  void* buf;
  void* next;
  uint32_t va_reserved[VA_PADDING_LOW];
} VACodedBufferSegment;

typedef struct _VAImageFormat {
  uint32_t fourcc;
  uint32_t byte_order;
  uint32_t bits_per_pixel;
  uint32_t depth;
  uint32_t red_mask;
  uint32_t green_mask;
  uint32_t blue_mask;
  uint32_t alpha_mask;
  uint32_t va_reserved[VA_PADDING_LOW];
} VAImageFormat;

typedef struct _VAImage {
  VAImageID image_id;
  VAImageFormat format;
  VABufferID buf;
  uint16_t width;
  uint16_t height;
  uint32_t data_size;
  uint32_t num_planes;
  uint32_t pitches[3];
  uint32_t offsets[3];
  int32_t num_palette_entries;
  int32_t entry_bytes;
  int8_t component_order[4];
  uint32_t va_reserved[VA_PADDING_LOW];
} VAImage;

typedef struct _VADRMPRIMESurfaceDescriptor {
  uint32_t fourcc;
  uint32_t width;
  uint32_t height;
  uint32_t num_objects;
  struct {
    int fd;
    uint32_t size;
    uint64_t drm_format_modifier;
  } objects[4];
  uint32_t num_layers;
  struct {
    uint32_t drm_format;
    uint32_t num_planes;
    uint32_t object_index[4];
    uint32_t offset[4];
    uint32_t pitch[4];
  } layers[4];
} VADRMPRIMESurfaceDescriptor;

typedef struct _VAPictureH264 {
  VASurfaceID picture_id;
  uint32_t frame_idx;
  uint32_t flags;
  int32_t TopFieldOrderCnt;
  int32_t BottomFieldOrderCnt;
  uint32_t va_reserved[VA_PADDING_LOW];
} VAPictureH264;

typedef struct _VAEncSequenceParameterBufferH264 {
  uint8_t seq_parameter_set_id;
  uint8_t level_idc;
  uint32_t intra_period;
  uint32_t intra_idr_period;
  uint32_t ip_period;
  uint32_t bits_per_second;
  uint32_t max_num_ref_frames;
  uint16_t picture_width_in_mbs;
  uint16_t picture_height_in_mbs;
  union {
    struct {
      uint32_t chroma_format_idc : 2;
      uint32_t frame_mbs_only_flag : 1;
      uint32_t mb_adaptive_frame_field_flag : 1;
      uint32_t seq_scaling_matrix_present_flag : 1;
      uint32_t direct_8x8_inference_flag : 1;
      uint32_t log2_max_frame_num_minus4 : 4;
      uint32_t pic_order_cnt_type : 2;
      uint32_t log2_max_pic_order_cnt_lsb_minus4 : 4;
      uint32_t delta_pic_order_always_zero_flag : 1;
      uint32_t reserved : 15;
    } bits;
    uint32_t value;
  } seq_fields;
  uint8_t bit_depth_luma_minus8;
  uint8_t bit_depth_chroma_minus8;
  uint8_t num_ref_frames_in_pic_order_cnt_cycle;
  int32_t offset_for_non_ref_pic;
  int32_t offset_for_top_to_bottom_field;
  int32_t offset_for_ref_frame[256];
  uint8_t frame_cropping_flag;
  uint32_t frame_crop_left_offset;
  uint32_t frame_crop_right_offset;
  uint32_t frame_crop_top_offset;
  uint32_t frame_crop_bottom_offset;
  uint8_t vui_parameters_present_flag;
  union {
    struct {
      uint32_t aspect_ratio_info_present_flag : 1;
      uint32_t timing_info_present_flag : 1;
      uint32_t bitstream_restriction_flag : 1;
      uint32_t log2_max_mv_length_horizontal : 5;
      uint32_t log2_max_mv_length_vertical : 5;
      uint32_t fixed_frame_rate_flag : 1;
      uint32_t low_delay_hrd_flag : 1;
      uint32_t motion_vectors_over_pic_boundaries_flag : 1;
      uint32_t reserved : 16;
    } bits;
    uint32_t value;
  } vui_fields;
  uint8_t aspect_ratio_idc;
  uint32_t sar_width;
  uint32_t sar_height;
  uint32_t num_units_in_tick;
  uint32_t time_scale;
  uint32_t va_reserved[VA_PADDING_LOW];
} VAEncSequenceParameterBufferH264;

typedef struct _VAEncPictureParameterBufferH264 {
  VAPictureH264 CurrPic;
  VAPictureH264 ReferenceFrames[16];
  VABufferID coded_buf;
  uint8_t pic_parameter_set_id;
  uint8_t seq_parameter_set_id;
  uint8_t last_picture;
  uint16_t frame_num;
  uint8_t pic_init_qp;
  uint8_t num_ref_idx_l0_active_minus1;
  uint8_t num_ref_idx_l1_active_minus1;
  int8_t chroma_qp_index_offset;
  int8_t second_chroma_qp_index_offset;
  union {
    struct {
      uint32_t idr_pic_flag : 1;
      uint32_t reference_pic_flag : 2;
      uint32_t entropy_coding_mode_flag : 1;
      uint32_t weighted_pred_flag : 1;
      uint32_t weighted_bipred_idc : 2;
      uint32_t constrained_intra_pred_flag : 1;
      uint32_t transform_8x8_mode_flag : 1;
      uint32_t deblocking_filter_control_present_flag : 1;
      uint32_t redundant_pic_cnt_present_flag : 1;
      uint32_t pic_order_present_flag : 1;
      uint32_t pic_scaling_matrix_present_flag : 1;
      uint32_t reserved : 19;
    } bits;
    uint32_t value;
  } pic_fields;
  uint32_t va_reserved[VA_PADDING_LOW];
} VAEncPictureParameterBufferH264;

typedef struct _VAEncSliceParameterBufferH264 {
  uint32_t macroblock_address;
  uint32_t num_macroblocks;
  VABufferID macroblock_info;
  uint8_t slice_type;
  uint8_t pic_parameter_set_id;
  uint16_t idr_pic_id;
  uint16_t pic_order_cnt_lsb;
  int32_t delta_pic_order_cnt_bottom;
  int32_t delta_pic_order_cnt[2];
  uint8_t direct_spatial_mv_pred_flag;
  uint8_t num_ref_idx_active_override_flag;
  uint8_t num_ref_idx_l0_active_minus1;
  uint8_t num_ref_idx_l1_active_minus1;
  VAPictureH264 RefPicList0[32];
  VAPictureH264 RefPicList1[32];
  uint8_t luma_log2_weight_denom;
  uint8_t chroma_log2_weight_denom;
  uint8_t luma_weight_l0_flag;
  int16_t luma_weight_l0[32];
  int16_t luma_offset_l0[32];
  uint8_t chroma_weight_l0_flag;
  int16_t chroma_weight_l0[32][2];
  int16_t chroma_offset_l0[32][2];
  uint8_t luma_weight_l1_flag;
  int16_t luma_weight_l1[32];
  int16_t luma_offset_l1[32];
  uint8_t chroma_weight_l1_flag;
  int16_t chroma_weight_l1[32][2];
  int16_t chroma_offset_l1[32][2];
  uint8_t cabac_init_idc;
  int8_t slice_qp_delta;
  uint8_t disable_deblocking_filter_idc;
  int8_t slice_alpha_c0_offset_div2;
  int8_t slice_beta_offset_div2;
  uint32_t va_reserved[VA_PADDING_LOW];
} VAEncSliceParameterBufferH264;

typedef struct _VAPictureParameterBufferH264 {
  VAPictureH264 CurrPic;
  VAPictureH264 ReferenceFrames[16];
  uint16_t picture_width_in_mbs_minus1;
  uint16_t picture_height_in_mbs_minus1;
  uint8_t bit_depth_luma_minus8;
  uint8_t bit_depth_chroma_minus8;
  uint8_t num_ref_frames;
  union {
    struct {
      uint32_t chroma_format_idc : 2;
      uint32_t residual_colour_transform_flag : 1;
      uint32_t gaps_in_frame_num_value_allowed_flag : 1;
      uint32_t frame_mbs_only_flag : 1;
      uint32_t mb_adaptive_frame_field_flag : 1;
      uint32_t direct_8x8_inference_flag : 1;
      uint32_t MinLumaBiPredSize8x8 : 1;
      uint32_t log2_max_frame_num_minus4 : 4;
      uint32_t pic_order_cnt_type : 2;
      uint32_t log2_max_pic_order_cnt_lsb_minus4 : 4;
      uint32_t delta_pic_order_always_zero_flag : 1;
      uint32_t reserved : 13;
    } bits;
    uint32_t value;
  } seq_fields;
  uint8_t num_slice_groups_minus1;
  uint8_t slice_group_map_type;
  uint16_t slice_group_change_rate_minus1;
  int8_t pic_init_qp_minus26;
  int8_t pic_init_qs_minus26;
  int8_t chroma_qp_index_offset;
  int8_t second_chroma_qp_index_offset;
  union {
    struct {
      uint32_t entropy_coding_mode_flag : 1;
      uint32_t weighted_pred_flag : 1;
      uint32_t weighted_bipred_idc : 2;
      uint32_t transform_8x8_mode_flag : 1;
      uint32_t field_pic_flag : 1;
      uint32_t constrained_intra_pred_flag : 1;
      uint32_t pic_order_present_flag : 1;
      uint32_t deblocking_filter_control_present_flag : 1;
      uint32_t redundant_pic_cnt_present_flag : 1;
      uint32_t reference_pic_flag : 1;
      uint32_t reserved : 21;
    } bits;
    uint32_t value;
  } pic_fields;
  uint16_t frame_num;
  uint32_t va_reserved[VA_PADDING_MEDIUM];
} VAPictureParameterBufferH264;

typedef struct _VAIQMatrixBufferH264 {
  uint8_t ScalingList4x4[6][16];
  uint8_t ScalingList8x8[2][64];
  uint32_t va_reserved[VA_PADDING_LOW];
} VAIQMatrixBufferH264;

typedef struct _VASliceParameterBufferH264 {
  uint32_t slice_data_size;
  uint32_t slice_data_offset;
  uint32_t slice_data_flag;
  uint16_t slice_data_bit_offset;
  uint16_t first_mb_in_slice;
  uint8_t slice_type;
  uint8_t direct_spatial_mv_pred_flag;
  uint8_t num_ref_idx_l0_active_minus1;
  uint8_t num_ref_idx_l1_active_minus1;
  uint8_t cabac_init_idc;
  int8_t slice_qp_delta;
  uint8_t disable_deblocking_filter_idc;
  int8_t slice_alpha_c0_offset_div2;
  int8_t slice_beta_offset_div2;
  VAPictureH264 RefPicList0[32];
  VAPictureH264 RefPicList1[32];
  uint8_t luma_log2_weight_denom;
  uint8_t chroma_log2_weight_denom;
  uint8_t luma_weight_l0_flag;
  int16_t luma_weight_l0[32];
  int16_t luma_offset_l0[32];
  uint8_t chroma_weight_l0_flag;
  int16_t chroma_weight_l0[32][2];
  int16_t chroma_offset_l0[32][2];
  uint8_t luma_weight_l1_flag;
  int16_t luma_weight_l1[32];
  int16_t luma_offset_l1[32];
  uint8_t chroma_weight_l1_flag;
  int16_t chroma_weight_l1[32][2];
  int16_t chroma_offset_l1[32][2];
  uint32_t va_reserved[VA_PADDING_LOW];
} VASliceParameterBufferH264;

typedef struct _VAPictureHEVC {
  VASurfaceID picture_id;
  int32_t pic_order_cnt;
  uint32_t flags;
  uint32_t va_reserved[VA_PADDING_LOW];
} VAPictureHEVC;

typedef struct _VAEncSequenceParameterBufferHEVC {
  uint8_t general_profile_idc;
  uint8_t general_level_idc;
  uint8_t general_tier_flag;
  uint32_t intra_period;
  uint32_t intra_idr_period;
  uint32_t ip_period;
  uint32_t bits_per_second;
  uint16_t pic_width_in_luma_samples;
  uint16_t pic_height_in_luma_samples;
  union {
    struct {
      uint32_t chroma_format_idc : 2;
      uint32_t separate_colour_plane_flag : 1;
      uint32_t bit_depth_luma_minus8 : 3;
      uint32_t bit_depth_chroma_minus8 : 3;
      uint32_t scaling_list_enabled_flag : 1;
      uint32_t strong_intra_smoothing_enabled_flag : 1;
      uint32_t amp_enabled_flag : 1;
      uint32_t sample_adaptive_offset_enabled_flag : 1;
      uint32_t pcm_enabled_flag : 1;
      uint32_t pcm_loop_filter_disabled_flag : 1;
      uint32_t sps_temporal_mvp_enabled_flag : 1;
      uint32_t low_delay_seq : 1;
      uint32_t hierachical_flag : 1;
      uint32_t reserved_bits : 14;
    } bits;
    uint32_t value;
  } seq_fields;
  uint8_t log2_min_luma_coding_block_size_minus3;
  uint8_t log2_diff_max_min_luma_coding_block_size;
  uint8_t log2_min_transform_block_size_minus2;
  uint8_t log2_diff_max_min_transform_block_size;
  uint8_t max_transform_hierarchy_depth_inter;
  uint8_t max_transform_hierarchy_depth_intra;
  uint32_t pcm_sample_bit_depth_luma_minus1;
  uint32_t pcm_sample_bit_depth_chroma_minus1;
  uint32_t log2_min_pcm_luma_coding_block_size_minus3;
  uint32_t log2_max_pcm_luma_coding_block_size_minus3;
  uint8_t vui_parameters_present_flag;
  union {
    struct {
      uint32_t aspect_ratio_info_present_flag : 1;
      uint32_t neutral_chroma_indication_flag : 1;
      uint32_t field_seq_flag : 1;
      uint32_t vui_timing_info_present_flag : 1;
      uint32_t bitstream_restriction_flag : 1;
      uint32_t tiles_fixed_structure_flag : 1;
      uint32_t motion_vectors_over_pic_boundaries_flag : 1;
      uint32_t restricted_ref_pic_lists_flag : 1;
      uint32_t log2_max_mv_length_horizontal : 5;
      uint32_t log2_max_mv_length_vertical : 5;
      uint32_t reserved : 14;
    } bits;
    uint32_t value;
  } vui_fields;
  uint8_t aspect_ratio_idc;
  uint32_t sar_width;
  uint32_t sar_height;
  uint32_t vui_num_units_in_tick;
  uint32_t vui_time_scale;
  uint16_t min_spatial_segmentation_idc;
  uint8_t max_bytes_per_pic_denom;
  uint8_t max_bits_per_min_cu_denom;
  union {
    struct {
      uint32_t palette_mode_enabled_flag : 1;
      uint32_t reserved : 31;
    } bits;
    uint32_t value;
  } scc_fields;
  uint32_t va_reserved[VA_PADDING_MEDIUM - 1];
} VAEncSequenceParameterBufferHEVC;

typedef struct _VAEncPictureParameterBufferHEVC {
  VAPictureHEVC decoded_curr_pic;
  VAPictureHEVC reference_frames[15];
  VABufferID coded_buf;
  uint8_t collocated_ref_pic_index;
  uint8_t last_picture;
  uint8_t pic_init_qp;
  uint8_t diff_cu_qp_delta_depth;
  int8_t pps_cb_qp_offset;
  int8_t pps_cr_qp_offset;
  uint8_t num_tile_columns_minus1;
  uint8_t num_tile_rows_minus1;
  uint8_t column_width_minus1[19];
  uint8_t row_height_minus1[21];
  uint8_t log2_parallel_merge_level_minus2;
  uint8_t ctu_max_bitsize_allowed;
  uint8_t num_ref_idx_l0_default_active_minus1;
  uint8_t num_ref_idx_l1_default_active_minus1;
  uint8_t slice_pic_parameter_set_id;
  uint8_t nal_unit_type;
  union {
    struct {
      uint32_t idr_pic_flag : 1;
      uint32_t coding_type : 2;
      uint32_t reference_pic_flag : 1;
      uint32_t dependent_slice_segments_enabled_flag : 1;
      uint32_t sign_data_hiding_enabled_flag : 1;
      uint32_t constrained_intra_pred_flag : 1;
      uint32_t transform_skip_enabled_flag : 1;
      uint32_t cu_qp_delta_enabled_flag : 1;
      uint32_t weighted_pred_flag : 1;
      uint32_t weighted_bipred_flag : 1;
      uint32_t transquant_bypass_enabled_flag : 1;
      uint32_t tiles_enabled_flag : 1;
      uint32_t entropy_coding_sync_enabled_flag : 1;
      uint32_t loop_filter_across_tiles_enabled_flag : 1;
      uint32_t pps_loop_filter_across_slices_enabled_flag : 1;
      uint32_t scaling_list_data_present_flag : 1;
      uint32_t screen_content_flag : 1;
      uint32_t enable_gpu_weighted_prediction : 1;
      uint32_t no_output_of_prior_pics_flag : 1;
      uint32_t reserved : 12;
    } bits;
    uint32_t value;
  } pic_fields;
  uint16_t hierarchical_level_plus1;
  uint32_t va_reserved[VA_PADDING_HIGH];
} VAEncPictureParameterBufferHEVC;

typedef struct _VAEncSliceParameterBufferHEVC {
  uint32_t slice_segment_address;
  uint32_t num_ctu_in_slice;
  uint8_t slice_type;
  uint8_t slice_pic_parameter_set_id;
  uint8_t num_ref_idx_l0_active_minus1;
  uint8_t num_ref_idx_l1_active_minus1;
  VAPictureHEVC ref_pic_list0[15];
  VAPictureHEVC ref_pic_list1[15];
  uint8_t luma_log2_weight_denom;
  int8_t delta_chroma_log2_weight_denom;
  int8_t delta_luma_weight_l0[15];
  int8_t luma_offset_l0[15];
  int8_t delta_chroma_weight_l0[15][2];
  int8_t chroma_offset_l0[15][2];
  int8_t delta_luma_weight_l1[15];
  int8_t luma_offset_l1[15];
  int8_t delta_chroma_weight_l1[15][2];
  int8_t chroma_offset_l1[15][2];
  uint8_t max_num_merge_cand;
  int8_t slice_qp_delta;
  int8_t slice_cb_qp_offset;
  int8_t slice_cr_qp_offset;
  int8_t slice_beta_offset_div2;
  int8_t slice_tc_offset_div2;
  union {
    struct {
      uint32_t last_slice_of_pic_flag : 1;
      uint32_t dependent_slice_segment_flag : 1;
      uint32_t colour_plane_id : 2;
      uint32_t slice_temporal_mvp_enabled_flag : 1;
      uint32_t slice_sao_luma_flag : 1;
      uint32_t slice_sao_chroma_flag : 1;
      uint32_t num_ref_idx_active_override_flag : 1;
      uint32_t mvd_l1_zero_flag : 1;
      uint32_t cabac_init_flag : 1;
      uint32_t slice_deblocking_filter_disabled_flag : 1;
      uint32_t slice_loop_filter_across_slices_enabled_flag : 1;
      uint32_t collocated_from_l0_flag : 1;
      uint32_t reserved : 19;
    } bits;
    uint32_t value;
  } slice_fields;
  uint32_t pred_weight_table_bit_offset;
  uint32_t pred_weight_table_bit_length;
  uint32_t va_reserved[VA_PADDING_MEDIUM];
} VAEncSliceParameterBufferHEVC;

typedef struct _VAPictureParameterBufferHEVC {
  VAPictureHEVC CurrPic;
  VAPictureHEVC ReferenceFrames[15];
  uint16_t pic_width_in_luma_samples;
  uint16_t pic_height_in_luma_samples;
  union {
    struct {
      uint32_t chroma_format_idc : 2;
      uint32_t separate_colour_plane_flag : 1;
      uint32_t pcm_enabled_flag : 1;
      uint32_t scaling_list_enabled_flag : 1;
      uint32_t transform_skip_enabled_flag : 1;
      uint32_t amp_enabled_flag : 1;
      uint32_t strong_intra_smoothing_enabled_flag : 1;
      uint32_t sign_data_hiding_enabled_flag : 1;
      uint32_t constrained_intra_pred_flag : 1;
      uint32_t cu_qp_delta_enabled_flag : 1;
      uint32_t weighted_pred_flag : 1;
      uint32_t weighted_bipred_flag : 1;
      uint32_t transquant_bypass_enabled_flag : 1;
      uint32_t tiles_enabled_flag : 1;
      uint32_t entropy_coding_sync_enabled_flag : 1;
      uint32_t pps_loop_filter_across_slices_enabled_flag : 1;
      uint32_t loop_filter_across_tiles_enabled_flag : 1;
      uint32_t pcm_loop_filter_disabled_flag : 1;
      uint32_t NoPicReorderingFlag : 1;
      uint32_t NoBiPredFlag : 1;
      uint32_t ReservedBits : 11;
    } bits;
    uint32_t value;
  } pic_fields;
  uint8_t sps_max_dec_pic_buffering_minus1;
  uint8_t bit_depth_luma_minus8;
  uint8_t bit_depth_chroma_minus8;
  uint8_t pcm_sample_bit_depth_luma_minus1;
  uint8_t pcm_sample_bit_depth_chroma_minus1;
  uint8_t log2_min_luma_coding_block_size_minus3;
  uint8_t log2_diff_max_min_luma_coding_block_size;
  uint8_t log2_min_transform_block_size_minus2;
  uint8_t log2_diff_max_min_transform_block_size;
  uint8_t log2_min_pcm_luma_coding_block_size_minus3;
  uint8_t log2_diff_max_min_pcm_luma_coding_block_size;
  uint8_t max_transform_hierarchy_depth_intra;
  uint8_t max_transform_hierarchy_depth_inter;
  int8_t init_qp_minus26;
  uint8_t diff_cu_qp_delta_depth;
  int8_t pps_cb_qp_offset;
  int8_t pps_cr_qp_offset;
  uint8_t log2_parallel_merge_level_minus2;
  uint8_t num_tile_columns_minus1;
  uint8_t num_tile_rows_minus1;
  uint16_t column_width_minus1[19];
  uint16_t row_height_minus1[21];
  union {
    struct {
      uint32_t lists_modification_present_flag : 1;
      uint32_t long_term_ref_pics_present_flag : 1;
      uint32_t sps_temporal_mvp_enabled_flag : 1;
      uint32_t cabac_init_present_flag : 1;
      uint32_t output_flag_present_flag : 1;
      uint32_t dependent_slice_segments_enabled_flag : 1;
      uint32_t pps_slice_chroma_qp_offsets_present_flag : 1;
      uint32_t sample_adaptive_offset_enabled_flag : 1;
      uint32_t deblocking_filter_override_enabled_flag : 1;
      uint32_t pps_disable_deblocking_filter_flag : 1;
      uint32_t slice_segment_header_extension_present_flag : 1;
      uint32_t RapPicFlag : 1;
      uint32_t IdrPicFlag : 1;
      uint32_t IntraPicFlag : 1;
      uint32_t ReservedBits : 18;
    } bits;
    uint32_t value;
  } slice_parsing_fields;
  uint8_t log2_max_pic_order_cnt_lsb_minus4;
  uint8_t num_short_term_ref_pic_sets;
  uint8_t num_long_term_ref_pic_sps;
  uint8_t num_ref_idx_l0_default_active_minus1;
  uint8_t num_ref_idx_l1_default_active_minus1;
  int8_t pps_beta_offset_div2;
  int8_t pps_tc_offset_div2;
  uint8_t num_extra_slice_header_bits;
  uint32_t st_rps_bits;
  uint32_t va_reserved[VA_PADDING_MEDIUM];
} VAPictureParameterBufferHEVC;

typedef struct _VASliceParameterBufferHEVC {
  uint32_t slice_data_size;
  uint32_t slice_data_offset;
  uint32_t slice_data_flag;
  uint32_t slice_data_byte_offset;
  uint32_t slice_segment_address;
  uint8_t RefPicList[2][15];
  union {
    struct {
      uint32_t LastSliceOfPic : 1;
      uint32_t dependent_slice_segment_flag : 1;
      uint32_t slice_type : 2;
      uint32_t color_plane_id : 2;
      uint32_t slice_sao_luma_flag : 1;
      uint32_t slice_sao_chroma_flag : 1;
      uint32_t mvd_l1_zero_flag : 1;
      uint32_t cabac_init_flag : 1;
      uint32_t slice_temporal_mvp_enabled_flag : 1;
      uint32_t slice_deblocking_filter_disabled_flag : 1;
      uint32_t collocated_from_l0_flag : 1;
      uint32_t slice_loop_filter_across_slices_enabled_flag : 1;
      uint32_t reserved : 18;
    } fields;
    uint32_t value;
  } LongSliceFlags;
  uint8_t collocated_ref_idx;
  uint8_t num_ref_idx_l0_active_minus1;
  uint8_t num_ref_idx_l1_active_minus1;
  int8_t slice_qp_delta;
  int8_t slice_cb_qp_offset;
  int8_t slice_cr_qp_offset;
  int8_t slice_beta_offset_div2;
  int8_t slice_tc_offset_div2;
  uint8_t luma_log2_weight_denom;
  int8_t delta_chroma_log2_weight_denom;
  int8_t delta_luma_weight_l0[15];
  int8_t luma_offset_l0[15];
  int8_t delta_chroma_weight_l0[15][2];
  int8_t ChromaOffsetL0[15][2];
  int8_t delta_luma_weight_l1[15];
  int8_t luma_offset_l1[15];
  int8_t delta_chroma_weight_l1[15][2];
  int8_t ChromaOffsetL1[15][2];
  uint8_t five_minus_max_num_merge_cand;
  uint16_t num_entry_point_offsets;
  uint16_t entry_offset_to_subset_array;
  uint16_t slice_data_num_emu_prevn_bytes;
  uint32_t va_reserved[VA_PADDING_LOW - 2];
} VASliceParameterBufferHEVC;

typedef void (*VAMessageCallback)(void* user_context, const char* message);

}  // extern "C"
#endif  // !MINIRTC_HAS_SYSTEM_VA_HEADERS

#else
#define MINIRTC_VAAPI_PLATFORM 0
#endif  // Linux desktop

namespace minirtc {

// Descriptor for zero-copy Linux DMA-BUF import into VA-API surfaces.
struct VaapiDmaBufFrame {
  int fd = -1;
  uint32_t width = 0;
  uint32_t height = 0;
  uint32_t fourcc = 0;          // e.g. VA_FOURCC_NV12 / VA_FOURCC_P010
  uint32_t object_size = 0;
  uint64_t drm_modifier = 0;    // DRM_FORMAT_MOD_LINEAR = 0
  uint32_t num_planes = 2;
  uint32_t offsets[4] = {0, 0, 0, 0};
  uint32_t pitches[4] = {0, 0, 0, 0};
};

struct VaapiProbeResult {
  bool library_loaded = false;
  bool drm_device_opened = false;
  bool initialized = false;
  std::string device_path;
  std::string vendor_string;
  int64_t probe_duration_us = 0;
  bool h264_encode = false;
  bool h265_encode = false;
  bool h265_10bit_encode = false;
  bool av1_encode = false;
  bool av1_10bit_encode = false;
  bool h264_decode = false;
  bool h265_decode = false;
  bool h265_10bit_decode = false;
  bool av1_decode = false;
  bool av1_10bit_decode = false;
};

#if MINIRTC_VAAPI_PLATFORM

struct VaapiFunctionTable {
  using FnVaGetDisplayDRM = VADisplay (*)(int fd);
  using FnVaInitialize = VAStatus (*)(VADisplay, int*, int*);
  using FnVaTerminate = VAStatus (*)(VADisplay);
  using FnVaQueryVendorString = const char* (*)(VADisplay);
  using FnVaErrorStr = const char* (*)(VAStatus);
  using FnVaMaxNumProfiles = int (*)(VADisplay);
  using FnVaQueryConfigProfiles = VAStatus (*)(VADisplay, VAProfile*, int*);
  using FnVaMaxNumEntrypoints = int (*)(VADisplay);
  using FnVaQueryConfigEntrypoints = VAStatus (*)(VADisplay, VAProfile,
                                                  VAEntrypoint*, int*);
  using FnVaGetConfigAttributes = VAStatus (*)(VADisplay, VAProfile,
                                               VAEntrypoint, VAConfigAttrib*,
                                               int);
  using FnVaCreateConfig = VAStatus (*)(VADisplay, VAProfile, VAEntrypoint,
                                        VAConfigAttrib*, int, VAConfigID*);
  using FnVaDestroyConfig = VAStatus (*)(VADisplay, VAConfigID);
  using FnVaCreateSurfaces = VAStatus (*)(VADisplay, unsigned int, unsigned int,
                                          unsigned int, VASurfaceID*,
                                          unsigned int, VASurfaceAttrib*,
                                          unsigned int);
  using FnVaDestroySurfaces = VAStatus (*)(VADisplay, VASurfaceID*, int);
  using FnVaSyncSurface = VAStatus (*)(VADisplay, VASurfaceID);
  using FnVaQuerySurfaceStatus = VAStatus (*)(VADisplay, VASurfaceID,
                                              VASurfaceStatus*);
  using FnVaCreateContext = VAStatus (*)(VADisplay, VAConfigID, int, int, int,
                                         VASurfaceID*, int, VAContextID*);
  using FnVaDestroyContext = VAStatus (*)(VADisplay, VAContextID);
  using FnVaCreateBuffer = VAStatus (*)(VADisplay, VAContextID, VABufferType,
                                        unsigned int, unsigned int, void*,
                                        VABufferID*);
  using FnVaMapBuffer = VAStatus (*)(VADisplay, VABufferID, void**);
  using FnVaUnmapBuffer = VAStatus (*)(VADisplay, VABufferID);
  using FnVaDestroyBuffer = VAStatus (*)(VADisplay, VABufferID);
  using FnVaBeginPicture = VAStatus (*)(VADisplay, VAContextID, VASurfaceID);
  using FnVaRenderPicture = VAStatus (*)(VADisplay, VAContextID, VABufferID*,
                                         int);
  using FnVaEndPicture = VAStatus (*)(VADisplay, VAContextID);
  using FnVaDeriveImage = VAStatus (*)(VADisplay, VASurfaceID, VAImage*);
  using FnVaCreateImage = VAStatus (*)(VADisplay, VAImageFormat*, int, int,
                                       VAImage*);
  using FnVaGetImage = VAStatus (*)(VADisplay, VASurfaceID, int, int,
                                    unsigned int, unsigned int, VAImageID);
  using FnVaPutImage = VAStatus (*)(VADisplay, VASurfaceID, VAImageID, int, int,
                                    unsigned int, unsigned int, int, int,
                                    unsigned int, unsigned int);
  using FnVaDestroyImage = VAStatus (*)(VADisplay, VAImageID);
  using FnVaQueryImageFormats = VAStatus (*)(VADisplay, VAImageFormat*, int*);
  using FnVaExportSurfaceHandle = VAStatus (*)(VADisplay, VASurfaceID, uint32_t,
                                               uint32_t, void*);
  using FnVaSetMsgCallback = VAMessageCallback (*)(VADisplay, VAMessageCallback,
                                                   void*);

  FnVaGetDisplayDRM vaGetDisplayDRM = nullptr;
  FnVaInitialize vaInitialize = nullptr;
  FnVaTerminate vaTerminate = nullptr;
  FnVaQueryVendorString vaQueryVendorString = nullptr;
  FnVaErrorStr vaErrorStr = nullptr;
  FnVaMaxNumProfiles vaMaxNumProfiles = nullptr;
  FnVaQueryConfigProfiles vaQueryConfigProfiles = nullptr;
  FnVaMaxNumEntrypoints vaMaxNumEntrypoints = nullptr;
  FnVaQueryConfigEntrypoints vaQueryConfigEntrypoints = nullptr;
  FnVaGetConfigAttributes vaGetConfigAttributes = nullptr;
  FnVaCreateConfig vaCreateConfig = nullptr;
  FnVaDestroyConfig vaDestroyConfig = nullptr;
  FnVaCreateSurfaces vaCreateSurfaces = nullptr;
  FnVaDestroySurfaces vaDestroySurfaces = nullptr;
  FnVaSyncSurface vaSyncSurface = nullptr;
  FnVaQuerySurfaceStatus vaQuerySurfaceStatus = nullptr;
  FnVaCreateContext vaCreateContext = nullptr;
  FnVaDestroyContext vaDestroyContext = nullptr;
  FnVaCreateBuffer vaCreateBuffer = nullptr;
  FnVaMapBuffer vaMapBuffer = nullptr;
  FnVaUnmapBuffer vaUnmapBuffer = nullptr;
  FnVaDestroyBuffer vaDestroyBuffer = nullptr;
  FnVaBeginPicture vaBeginPicture = nullptr;
  FnVaRenderPicture vaRenderPicture = nullptr;
  FnVaEndPicture vaEndPicture = nullptr;
  FnVaDeriveImage vaDeriveImage = nullptr;
  FnVaCreateImage vaCreateImage = nullptr;
  FnVaGetImage vaGetImage = nullptr;
  FnVaPutImage vaPutImage = nullptr;
  FnVaDestroyImage vaDestroyImage = nullptr;
  FnVaQueryImageFormats vaQueryImageFormats = nullptr;
  FnVaExportSurfaceHandle vaExportSurfaceHandle = nullptr;
  FnVaSetMsgCallback vaSetInfoCallback = nullptr;
  FnVaSetMsgCallback vaSetErrorCallback = nullptr;

  bool Complete() const {
    return vaGetDisplayDRM && vaInitialize && vaTerminate && vaMaxNumProfiles &&
           vaQueryConfigProfiles && vaMaxNumEntrypoints &&
           vaQueryConfigEntrypoints && vaGetConfigAttributes &&
           vaCreateConfig && vaDestroyConfig && vaCreateSurfaces &&
           vaDestroySurfaces && vaSyncSurface && vaCreateContext &&
           vaDestroyContext && vaCreateBuffer && vaMapBuffer && vaUnmapBuffer &&
           vaDestroyBuffer && vaBeginPicture && vaRenderPicture &&
           vaEndPicture && vaDeriveImage && vaCreateImage && vaGetImage &&
           vaPutImage && vaDestroyImage;
  }
};

struct VaapiDisplaySession {
  int drm_fd = -1;
  VADisplay display = nullptr;
  const VaapiFunctionTable* api = nullptr;
  std::string device_path;
  std::string vendor_string;

  VaapiDisplaySession() = default;
  VaapiDisplaySession(const VaapiDisplaySession&) = delete;
  VaapiDisplaySession& operator=(const VaapiDisplaySession&) = delete;
  VaapiDisplaySession(VaapiDisplaySession&& other) noexcept
      : drm_fd(other.drm_fd),
        display(other.display),
        api(other.api),
        device_path(std::move(other.device_path)),
        vendor_string(std::move(other.vendor_string)) {
    other.drm_fd = -1;
    other.display = nullptr;
    other.api = nullptr;
  }
  VaapiDisplaySession& operator=(VaapiDisplaySession&& other) noexcept {
    if (this != &other) {
      Reset();
      drm_fd = other.drm_fd;
      display = other.display;
      api = other.api;
      device_path = std::move(other.device_path);
      vendor_string = std::move(other.vendor_string);
      other.drm_fd = -1;
      other.display = nullptr;
      other.api = nullptr;
    }
    return *this;
  }
  ~VaapiDisplaySession() { Reset(); }

  void Reset() {
    if (display && api && api->vaTerminate) {
      api->vaTerminate(display);
    }
    display = nullptr;
    if (drm_fd >= 0) {
      ::close(drm_fd);
      drm_fd = -1;
    }
    api = nullptr;
  }

  bool Valid() const { return drm_fd >= 0 && display != nullptr && api != nullptr; }
};

class VaapiDynamicLoader {
 public:
  static VaapiDynamicLoader& Instance() {
    static VaapiDynamicLoader loader;
    return loader;
  }

  bool Available() const { return probe_.initialized; }
  const VaapiProbeResult& ProbeInfo() const { return probe_; }
  const VaapiFunctionTable& Api() const { return api_; }

  bool SupportsEncode(VideoCodecType codec, bool ten_bit = false) const {
    if (!probe_.initialized) return false;
    switch (codec) {
      case VideoCodecType::H264:
        return !ten_bit && probe_.h264_encode;
      case VideoCodecType::H265:
        return ten_bit ? probe_.h265_10bit_encode : probe_.h265_encode;
      case VideoCodecType::AV1:
        return ten_bit ? probe_.av1_10bit_encode : probe_.av1_encode;
    }
    return false;
  }

  bool SupportsDecode(VideoCodecType codec, bool ten_bit = false) const {
    if (!probe_.initialized) return false;
    switch (codec) {
      case VideoCodecType::H264:
        return !ten_bit && probe_.h264_decode;
      case VideoCodecType::H265:
        return ten_bit ? probe_.h265_10bit_decode : probe_.h265_decode;
      case VideoCodecType::AV1:
        return ten_bit ? probe_.av1_10bit_decode : probe_.av1_decode;
    }
    return false;
  }

  bool SelectEncodeConfig(VideoCodecType codec, bool ten_bit,
                          VAProfile* out_profile,
                          VAEntrypoint* out_entrypoint) const {
    if (!probe_.initialized || !out_profile || !out_entrypoint) return false;
    if (codec == VideoCodecType::H264 && !ten_bit && h264_enc_profile_ != VAProfileNone) {
      *out_profile = h264_enc_profile_;
      *out_entrypoint = h264_enc_ep_;
      return true;
    }
    if (codec == VideoCodecType::H265) {
      if (ten_bit && probe_.h265_10bit_encode) {
        *out_profile = VAProfileHEVCMain10;
        *out_entrypoint = h265_10bit_enc_ep_;
        return true;
      }
      if (!ten_bit && probe_.h265_encode) {
        *out_profile = VAProfileHEVCMain;
        *out_entrypoint = h265_enc_ep_;
        return true;
      }
    }
    if (codec == VideoCodecType::AV1 &&
        (ten_bit ? probe_.av1_10bit_encode : probe_.av1_encode)) {
      *out_profile = VAProfileAV1Profile0;
      *out_entrypoint = av1_enc_ep_;
      return true;
    }
    return false;
  }

  bool SelectDecodeProfile(VideoCodecType codec, bool ten_bit,
                           VAProfile* out_profile) const {
    if (!probe_.initialized || !out_profile) return false;
    if (codec == VideoCodecType::H264 && !ten_bit &&
        h264_dec_profile_ != VAProfileNone) {
      *out_profile = h264_dec_profile_;
      return true;
    }
    if (codec == VideoCodecType::H265) {
      if (ten_bit && probe_.h265_10bit_decode) {
        *out_profile = VAProfileHEVCMain10;
        return true;
      }
      if (!ten_bit && probe_.h265_decode) {
        *out_profile = VAProfileHEVCMain;
        return true;
      }
    }
    if (codec == VideoCodecType::AV1 &&
        (ten_bit ? probe_.av1_10bit_decode : probe_.av1_decode)) {
      *out_profile = VAProfileAV1Profile0;
      return true;
    }
    return false;
  }

  VaapiDisplaySession OpenDisplaySession() const {
    VaapiDisplaySession session;
    if (!probe_.initialized || probe_.device_path.empty()) return session;
    int fd = ::open(probe_.device_path.c_str(), O_RDWR | O_CLOEXEC);
    if (fd < 0) return session;
    VADisplay dpy = api_.vaGetDisplayDRM(fd);
    if (!dpy) {
      ::close(fd);
      return session;
    }
    SilenceCallbacks(api_, dpy);
    int major = 0, minor = 0;
    if (api_.vaInitialize(dpy, &major, &minor) != VA_STATUS_SUCCESS) {
      api_.vaTerminate(dpy);
      ::close(fd);
      return session;
    }
    session.drm_fd = fd;
    session.display = dpy;
    session.api = &api_;
    session.device_path = probe_.device_path;
    session.vendor_string = probe_.vendor_string;
    return session;
  }

  // Deterministic probe helper for unit tests and custom library/device paths.
  static VaapiProbeResult ProbeCustomPaths(const char* libva_path,
                                           const char* libva_drm_path,
                                           const char* drm_device_path) {
    const auto t0 = std::chrono::steady_clock::now();
    VaapiProbeResult result;
    void* va_handle = nullptr;
    void* drm_handle = nullptr;
    VaapiFunctionTable api;
    if (LoadLibraries(libva_path, libva_drm_path, &va_handle, &drm_handle,
                      &api)) {
      result.library_loaded = true;
      if (drm_device_path && *drm_device_path) {
        int fd = ::open(drm_device_path, O_RDWR | O_CLOEXEC);
        if (fd >= 0) {
          result.drm_device_opened = true;
          result.device_path = drm_device_path;
          VADisplay dpy = api.vaGetDisplayDRM(fd);
          if (dpy) {
            SilenceCallbacks(api, dpy);
            int maj = 0, min = 0;
            if (api.vaInitialize(dpy, &maj, &min) == VA_STATUS_SUCCESS) {
              result.initialized = true;
              if (api.vaQueryVendorString) {
                if (const char* v = api.vaQueryVendorString(dpy)) {
                  result.vendor_string = v;
                }
              }
              api.vaTerminate(dpy);
            } else {
              api.vaTerminate(dpy);
            }
          }
          ::close(fd);
        }
      }
    }
    if (drm_handle) ::dlclose(drm_handle);
    if (va_handle) ::dlclose(va_handle);
    result.probe_duration_us =
        std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - t0)
            .count();
    return result;
  }

  static bool ImportDmaBufSurface(const VaapiFunctionTable& api,
                                  VADisplay display,
                                  const VaapiDmaBufFrame& dmabuf,
                                  VASurfaceID* out_surface) {
    if (!out_surface || !display || !api.vaCreateSurfaces || dmabuf.fd < 0 ||
        dmabuf.width < 2 || dmabuf.height < 2) {
      return false;
    }
    *out_surface = VA_INVALID_SURFACE;
    const uint32_t fourcc = dmabuf.fourcc ? dmabuf.fourcc : VA_FOURCC_NV12;
    const uint32_t rt_format =
        (fourcc == VA_FOURCC_P010) ? VA_RT_FORMAT_YUV420_10 : VA_RT_FORMAT_YUV420;

    VADRMPRIMESurfaceDescriptor desc{};
    desc.fourcc = fourcc;
    desc.width = dmabuf.width;
    desc.height = dmabuf.height;
    desc.num_objects = 1;
    desc.objects[0].fd = dmabuf.fd;
    desc.objects[0].size =
        dmabuf.object_size
            ? dmabuf.object_size
            : (fourcc == VA_FOURCC_P010
                   ? (dmabuf.width * dmabuf.height * 3u)
                   : (dmabuf.width * dmabuf.height * 3u / 2u));
    desc.objects[0].drm_format_modifier = dmabuf.drm_modifier;
    desc.num_layers = 1;
    desc.layers[0].drm_format = fourcc;
    desc.layers[0].num_planes = std::min<uint32_t>(
        std::max<uint32_t>(1u, dmabuf.num_planes), 4u);
    for (uint32_t p = 0; p < desc.layers[0].num_planes; ++p) {
      desc.layers[0].object_index[p] = 0;
      desc.layers[0].offset[p] = dmabuf.offsets[p];
      desc.layers[0].pitch[p] =
          dmabuf.pitches[p] ? dmabuf.pitches[p] : dmabuf.width;
    }

    VASurfaceAttrib attribs[2]{};
    attribs[0].type = VASurfaceAttribMemoryType;
    attribs[0].flags = VA_SURFACE_ATTRIB_SETTABLE;
    attribs[0].value.type = VAGenericValueTypeInteger;
    attribs[0].value.value.i =
        static_cast<int32_t>(VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2);

    attribs[1].type = VASurfaceAttribExternalBufferDescriptor;
    attribs[1].flags = VA_SURFACE_ATTRIB_SETTABLE;
    attribs[1].value.type = VAGenericValueTypePointer;
    attribs[1].value.value.p = &desc;

    return api.vaCreateSurfaces(display, rt_format, dmabuf.width, dmabuf.height,
                                out_surface, 1, attribs, 2) == VA_STATUS_SUCCESS &&
           *out_surface != VA_INVALID_SURFACE;
  }

  static bool UploadNv12ToSurface(const VaapiFunctionTable& api,
                                  VADisplay display, VASurfaceID surface,
                                  const uint8_t* y_src, uint32_t y_stride,
                                  const uint8_t* uv_src, uint32_t uv_stride,
                                  uint32_t width, uint32_t height) {
    if (!display || surface == VA_INVALID_SURFACE || !y_src || !uv_src ||
        width < 2 || height < 2) {
      return false;
    }
    VAImage image{};
    image.image_id = VA_INVALID_ID;
    bool derived = false;
    if (api.vaDeriveImage(display, surface, &image) == VA_STATUS_SUCCESS) {
      if (image.format.fourcc == VA_FOURCC_NV12 && image.num_planes >= 2) {
        derived = true;
      } else {
        api.vaDestroyImage(display, image.image_id);
        image = {};
        image.image_id = VA_INVALID_ID;
      }
    }
    if (!derived) {
      VAImageFormat fmt{};
      fmt.fourcc = VA_FOURCC_NV12;
      fmt.bits_per_pixel = 12;
      if (api.vaCreateImage(display, &fmt, static_cast<int>(width),
                            static_cast<int>(height),
                            &image) != VA_STATUS_SUCCESS) {
        return false;
      }
    }

    void* mapped = nullptr;
    bool ok = false;
    if (api.vaMapBuffer(display, image.buf, &mapped) == VA_STATUS_SUCCESS &&
        mapped) {
      auto* base = static_cast<uint8_t*>(mapped);
      uint8_t* dst_y = base + image.offsets[0];
      uint8_t* dst_uv = base + image.offsets[1];
      const uint32_t dst_y_pitch = image.pitches[0];
      const uint32_t dst_uv_pitch = image.pitches[1];
      if (dst_y_pitch >= width && dst_uv_pitch >= width) {
        for (uint32_t r = 0; r < height; ++r) {
          std::memcpy(dst_y + static_cast<size_t>(r) * dst_y_pitch,
                      y_src + static_cast<size_t>(r) * y_stride, width);
        }
        const uint32_t uv_h = height / 2u;
        for (uint32_t r = 0; r < uv_h; ++r) {
          std::memcpy(dst_uv + static_cast<size_t>(r) * dst_uv_pitch,
                      uv_src + static_cast<size_t>(r) * uv_stride, width);
        }
        ok = true;
      }
      api.vaUnmapBuffer(display, image.buf);
    }
    if (ok && !derived) {
      ok = api.vaPutImage(display, surface, image.image_id, 0, 0, width, height,
                          0, 0, width, height) == VA_STATUS_SUCCESS;
    }
    api.vaDestroyImage(display, image.image_id);
    return ok;
  }

  static bool DownloadSurfaceToNv12(const VaapiFunctionTable& api,
                                    VADisplay display, VASurfaceID surface,
                                    uint32_t width, uint32_t height,
                                    uint8_t* dst_y, uint32_t dst_y_stride,
                                    uint8_t* dst_uv, uint32_t dst_uv_stride) {
    if (!display || surface == VA_INVALID_SURFACE || !dst_y || !dst_uv ||
        width < 2 || height < 2) {
      return false;
    }
    VAImage image{};
    image.image_id = VA_INVALID_ID;
    bool derived = false;
    if (api.vaDeriveImage(display, surface, &image) == VA_STATUS_SUCCESS) {
      if (image.format.fourcc == VA_FOURCC_NV12 && image.num_planes >= 2) {
        derived = true;
      } else {
        api.vaDestroyImage(display, image.image_id);
        image = {};
        image.image_id = VA_INVALID_ID;
      }
    }
    if (!derived) {
      VAImageFormat fmt{};
      fmt.fourcc = VA_FOURCC_NV12;
      fmt.bits_per_pixel = 12;
      if (api.vaCreateImage(display, &fmt, static_cast<int>(width),
                            static_cast<int>(height),
                            &image) != VA_STATUS_SUCCESS) {
        return false;
      }
      if (api.vaGetImage(display, surface, 0, 0, width, height,
                         image.image_id) != VA_STATUS_SUCCESS) {
        api.vaDestroyImage(display, image.image_id);
        return false;
      }
    }

    void* mapped = nullptr;
    bool ok = false;
    if (api.vaMapBuffer(display, image.buf, &mapped) == VA_STATUS_SUCCESS &&
        mapped) {
      const auto* base = static_cast<const uint8_t*>(mapped);
      const uint8_t* src_y = base + image.offsets[0];
      const uint8_t* src_uv = base + image.offsets[1];
      const uint32_t src_y_pitch = image.pitches[0];
      const uint32_t src_uv_pitch = image.pitches[1];
      if (src_y_pitch >= width && src_uv_pitch >= width) {
        for (uint32_t r = 0; r < height; ++r) {
          std::memcpy(dst_y + static_cast<size_t>(r) * dst_y_stride,
                      src_y + static_cast<size_t>(r) * src_y_pitch, width);
        }
        const uint32_t uv_h = height / 2u;
        for (uint32_t r = 0; r < uv_h; ++r) {
          std::memcpy(dst_uv + static_cast<size_t>(r) * dst_uv_stride,
                      src_uv + static_cast<size_t>(r) * src_uv_pitch, width);
        }
        ok = true;
      }
      api.vaUnmapBuffer(display, image.buf);
    }
    api.vaDestroyImage(display, image.image_id);
    return ok;
  }

 private:
  static void QuietCallback(void*, const char*) {}

  static void SilenceCallbacks(const VaapiFunctionTable& api, VADisplay dpy) {
    if (api.vaSetInfoCallback) api.vaSetInfoCallback(dpy, &QuietCallback, nullptr);
    if (api.vaSetErrorCallback) api.vaSetErrorCallback(dpy, &QuietCallback, nullptr);
  }

  template <typename Fn>
  static bool LoadSym(void* handle, const char* name, Fn* out) {
    *out = reinterpret_cast<Fn>(::dlsym(handle, name));
    return *out != nullptr;
  }

  static bool LoadLibraries(const char* libva_override,
                            const char* libva_drm_override, void** out_va,
                            void** out_drm, VaapiFunctionTable* out_api) {
    *out_va = nullptr;
    *out_drm = nullptr;
    const char* va_names[] = {
        libva_override ? libva_override : "libva.so.2",
        libva_override ? nullptr : "libva.so",
    };
    for (const char* name : va_names) {
      if (!name) continue;
      *out_va = ::dlopen(name, RTLD_LAZY | RTLD_LOCAL);
      if (*out_va) break;
    }
    if (!*out_va) return false;

    const char* drm_names[] = {
        libva_drm_override ? libva_drm_override : "libva-drm.so.2",
        libva_drm_override ? nullptr : "libva-drm.so",
    };
    for (const char* name : drm_names) {
      if (!name) continue;
      *out_drm = ::dlopen(name, RTLD_LAZY | RTLD_LOCAL);
      if (*out_drm) break;
    }
    if (!*out_drm) {
      ::dlclose(*out_va);
      *out_va = nullptr;
      return false;
    }

    auto& a = *out_api;
    LoadSym(*out_drm, "vaGetDisplayDRM", &a.vaGetDisplayDRM);
    LoadSym(*out_va, "vaInitialize", &a.vaInitialize);
    LoadSym(*out_va, "vaTerminate", &a.vaTerminate);
    LoadSym(*out_va, "vaQueryVendorString", &a.vaQueryVendorString);
    LoadSym(*out_va, "vaErrorStr", &a.vaErrorStr);
    LoadSym(*out_va, "vaMaxNumProfiles", &a.vaMaxNumProfiles);
    LoadSym(*out_va, "vaQueryConfigProfiles", &a.vaQueryConfigProfiles);
    LoadSym(*out_va, "vaMaxNumEntrypoints", &a.vaMaxNumEntrypoints);
    LoadSym(*out_va, "vaQueryConfigEntrypoints", &a.vaQueryConfigEntrypoints);
    LoadSym(*out_va, "vaGetConfigAttributes", &a.vaGetConfigAttributes);
    LoadSym(*out_va, "vaCreateConfig", &a.vaCreateConfig);
    LoadSym(*out_va, "vaDestroyConfig", &a.vaDestroyConfig);
    LoadSym(*out_va, "vaCreateSurfaces", &a.vaCreateSurfaces);
    LoadSym(*out_va, "vaDestroySurfaces", &a.vaDestroySurfaces);
    LoadSym(*out_va, "vaSyncSurface", &a.vaSyncSurface);
    LoadSym(*out_va, "vaQuerySurfaceStatus", &a.vaQuerySurfaceStatus);
    LoadSym(*out_va, "vaCreateContext", &a.vaCreateContext);
    LoadSym(*out_va, "vaDestroyContext", &a.vaDestroyContext);
    LoadSym(*out_va, "vaCreateBuffer", &a.vaCreateBuffer);
    LoadSym(*out_va, "vaMapBuffer", &a.vaMapBuffer);
    LoadSym(*out_va, "vaUnmapBuffer", &a.vaUnmapBuffer);
    LoadSym(*out_va, "vaDestroyBuffer", &a.vaDestroyBuffer);
    LoadSym(*out_va, "vaBeginPicture", &a.vaBeginPicture);
    LoadSym(*out_va, "vaRenderPicture", &a.vaRenderPicture);
    LoadSym(*out_va, "vaEndPicture", &a.vaEndPicture);
    LoadSym(*out_va, "vaDeriveImage", &a.vaDeriveImage);
    LoadSym(*out_va, "vaCreateImage", &a.vaCreateImage);
    LoadSym(*out_va, "vaGetImage", &a.vaGetImage);
    LoadSym(*out_va, "vaPutImage", &a.vaPutImage);
    LoadSym(*out_va, "vaDestroyImage", &a.vaDestroyImage);
    LoadSym(*out_va, "vaQueryImageFormats", &a.vaQueryImageFormats);
    LoadSym(*out_va, "vaExportSurfaceHandle", &a.vaExportSurfaceHandle);
    LoadSym(*out_va, "vaSetInfoCallback", &a.vaSetInfoCallback);
    LoadSym(*out_va, "vaSetErrorCallback", &a.vaSetErrorCallback);

    if (!a.Complete()) {
      ::dlclose(*out_drm);
      ::dlclose(*out_va);
      *out_drm = nullptr;
      *out_va = nullptr;
      a = {};
      return false;
    }
    return true;
  }

  VaapiDynamicLoader() {
    const auto t0 = std::chrono::steady_clock::now();
    if (const char* disabled = std::getenv("MINIRTC_DISABLE_VAAPI");
        disabled && disabled[0] == '1') {
      probe_.probe_duration_us =
          std::chrono::duration_cast<std::chrono::microseconds>(
              std::chrono::steady_clock::now() - t0)
              .count();
      return;
    }

    if (!LoadLibraries(nullptr, nullptr, &libva_handle_, &libva_drm_handle_,
                       &api_)) {
      probe_.probe_duration_us =
          std::chrono::duration_cast<std::chrono::microseconds>(
              std::chrono::steady_clock::now() - t0)
              .count();
      return;
    }
    probe_.library_loaded = true;

    std::vector<std::string> candidates;
    if (const char* override_dev = std::getenv("MINIRTC_VAAPI_DRM_DEVICE");
        override_dev && *override_dev) {
      candidates.emplace_back(override_dev);
    } else {
      for (int idx = 128; idx <= 135; ++idx) {
        candidates.push_back("/dev/dri/renderD" + std::to_string(idx));
      }
    }

    for (const auto& path : candidates) {
      int fd = ::open(path.c_str(), O_RDWR | O_CLOEXEC);
      if (fd < 0) continue;
      probe_.drm_device_opened = true;
      VADisplay dpy = api_.vaGetDisplayDRM(fd);
      if (!dpy) {
        ::close(fd);
        continue;
      }
      SilenceCallbacks(api_, dpy);
      int major = 0, minor = 0;
      if (api_.vaInitialize(dpy, &major, &minor) != VA_STATUS_SUCCESS) {
        api_.vaTerminate(dpy);
        ::close(fd);
        continue;
      }
      probe_.initialized = true;
      probe_.device_path = path;
      if (api_.vaQueryVendorString) {
        if (const char* v = api_.vaQueryVendorString(dpy)) {
          probe_.vendor_string = v;
        }
      }
      QueryCapabilities(dpy);
      api_.vaTerminate(dpy);
      ::close(fd);
      break;
    }

    probe_.probe_duration_us =
        std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - t0)
            .count();
    if (probe_.initialized) {
      LOG_INFO_IF_CONFIGURED(
          "VA-API loaded dynamically on {} [{}] in {} us "
          "(enc: H264={} H265={} H265_10={} AV1={}; dec: H264={} H265={} "
          "H265_10={} AV1={})",
          probe_.device_path, probe_.vendor_string, probe_.probe_duration_us,
          probe_.h264_encode, probe_.h265_encode, probe_.h265_10bit_encode,
          probe_.av1_encode, probe_.h264_decode, probe_.h265_decode,
          probe_.h265_10bit_decode, probe_.av1_decode);
    }
  }

  ~VaapiDynamicLoader() {
    if (libva_drm_handle_) ::dlclose(libva_drm_handle_);
    if (libva_handle_) ::dlclose(libva_handle_);
  }

  void QueryCapabilities(VADisplay dpy) {
    const int max_profiles = api_.vaMaxNumProfiles(dpy);
    const int max_entrypoints = api_.vaMaxNumEntrypoints(dpy);
    if (max_profiles <= 0 || max_entrypoints <= 0) return;

    std::vector<VAProfile> profiles(static_cast<size_t>(max_profiles));
    int num_profiles = 0;
    if (api_.vaQueryConfigProfiles(dpy, profiles.data(), &num_profiles) !=
        VA_STATUS_SUCCESS) {
      return;
    }
    profiles.resize(static_cast<size_t>(std::max(0, num_profiles)));
    std::vector<VAEntrypoint> eps(static_cast<size_t>(max_entrypoints));

    auto supports_rt = [&](VAProfile prof, VAEntrypoint ep,
                           uint32_t required_rt) -> bool {
      VAConfigAttrib attr{VAConfigAttribRTFormat, 0};
      if (api_.vaGetConfigAttributes(dpy, prof, ep, &attr, 1) !=
          VA_STATUS_SUCCESS) {
        return false;
      }
      return attr.value != VA_ATTRIB_NOT_SUPPORTED &&
             (attr.value & required_rt) != 0;
    };

    for (VAProfile prof : profiles) {
      int num_eps = 0;
      if (api_.vaQueryConfigEntrypoints(dpy, prof, eps.data(), &num_eps) !=
          VA_STATUS_SUCCESS) {
        continue;
      }
      bool has_vld = false;
      bool has_enc = false;
      bool has_enc_lp = false;
      for (int i = 0; i < num_eps; ++i) {
        if (eps[i] == VAEntrypointVLD) has_vld = true;
        if (eps[i] == VAEntrypointEncSlice) has_enc = true;
        if (eps[i] == VAEntrypointEncSliceLP) has_enc_lp = true;
      }
      const VAEntrypoint best_enc_ep =
          has_enc_lp ? VAEntrypointEncSliceLP : VAEntrypointEncSlice;
      const bool any_enc = has_enc || has_enc_lp;

      if (prof == VAProfileH264Main || prof == VAProfileH264High ||
          prof == VAProfileH264ConstrainedBaseline) {
        if (any_enc && supports_rt(prof, best_enc_ep, VA_RT_FORMAT_YUV420)) {
          probe_.h264_encode = true;
          // Prefer High -> Main -> ConstrainedBaseline.
          if (h264_enc_profile_ == VAProfileNone || prof == VAProfileH264High ||
              (prof == VAProfileH264Main &&
               h264_enc_profile_ == VAProfileH264ConstrainedBaseline)) {
            h264_enc_profile_ = prof;
            h264_enc_ep_ = best_enc_ep;
          }
        }
        if (has_vld && supports_rt(prof, VAEntrypointVLD, VA_RT_FORMAT_YUV420)) {
          probe_.h264_decode = true;
          if (h264_dec_profile_ == VAProfileNone || prof == VAProfileH264High ||
              (prof == VAProfileH264Main &&
               h264_dec_profile_ == VAProfileH264ConstrainedBaseline)) {
            h264_dec_profile_ = prof;
          }
        }
      } else if (prof == VAProfileHEVCMain) {
        if (any_enc && supports_rt(prof, best_enc_ep, VA_RT_FORMAT_YUV420)) {
          probe_.h265_encode = true;
          h265_enc_ep_ = best_enc_ep;
        }
        if (has_vld && supports_rt(prof, VAEntrypointVLD, VA_RT_FORMAT_YUV420)) {
          probe_.h265_decode = true;
        }
      } else if (prof == VAProfileHEVCMain10) {
        if (any_enc &&
            supports_rt(prof, best_enc_ep, VA_RT_FORMAT_YUV420_10)) {
          probe_.h265_10bit_encode = true;
          h265_10bit_enc_ep_ = best_enc_ep;
        }
        if (has_vld &&
            supports_rt(prof, VAEntrypointVLD, VA_RT_FORMAT_YUV420_10)) {
          probe_.h265_10bit_decode = true;
        }
      } else if (prof == VAProfileAV1Profile0) {
        if (any_enc && supports_rt(prof, best_enc_ep, VA_RT_FORMAT_YUV420)) {
          probe_.av1_encode = true;
          av1_enc_ep_ = best_enc_ep;
          if (supports_rt(prof, best_enc_ep, VA_RT_FORMAT_YUV420_10)) {
            probe_.av1_10bit_encode = true;
          }
        }
        if (has_vld && supports_rt(prof, VAEntrypointVLD, VA_RT_FORMAT_YUV420)) {
          probe_.av1_decode = true;
          if (supports_rt(prof, VAEntrypointVLD, VA_RT_FORMAT_YUV420_10)) {
            probe_.av1_10bit_decode = true;
          }
        }
      }
    }
  }

  void* libva_handle_ = nullptr;
  void* libva_drm_handle_ = nullptr;
  VaapiFunctionTable api_;
  VaapiProbeResult probe_;
  VAProfile h264_enc_profile_ = VAProfileNone;
  VAEntrypoint h264_enc_ep_ = VAEntrypointEncSlice;
  VAProfile h264_dec_profile_ = VAProfileNone;
  VAEntrypoint h265_enc_ep_ = VAEntrypointEncSlice;
  VAEntrypoint h265_10bit_enc_ep_ = VAEntrypointEncSlice;
  VAEntrypoint av1_enc_ep_ = VAEntrypointEncSlice;
};

#else  // !MINIRTC_VAAPI_PLATFORM

class VaapiDynamicLoader {
 public:
  static VaapiDynamicLoader& Instance() {
    static VaapiDynamicLoader loader;
    return loader;
  }
  bool Available() const { return false; }
  const VaapiProbeResult& ProbeInfo() const { return probe_; }
  bool SupportsEncode(VideoCodecType, bool = false) const { return false; }
  bool SupportsDecode(VideoCodecType, bool = false) const { return false; }
  static VaapiProbeResult ProbeCustomPaths(const char*, const char*,
                                           const char*) {
    return {};
  }

 private:
  VaapiProbeResult probe_;
};

#endif  // MINIRTC_VAAPI_PLATFORM

}  // namespace minirtc

#endif
