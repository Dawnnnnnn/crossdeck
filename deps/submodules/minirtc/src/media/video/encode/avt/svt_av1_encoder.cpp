#include "svt_av1_encoder.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <limits>
#include <new>
#include <thread>

#include "libyuv.h"
#include "log.h"

// #define SAVE_RECEIVED_NV12_STREAM
// #define SAVE_ENCODED_AV1_STREAM

namespace minirtc {
namespace {

constexpr int64_t kSevereBitrateDropKeyFrameIntervalMs = 2000;
constexpr int64_t kMaterialBitrateChangeKeyFrameIntervalMs = 5000;
constexpr int kMaxSvtBitrateBps = 100'000'000;

bool ShouldForceBitrateChangeKeyFrame(int applied_bitrate, int target_bitrate,
                                      int64_t elapsed_ms) {
  if (applied_bitrate <= 0 || target_bitrate == applied_bitrate) return false;
  // Severe congestion drop (>=50% reduction): react promptly after 2s.
  if (static_cast<int64_t>(target_bitrate) * 2 <= applied_bitrate) {
    return elapsed_ms >= kSevereBitrateDropKeyFrameIntervalMs;
  }
  // Ignore small BWE fluctuations (<20%) so software AV1 does not stall every
  // couple seconds emitting expensive IDR frames.
  const int64_t diff = std::abs(static_cast<int64_t>(target_bitrate) - applied_bitrate);
  if (diff * 5 < applied_bitrate) return false;
  return elapsed_ms >= kMaterialBitrateChangeKeyFrameIntervalMs;
}

}  // namespace

SvtAv1Encoder::SvtAv1Encoder(std::shared_ptr<SystemClock> clock)
    : clock_(clock) {}

SvtAv1Encoder::~SvtAv1Encoder() {
#ifdef SAVE_RECEIVED_NV12_STREAM
  if (file_nv12_) {
    fflush(file_nv12_);
    fclose(file_nv12_);
    file_nv12_ = nullptr;
  }
#endif

#ifdef SAVE_ENCODED_AV1_STREAM
  if (file_av1_) {
    fflush(file_av1_);
    fclose(file_av1_);
    file_av1_ = nullptr;
  }
#endif
  Release();
}

void SvtAv1Encoder::Release() {
  pending_capture_timestamps_.clear();
  if (svt_av1_encoder_) {
    EbBufferHeaderType stream_header_buffer{};
    stream_header_buffer.pic_type = EB_AV1_INVALID_PICTURE;
    stream_header_buffer.flags = EB_BUFFERFLAG_EOS;
    svt_av1_enc_send_picture(svt_av1_encoder_, &stream_header_buffer);
    svt_av1_enc_deinit(svt_av1_encoder_);
    svt_av1_enc_deinit_handle(svt_av1_encoder_);
    svt_av1_encoder_ = nullptr;
  }
}

int SvtAv1Encoder::Init(const MediaCodecConfig& config) {
  const auto [width, height] = PrepareEncodeResolution(config.init_width, config.init_height);
  if (width == 0) return -1;
  frame_width_ = width;
  frame_height_ = height;
  max_bitrate_ = config.max_bitrate;
  target_bitrate_ =
      ClampEncoderTargetBitrate(config.average_bitrate, max_bitrate_);
  max_fps_ = config.max_frame_rate;
  level_ = config.av1_level;
  key_frame_interval_ = config.key_frame_interval;
  max_payload_size_ = config.max_payload_size;
  video_content_type_ = config.video_content_type;
  video_degradation_preference_ = config.video_degradation_preference;

#ifdef SAVE_RECEIVED_NV12_STREAM
  nv12_file_name_ = "received_nv12_stream_" +
                    std::to_string(reinterpret_cast<uintptr_t>(this)) + ".yuv";
  file_nv12_ = fopen(nv12_file_name_.c_str(), "w+b");
  if (!file_nv12_) {
    LOG_ERROR("Fail to open {}", nv12_file_name_.c_str());
  }
#endif

#ifdef SAVE_ENCODED_AV1_STREAM
  av1_file_name_ = "encoded_h264_stream_" +
                   std::to_string(reinterpret_cast<uintptr_t>(this)) + ".ivf";
  file_av1_ = fopen(av1_file_name_.c_str(), "w+b");
  if (!file_av1_) {
    LOG_ERROR("Fail to open {}", av1_file_name_.c_str());
  }
#endif
  return Reconfigure(frame_width_, frame_height_);
}

int SvtAv1Encoder::Reconfigure(uint32_t frame_width, uint32_t frame_height) {
  Release();
  EbSvtAv1EncConfiguration config{};
  EbErrorType ret = svt_av1_enc_init_handle(&svt_av1_encoder_, &config);
  if (ret != EB_ErrorNone) {
    LOG_ERROR("Fail to init svt_av1_encoder_");
    return -1;
  }

  // Set default config
  frame_width_ = frame_width;
  frame_height_ = frame_height;
  config.source_width = frame_width_;
  config.source_height = frame_height_;
  config.encoder_color_format = EB_YUV420;
  config.encoder_bit_depth = 8;
  config.frame_rate_numerator = max_fps_;
  config.frame_rate_denominator = 1;
  // SVT-AV1 3.x rejects AQ=0 with CBR. Keep the library's supported AQ
  // configuration for this single-pass, low-delay encoder under either policy.
  config.rate_control_mode = SVT_AV1_RC_MODE_CBR;
  config.pred_structure = SVT_AV1_PRED_LOW_DELAY_B;
  config.look_ahead_distance = 0;
  config.hierarchical_levels = 0;
  config.enable_dg = false;
  config.scene_change_detection = 0;
  config.enable_tf = 0;
  config.enable_overlays = false;
  config.enable_tpl_la = 0;
  config.recode_loop = 0;
  config.cdef_level = 0;
  config.enable_restoration_filtering = 0;
  config.enable_mfmv = 0;
  config.fast_decode = 2;
  // Partition high-res frames into tiles so both SVT-AV1 and multi-threaded
  // zero-delay decoders (dav1d max_frame_delay=1 / HW decoders) scale across
  // cores without dropping below 256px tile dimensions on small frames.
  config.tile_columns = frame_width_ >= 1280 ? 2 : (frame_width_ >= 640 ? 1 : 0);
  config.tile_rows = frame_height_ >= 720 ? 1 : 0;
  config.target_bit_rate = target_bitrate_;
  config.over_shoot_pct =
      EncoderOvershootPercent(target_bitrate_, max_bitrate_);
  config.starting_buffer_level_ms = 60;
  config.optimal_buffer_level_ms = 60;
  config.maximum_buffer_size_ms = 120;
  config.max_qp_allowed = 60;
  config.min_qp_allowed = 10;
  config.intra_period_length = key_frame_interval_;
  // Content-adaptive screen content mode (2) avoids forcing expensive IntraBC
  // hash searches across full-motion video/game streams while keeping text crisp.
  config.screen_content_mode =
      video_content_type_ == MiniRtcVideoContentTypeScreenContent ? 2 : 0;
  // config.intra_refresh_type = SVT_AV1_KF_REFRESH;
  if (level_.number) {
    config.level = level_.number;
    config.frame_rate_numerator = level_.FrameRate(frame_width_, frame_height_, max_fps_);
  } else {
    config.level = max_fps_ > 60 ? 0 : 52;
  }
  // Real-time screen content and Balanced/MaintainFrameRate streaming use
  // the fast low-latency preset to avoid multi-frame software encode backlog.
  const bool prefer_speed =
      video_content_type_ == MiniRtcVideoContentTypeScreenContent ||
      video_degradation_preference_ !=
          MiniRtcVideoDegradationPreferenceMaintainResolution;
  config.enc_mode = prefer_speed ? ENC_M10 : ENC_M8;
  // config.qp = 63;
  // config.sframe_dist = key_frame_interval_;

  ret = svt_av1_enc_set_parameter(svt_av1_encoder_, &config);
  if (ret != EB_ErrorNone) {
    LOG_ERROR("svt_av1_enc_set_parameter failed, return {}",
              static_cast<int>(ret));
    svt_av1_enc_deinit_handle(svt_av1_encoder_);
    svt_av1_encoder_ = nullptr;
    return -1;
  }

  ret = svt_av1_enc_init(svt_av1_encoder_);
  if (ret != EB_ErrorNone) {
    LOG_ERROR("svt_av1_enc_init failed, return {}", static_cast<int>(ret));
    svt_av1_enc_deinit_handle(svt_av1_encoder_);
    svt_av1_encoder_ = nullptr;
    return -1;
  }

  // A reconfigured SVT instance starts a new coded sequence. Make the
  // requirement explicit and restart the periodic key-frame interval.
  applied_bitrate_ = target_bitrate_;
  force_idr_ = true;
  seq_ = 0;

  return 0;
}

int SvtAv1Encoder::Encode(
    const RawFrame& raw_frame,
    std::function<int(const EncodedFrame& encoded_frame)> on_encoded_image) {
  const auto width = raw_frame.Width();
  const auto height = raw_frame.Height();
  size_t frame_size = 0;
  if (!raw_frame.Buffer() || !GetNv12FrameSize(width, height, &frame_size) ||
      raw_frame.Size() < frame_size ||
      frame_size > std::numeric_limits<uint32_t>::max()) {
    return -1;
  }
  const size_t pixels = static_cast<size_t>(width) * height;
  const size_t chroma_bytes = frame_size - pixels;
  if (chroma_planes_capacity_ < chroma_bytes) {
    std::unique_ptr<uint8_t[]> buffer(new (std::nothrow) uint8_t[chroma_bytes]);
    if (!buffer) return -1;
    chroma_planes_ = std::move(buffer);
    chroma_planes_capacity_ = chroma_bytes;
  }

  if (!svt_av1_encoder_ || width != frame_width_ || height != frame_height_) {
    const auto size = PrepareEncodeResolution(width, height);
    if (size.first != int(width) || size.second != int(height)) return -1;
    if (ResetEncodeResolution(width, height) != 0) {
      return -1;
    }
  }

#ifdef SAVE_RECEIVED_NV12_STREAM
  fwrite(raw_frame.Buffer(), 1, raw_frame.Size(), file_nv12_);
#endif

  EbSvtIOFormat picture{};
  // Both layouts use contiguous Y rows with stride equal to width. SVT copies
  // the input during send_picture() while raw_frame is alive. Its C API takes
  // a mutable pointer, but reads the source plane. Only UV needs staging.
  picture.luma = const_cast<uint8_t*>(raw_frame.Buffer());
  picture.cb = chroma_planes_.get();
  picture.cr = picture.cb + pixels / 4;
  picture.y_stride = width;
  picture.cb_stride = picture.cr_stride = width / 2;
  libyuv::SplitUVPlane(raw_frame.Buffer() + pixels, width, picture.cb, width / 2,
                       picture.cr, width / 2, width / 2, height / 2);

  const int64_t input_capture_ts = raw_frame.CapturedTimestamp();
  EbBufferHeaderType input{};
  input.size = sizeof(input);
  input.p_buffer = reinterpret_cast<uint8_t*>(&picture);
  input.n_filled_len = static_cast<uint32_t>(frame_size);
  input.pts = input_capture_ts;
  bool key_frame = force_idr_ ||
                   (key_frame_interval_ > 0 && seq_ % key_frame_interval_ == 0);

  // SVT 3.0.2 copies RATE_CHANGE_EVENT during send_picture and applies it
  // only on a key frame. Apply immediately on already-scheduled key frames,
  // and only force an extra key frame on material bitrate shifts.
  SvtAv1RateInfo rate_info{};
  EbPrivDataNode rate_event{RATE_CHANGE_EVENT, &rate_info, sizeof(rate_info),
                            nullptr};
  const int64_t since_last_key_ms = clock_->CurrentTimeMs() - last_key_frame_ms_;
  if (target_bitrate_ != applied_bitrate_ &&
      (key_frame || ShouldForceBitrateChangeKeyFrame(
                        applied_bitrate_, target_bitrate_, since_last_key_ms))) {
    rate_info.target_bit_rate = target_bitrate_;
    input.p_app_private = &rate_event;
    key_frame = true;
  }
  input.pic_type = key_frame ? EB_AV1_KEY_PICTURE : EB_AV1_INVALID_PICTURE;
  const EbErrorType ret = svt_av1_enc_send_picture(svt_av1_encoder_, &input);
  if (ret != EB_ErrorNone) {
    LOG_ERROR("Failed to send picture");
    return -1;
  }

  pending_capture_timestamps_.push_back(input_capture_ts);
  if (key_frame) {
    applied_bitrate_ = target_bitrate_;
    last_key_frame_ms_ = clock_->CurrentTimeMs();
  }
  ++seq_;
  force_idr_ = false;

  // With SVT_AV1_PRED_LOW_DELAY_B + look_ahead_distance=0 + hierarchical_levels=0,
  // SVT-AV1 3.x blocks inside svt_av1_enc_get_packet(..., 0) until the submitted
  // frame is ready (1-in-1-out, zero lookahead lag). Keep a short bounded backoff
  // ONLY if an underlying build returns EB_NoErrorEmptyQueue before any packet is
  // emitted, avoiding both 1-frame stall and unbounded blocking.
  bool received_packet = false;
  constexpr auto kMaxNonBlockingPollWait = std::chrono::milliseconds(4);
  constexpr auto kNonBlockingPollStep = std::chrono::microseconds(250);
  std::chrono::steady_clock::time_point poll_deadline{};
  bool poll_deadline_set = false;
  while (!pending_capture_timestamps_.empty()) {
    EbBufferHeaderType* output_packet = nullptr;
    const EbErrorType packet_ret =
        svt_av1_enc_get_packet(svt_av1_encoder_, &output_packet, 0);
    if (packet_ret == EB_NoErrorEmptyQueue) {
      if (!received_packet) {
        const auto now = std::chrono::steady_clock::now();
        if (!poll_deadline_set) {
          poll_deadline = now + kMaxNonBlockingPollWait;
          poll_deadline_set = true;
        }
        if (now < poll_deadline) {
          std::this_thread::sleep_for(kNonBlockingPollStep);
          continue;
        }
      }
      LOG_DEBUG("No packet available");
      break;
    }
    if (packet_ret != EB_ErrorNone) {
      LOG_ERROR("Failed to get packet");
      return -1;
    }
    received_packet = true;

    const int64_t fallback_captured_ts = pending_capture_timestamps_.front();
    pending_capture_timestamps_.pop_front();
    if (output_packet && output_packet->n_filled_len > 0) {
      if (on_encoded_image) {
        // Preserve each emitted packet's true capture timestamp instead of
        // stamping queued output with a newer input frame's timestamp.
        const int64_t packet_captured_ts =
            output_packet->pts > 0 ? output_packet->pts : fallback_captured_ts;
        EncodedFrame encoded_frame(output_packet->p_buffer,
                                   output_packet->n_filled_len, frame_width_,
                                   frame_height_);
        encoded_frame.SetFrameType((output_packet->pic_type == EB_AV1_KEY_PICTURE)
                                       ? kVideoFrameKey
                                       : kVideoFrameDelta);
        encoded_frame.SetEncodedWidth(frame_width_);
        encoded_frame.SetEncodedHeight(frame_height_);
        encoded_frame.SetCapturedTimestamp(packet_captured_ts);
        encoded_frame.SetEncodedTimestamp(clock_->CurrentTime());
        encoded_frame.SetQp(static_cast<int>(output_packet->avg_qp), 0, 63,
                            true);
        on_encoded_image(encoded_frame);
#ifdef SAVE_ENCODED_AV1_STREAM
        fwrite(encoded_frame.Buffer(), 1, encoded_frame.Size(), file_av1_);
#endif
      }
    }

    if (output_packet) {
      svt_av1_enc_release_out_buffer(&output_packet);
    }
  }

  return 0;
}

int SvtAv1Encoder::ForceIdr() {
  force_idr_ = true;
  return 0;
}

int SvtAv1Encoder::SetTargetBitrate(int bitrate) {
  if (!svt_av1_encoder_ || bitrate <= 0) {
    return -1;
  }
  const int target_bitrate =
      ClampEncoderTargetBitrate(bitrate, max_bitrate_);
  if (target_bitrate != bitrate) {
    LOG_WARN("SVT-AV1 target bitrate clamped: requested={} max={}", bitrate,
             max_bitrate_);
  }

  // An invalid rate event makes SVT end the stream. Reject it at the setter.
  if (target_bitrate <= 0 || target_bitrate > kMaxSvtBitrateBps) return -1;
  target_bitrate_ = target_bitrate;
  return 0;
}

int SvtAv1Encoder::GetResolution(int* width, int* height) const {
  if (width) *width = frame_width_;
  if (height) *height = frame_height_;
  return 0;
}

std::string SvtAv1Encoder::GetEncoderName() const { return "SVT-AV1 (AV1)"; }

int SvtAv1Encoder::ResetEncodeResolution(unsigned int width,
                                         unsigned int height) {
  LOG_INFO("Reset encode resolution from [{}x{}] to [{}x{}]]", frame_width_,
           frame_height_, width, height);

  return Reconfigure(width, height);
}
}  // namespace minirtc
