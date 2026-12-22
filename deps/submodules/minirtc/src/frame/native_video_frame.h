/*
 * @Author: DI JUNKUN
 * @Date: 2026-09-04
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _NATIVE_VIDEO_FRAME_H_
#define _NATIVE_VIDEO_FRAME_H_

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <limits>
#include <utility>

#include "minirtc_types.h"
#include "../shared/sdr_color.h"

namespace minirtc {

inline constexpr uint32_t kMinNativeVideoFrameStructSize =
    static_cast<uint32_t>(offsetof(MiniRtcNativeVideoFrame, copy_to_nv12) +
                          sizeof(MiniRtcNativeVideoFrame::copy_to_nv12));

inline constexpr uint32_t kColorMetadataNativeVideoFrameStructSize =
    static_cast<uint32_t>(offsetof(MiniRtcNativeVideoFrame, color_range) +
                          sizeof(MiniRtcNativeVideoFrame::color_range));

inline constexpr uint32_t kHdrMetadataNativeVideoFrameStructSize =
    static_cast<uint32_t>(offsetof(MiniRtcNativeVideoFrame, hdr_metadata) +
                          sizeof(MiniRtcNativeVideoFrame::hdr_metadata));

inline bool NativeVideoFrameHasColorMetadata(
    const MiniRtcNativeVideoFrame* frame) {
  return frame && frame->struct_size >= kColorMetadataNativeVideoFrameStructSize;
}

inline bool NativeVideoFrameHasHdrMetadata(
    const MiniRtcNativeVideoFrame* frame) {
  return frame && frame->struct_size >= kHdrMetadataNativeVideoFrameStructSize;
}

inline VideoColorInfo GetNativeVideoFrameVideoColor(
    const MiniRtcNativeVideoFrame* frame) {
  return VideoColorInfo::FromNativeFrame(frame);
}

inline SdrColor GetNativeVideoFrameColor(const MiniRtcNativeVideoFrame* frame) {
  if (!frame) return {};
  if (NativeVideoFrameHasColorMetadata(frame) &&
      (frame->color_matrix != MiniRtcColorMatrixBt601 ||
       frame->color_range != MiniRtcColorRangeLimited)) {
    return {frame->color_range == MiniRtcColorRangeFull,
            frame->color_matrix == MiniRtcColorMatrixBt709};
  }
  if (frame->type == MiniRtcNativeVideoFrameD3D11DecodedNv12) {
    return {frame->payload.d3d11_decoded_nv12.full_range != 0,
            frame->payload.d3d11_decoded_nv12.bt709 != 0};
  }
  if (frame->type == MiniRtcNativeVideoFrameCudaNv12) {
    return {frame->payload.cuda_nv12.full_range != 0,
            frame->payload.cuda_nv12.bt709 != 0};
  }
  return {};
}

inline bool GetNv12FrameSize(uint32_t width, uint32_t height, size_t* size) {
  if (!size || width == 0 || height == 0 || (width & 1U) != 0 ||
      (height & 1U) != 0 ||
      static_cast<size_t>(width) >
          std::numeric_limits<size_t>::max() / height) {
    return false;
  }
  const size_t pixels = static_cast<size_t>(width) * height;
  if (pixels > std::numeric_limits<size_t>::max() - pixels / 2U) {
    return false;
  }
  *size = pixels + pixels / 2U;
  return true;
}

inline const MiniRtcNativeVideoFrame* GetNativeVideoFrame(
    const MiniRtcNativeVideoFrame* frame) {
  size_t frame_size = 0;
  if (!frame ||
      frame->struct_size < kMinNativeVideoFrameStructSize ||
      !frame->owner || !frame->retain || !frame->release ||
      !frame->copy_to_nv12 ||
      frame->width > static_cast<uint32_t>(std::numeric_limits<int>::max()) ||
      frame->height > static_cast<uint32_t>(std::numeric_limits<int>::max()) ||
      !GetNv12FrameSize(frame->width, frame->height, &frame_size)) {
    return nullptr;
  }

  switch (frame->type) {
    case MiniRtcNativeVideoFrameCpuNv12:
      return frame->payload.cpu_nv12.y_plane &&
                     frame->payload.cpu_nv12.uv_plane &&
                     frame->payload.cpu_nv12.y_stride >= frame->width &&
                     frame->payload.cpu_nv12.uv_stride >= frame->width
                 ? frame
                 : nullptr;
    case MiniRtcNativeVideoFrameCudaNv12:
      return frame->payload.cuda_nv12.y_device_pointer != 0 &&
                     frame->payload.cuda_nv12.uv_device_pointer != 0 &&
                     frame->payload.cuda_nv12.y_stride >= frame->width &&
                     frame->payload.cuda_nv12.uv_stride >= frame->width &&
                     frame->payload.cuda_nv12.context
                 ? frame
                 : nullptr;
    case MiniRtcNativeVideoFrameCudaP010:
      return frame->width <= (std::numeric_limits<uint32_t>::max)() / 2U &&
                     frame->payload.cuda_p010.y_device_pointer != 0 &&
                     frame->payload.cuda_p010.uv_device_pointer != 0 &&
                     frame->payload.cuda_p010.y_stride >= frame->width * 2U &&
                     frame->payload.cuda_p010.uv_stride >= frame->width * 2U &&
                     frame->payload.cuda_p010.context
                 ? frame
                 : nullptr;
    case MiniRtcNativeVideoFrameD3D11Nv12:
      return frame->payload.d3d11_nv12.texture &&
                     frame->payload.d3d11_nv12.shared_handle ? frame : nullptr;
    case MiniRtcNativeVideoFrameD3D11Ayuv444:
      return frame->payload.d3d11_ayuv444.texture &&
                     frame->payload.d3d11_ayuv444.shared_handle ? frame : nullptr;
    case MiniRtcNativeVideoFrameD3D11P010:
      return frame->payload.d3d11_p010.texture &&
                     frame->payload.d3d11_p010.shared_handle ? frame : nullptr;
    case MiniRtcNativeVideoFrameD3D11DecodedNv12:
      return frame->payload.d3d11_decoded_nv12.texture ? frame : nullptr;
    case MiniRtcNativeVideoFrameD3D11DecodedP010:
      return frame->payload.d3d11_decoded_p010.texture ? frame : nullptr;
    case MiniRtcNativeVideoFrameCVPixelBuffer:
      return frame->payload.cv_pixel_buffer ? frame : nullptr;
    case MiniRtcNativeVideoFrameNone:
    default:
      return nullptr;
  }
}

inline const MiniRtcNativeVideoFrame* GetNativeVideoFrameInput(
    const MiniRtcVideoFrame* frame) {
  const MiniRtcNativeVideoFrame* native_frame =
      GetNativeVideoFrame(frame ? frame->native_frame : nullptr);
  return native_frame && frame->width == native_frame->width &&
                 frame->height == native_frame->height
             ? native_frame
             : nullptr;
}

inline bool IsValidVideoFrameInput(const MiniRtcVideoFrame* frame) {
  if (GetNativeVideoFrameInput(frame)) {
    return true;
  }
  size_t required_size = 0;
  return frame && frame->data &&
         GetNv12FrameSize(frame->width, frame->height, &required_size) &&
         frame->size >= required_size;
}

class NativeVideoFrameRef {
 public:
  NativeVideoFrameRef() = default;

  explicit NativeVideoFrameRef(const MiniRtcNativeVideoFrame* frame) {
    frame = GetNativeVideoFrame(frame);
    if (frame) {
      frame_ = {};
      const size_t copy_size =
          (std::min)(static_cast<size_t>(frame->struct_size), sizeof(frame_));
      std::memcpy(&frame_, frame, copy_size);
      frame_.struct_size = static_cast<uint32_t>(sizeof(frame_));
      frame_.retain(frame_.owner);
      valid_ = true;
    }
  }

  NativeVideoFrameRef(const NativeVideoFrameRef& other)
      : NativeVideoFrameRef(other.Get()) {}

  NativeVideoFrameRef(NativeVideoFrameRef&& other) noexcept
      : frame_(other.frame_), valid_(std::exchange(other.valid_, false)) {
    other.frame_ = {};
  }

  NativeVideoFrameRef& operator=(NativeVideoFrameRef other) noexcept {
    Swap(other);
    return *this;
  }

  ~NativeVideoFrameRef() { Reset(); }

  void Reset() {
    if (valid_) {
      frame_.release(frame_.owner);
    }
    frame_ = {};
    valid_ = false;
  }

  void Swap(NativeVideoFrameRef& other) noexcept {
    std::swap(frame_, other.frame_);
    std::swap(valid_, other.valid_);
  }

  const MiniRtcNativeVideoFrame* Get() const {
    return valid_ ? &frame_ : nullptr;
  }

  explicit operator bool() const { return valid_; }

 private:
  MiniRtcNativeVideoFrame frame_{};
  bool valid_ = false;
};

}  // namespace minirtc


#endif
