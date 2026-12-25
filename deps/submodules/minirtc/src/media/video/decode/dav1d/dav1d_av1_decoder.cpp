#include "dav1d_av1_decoder.h"

#include <algorithm>
#include <thread>
#include <utility>

#include "log.h"

// #define SAVE_DECODED_NV12_STREAM
// #define SAVE_RECEIVED_AV1_STREAM

#include "libyuv.h"
#include "native_video_frame.h"
#include "../../../../shared/sdr_color.h"
#if defined(_WIN32) || defined(__linux__)
#include "native_nv12_frame.h"
#endif

namespace minirtc {

class ScopedDav1dPicture {
 public:
  ~ScopedDav1dPicture() { dav1d_picture_unref(&picture_); }

  Dav1dPicture &Picture() { return picture_; }

 private:
  Dav1dPicture picture_ = {};
};

class ScopedDav1dData {
 public:
  ~ScopedDav1dData() { dav1d_data_unref(&data_); }

  Dav1dData &Data() { return data_; }

 private:
  Dav1dData data_ = {};
};

// Ownership of the heap-allocated ReceivedFrame is transferred into dav1d via
// dav1d_data_wrap() so internal worker threads never read freed input memory.
void FreeReceivedFrameCallback([[maybe_unused]] const uint8_t *buffer,
                               void *opaque) {
  delete static_cast<ReceivedFrame *>(opaque);
}

Dav1dAv1Decoder::Dav1dAv1Decoder(std::shared_ptr<SystemClock> clock,
                                 bool native_video_output)
    : clock_(std::move(clock)),
      native_video_output_(native_video_output) {
#if !defined(_WIN32) && !defined(__linux__)
  native_video_output_ = false;
#endif
}

Dav1dAv1Decoder::~Dav1dAv1Decoder() {
  if (context_) {
    dav1d_close(&context_);
  }

  if (decoded_frame_) {
    delete decoded_frame_;
  }

#ifdef SAVE_DECODED_NV12_STREAM
  if (file_nv12_) {
    fflush(file_nv12_);
    fclose(file_nv12_);
    file_nv12_ = nullptr;
  }
#endif

#ifdef SAVE_RECEIVED_AV1_STREAM
  if (file_av1_) {
    fflush(file_av1_);
    fclose(file_av1_);
    file_av1_ = nullptr;
  }
#endif

  if (nv12_frame_) {
    delete[] nv12_frame_;
    nv12_frame_ = nullptr;
  }
}

int Dav1dAv1Decoder::Init() {
  Dav1dSettings s;
  dav1d_default_settings(&s);

  const unsigned hw_threads = std::thread::hardware_concurrency();
  s.n_threads =
      hw_threads > 0 ? static_cast<int>(std::clamp(hw_threads, 2u, 12u)) : 8;
  s.max_frame_delay = 1;  // For low latency decoding.
  s.all_layers = 0;       // Don't output a frame for every spatial layer.
  // Limit max frame size to avoid OOM'ing fuzzers. crbug.com/325284120.
  s.frame_size_limit = 16384 * 16384;
  s.operating_point = 31;  // Decode all operating points.

  int ret = dav1d_open(&context_, &s);
  if (ret) {
    LOG_ERROR("Dav1d AV1 decoder open failed, error={}", ret);
    return -1;
  }

#if defined(_WIN32) || defined(__linux__)
  if (native_video_output_) {
    native_frame_pool_ = NativeNv12FramePool::Create();
    LOG_INFO("dav1d pooled native NV12 output enabled");
  }
#endif

#ifdef SAVE_DECODED_NV12_STREAM
  nv12_file_name_ = "decoded_nv12_stream_" +
                    std::to_string(reinterpret_cast<uintptr_t>(this)) + ".yuv";
  file_nv12_ = fopen(nv12_file_name_.c_str(), "w+b");
  if (!file_nv12_) {
    LOG_WARN("Fail to open {}", nv12_file_name_.c_str());
  }
#endif

#ifdef SAVE_RECEIVED_AV1_STREAM
  av1_file_name_ = "recived_h264_stream_" +
                   std::to_string(reinterpret_cast<uintptr_t>(this)) + ".ivf";
  file_av1_ = fopen(av1_file_name_.c_str(), "w+b");
  if (!file_av1_) {
    LOG_WARN("Fail to open {}", av1_file_name_.c_str());
  }
#endif

  return 0;
}

int Dav1dAv1Decoder::Decode(
    std::unique_ptr<ReceivedFrame> received_frame,
    std::function<void(const DecodedFrame *)> on_receive_decoded_frame) {
  if (!received_frame || !context_ || !on_receive_decoded_frame) {
    return -1;
  }
  const uint8_t *data = received_frame->Buffer();
  const size_t size = received_frame->Size();
  if (!data || size == 0) {
    return -1;
  }

  const InputFrameMeta current_meta{
      received_frame->Width(),
      received_frame->Height(),
      received_frame->ReceivedTimestamp(),
      received_frame->CapturedTimestamp(),
  };

#ifdef SAVE_RECEIVED_AV1_STREAM
  fwrite((unsigned char *)data, 1, size, file_av1_);
#endif

  ScopedDav1dData scoped_dav1d_data;
  Dav1dData &dav1d_data = scoped_dav1d_data.Data();
  ReceivedFrame *raw_frame = received_frame.release();
  const int wrap_result = dav1d_data_wrap(
      &dav1d_data, data, size,
      /*free_callback=*/&FreeReceivedFrameCallback,
      /*user_data=*/raw_frame);
  if (wrap_result != 0) {
    delete raw_frame;
    LOG_ERROR("Dav1d AV1 input wrap failed, error={}", wrap_result);
    return -1;
  }

  const int64_t token = ++next_frame_token_;
  dav1d_data.m.timestamp = token;
  pending_frame_meta_[token] = current_meta;
  if (pending_frame_meta_.size() > 64) {
    for (auto it = pending_frame_meta_.begin();
         it != pending_frame_meta_.end();) {
      if (it->first + 64 < token) {
        it = pending_frame_meta_.erase(it);
      } else {
        ++it;
      }
    }
  }

  auto emit_picture = [&](Dav1dPicture &dav1d_picture) -> int {
    InputFrameMeta meta = current_meta;
    if (auto meta_it = pending_frame_meta_.find(dav1d_picture.m.timestamp);
        meta_it != pending_frame_meta_.end()) {
      meta = meta_it->second;
      pending_frame_meta_.erase(meta_it);
    }

    const auto &format = dav1d_picture.p;
    if ((format.bpc != 8 && format.bpc != 10) ||
        format.layout != DAV1D_PIXEL_LAYOUT_I420 || format.w <= 0 ||
        format.h <= 0 ||
        !GetNv12FrameSize(format.w, format.h, &nv12_frame_size_)) {
      LOG_ERROR("Unsupported dav1d output: {}x{}, layout={}, bit depth={}",
                format.w, format.h, static_cast<int>(format.layout),
                format.bpc);
      return -1;
    }
    const auto *sequence = dav1d_picture.seq_hdr;
    VideoColorInfo video_color =
        sequence ? VideoColorInfo::FromH273(
                       sequence->color_range != 0,
                       static_cast<uint32_t>(sequence->pri),
                       static_cast<uint32_t>(sequence->trc),
                       static_cast<uint32_t>(sequence->mtrx), format.bpc == 10)
                 : VideoColorInfo{};
    if (dav1d_picture.content_light) {
      video_color.hdr_metadata.max_cll =
          dav1d_picture.content_light->max_content_light_level;
      video_color.hdr_metadata.max_fall =
          dav1d_picture.content_light->max_frame_average_light_level;
      video_color.hdr_metadata.valid = true;
    }
    if (dav1d_picture.mastering_display) {
      // dav1d stores max_luminance in 24.8 fixed-point nits and min_luminance
      // in 18.14 fixed-point nits.
      video_color.hdr_metadata.max_display_mastering_luminance =
          dav1d_picture.mastering_display->max_luminance >> 8;
      video_color.hdr_metadata.min_display_mastering_luminance =
          static_cast<uint32_t>(
              (static_cast<uint64_t>(
                   dav1d_picture.mastering_display->min_luminance) *
               10000ULL) >>
              14);
      video_color.hdr_metadata.valid = true;
    }
    const SdrColor color = video_color.ToSdrColor();
    const bool is_10bit = (format.bpc == 10);
    frame_width_ = format.w;
    frame_height_ = format.h;

    auto convert_to_sdr_nv12 = [&](uint8_t *dst_y, uint8_t *dst_uv) -> bool {
      if (is_10bit) {
        // Safe BT.2020/PQ -> BT.2390 -> BT.709 -> sRGB -> BT.601 limited 8-bit
        // NV12 down-conversion so CPU/8-bit renderers never display washed-out
        // HDR.
        return ConvertI420_10BitToSdrBt601Nv12(
            static_cast<const uint16_t *>(dav1d_picture.data[0]),
            static_cast<size_t>(dav1d_picture.stride[0]),
            static_cast<const uint16_t *>(dav1d_picture.data[1]),
            static_cast<size_t>(dav1d_picture.stride[1]),
            static_cast<const uint16_t *>(dav1d_picture.data[2]),
            static_cast<size_t>(dav1d_picture.stride[1]),
            static_cast<int>(frame_width_), static_cast<int>(frame_height_),
            video_color, dst_y);
      }
      const int conversion_result = libyuv::I420ToNV12(
          static_cast<const uint8_t *>(dav1d_picture.data[0]),
          static_cast<int>(dav1d_picture.stride[0]),
          static_cast<const uint8_t *>(dav1d_picture.data[1]),
          static_cast<int>(dav1d_picture.stride[1]),
          static_cast<const uint8_t *>(dav1d_picture.data[2]),
          static_cast<int>(dav1d_picture.stride[1]), dst_y,
          static_cast<int>(frame_width_), dst_uv,
          static_cast<int>(frame_width_), static_cast<int>(frame_width_),
          static_cast<int>(frame_height_));
      if (conversion_result != 0) {
        LOG_ERROR("dav1d I420 to NV12 conversion failed, ret {}",
                  conversion_result);
        return false;
      }
      color.Normalize(dst_y, static_cast<int>(frame_width_),
                      static_cast<int>(frame_height_));
      return true;
    };

#if defined(_WIN32) || defined(__linux__)
    if (native_video_output_) {
      auto *native_frame = native_frame_pool_
                               ? native_frame_pool_->Acquire(frame_width_,
                                                             frame_height_)
                               : nullptr;
      if (!native_frame) {
        LOG_ERROR("Failed to acquire pooled dav1d NV12 frame");
        return -1;
      }
      if (!convert_to_sdr_nv12(native_frame->YPlane(),
                               native_frame->UvPlane())) {
        native_frame->Release();
        return -1;
      }

      DecodedFrame native_decoded_frame;
      native_decoded_frame.SetSize(native_frame->Size());
      native_decoded_frame.SetWidth(meta.width);
      native_decoded_frame.SetHeight(meta.height);
      native_decoded_frame.SetDecodedWidth(frame_width_);
      native_decoded_frame.SetDecodedHeight(frame_height_);
      native_decoded_frame.SetReceivedTimestamp(meta.received_timestamp);
      native_decoded_frame.SetCapturedTimestamp(meta.captured_timestamp);
      native_decoded_frame.SetDecodedTimestamp(clock_->CurrentTime());
      native_decoded_frame.SetNativeFrame(native_frame->Descriptor());
#ifdef SAVE_DECODED_NV12_STREAM
      if (file_nv12_) {
        fwrite(native_frame->Data(), 1, native_frame->Size(), file_nv12_);
      }
#endif
      on_receive_decoded_frame(&native_decoded_frame);
      native_frame->Release();
      return 0;
    }
#endif

    if (!nv12_frame_) {
      nv12_frame_capacity_ = nv12_frame_size_;
      nv12_frame_ = new unsigned char[nv12_frame_capacity_];
    }

    if (nv12_frame_capacity_ < nv12_frame_size_) {
      nv12_frame_capacity_ = nv12_frame_size_;
      delete[] nv12_frame_;
      nv12_frame_ = new unsigned char[nv12_frame_capacity_];
    }

    if (!convert_to_sdr_nv12(nv12_frame_,
                             nv12_frame_ + frame_width_ * frame_height_)) {
      return -1;
    }

    if (!decoded_frame_) {
      decoded_frame_ =
          new DecodedFrame(nv12_frame_size_, frame_width_, frame_height_);
    }

    // A smaller frame may reuse a larger allocation after a resolution change.
    // Publish only the decoded pixels, never the allocation's stale tail.
    decoded_frame_->UpdateBuffer(nv12_frame_, nv12_frame_size_);
    decoded_frame_->SetWidth(frame_width_);
    decoded_frame_->SetHeight(frame_height_);
    decoded_frame_->SetDecodedWidth(frame_width_);
    decoded_frame_->SetDecodedHeight(frame_height_);
    decoded_frame_->SetReceivedTimestamp(meta.received_timestamp);
    decoded_frame_->SetCapturedTimestamp(meta.captured_timestamp);
    decoded_frame_->SetDecodedTimestamp(clock_->CurrentTime());
#ifdef SAVE_DECODED_NV12_STREAM
    fwrite((unsigned char *)decoded_frame_->Buffer(), 1, decoded_frame_->Size(),
           file_nv12_);
#endif
    on_receive_decoded_frame(decoded_frame_);
    return 0;
  };

  bool data_pending = true;
  while (data_pending) {
    const int decode_res = dav1d_send_data(context_, &dav1d_data);
    if (decode_res == 0) {
      data_pending = false;
    } else if (decode_res != DAV1D_ERR(EAGAIN)) {
      LOG_ERROR("Dav1dAv1Decoder::Decode decoding failed with error code {}",
                decode_res);
      return -1;
    }

    // Standard dav1d send/drain loop: drain all ready pictures whenever
    // dav1d_send_data returns EAGAIN (so the next send_data can proceed) as
    // well as after consuming the current packet. Returning 0 on EAGAIN from
    // dav1d_get_picture avoids false decoder-error keyframe storms on
    // non-displayed reference frames.
    bool drained_any = false;
    for (;;) {
      ScopedDav1dPicture scoped_dav1d_picture;
      Dav1dPicture &dav1d_picture = scoped_dav1d_picture.Picture();
      const int get_picture_res = dav1d_get_picture(context_, &dav1d_picture);
      if (get_picture_res == DAV1D_ERR(EAGAIN)) {
        break;
      }
      if (get_picture_res != 0) {
        LOG_ERROR("Dav1dAv1Decoder::Decode get_picture failed with code {}",
                  get_picture_res);
        return -1;
      }
      drained_any = true;
      if (emit_picture(dav1d_picture) != 0) {
        return -1;
      }
    }

    if (data_pending && !drained_any) {
      LOG_WARN("Dav1dAv1Decoder::Decode stalled on EAGAIN without picture");
      return -1;
    }
  }

  return 0;
}
}  // namespace minirtc
