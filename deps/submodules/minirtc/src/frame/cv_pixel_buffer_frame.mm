#include "cv_pixel_buffer_frame.h"

#include <algorithm>
#include <climits>
#include <cstring>

#include "native_video_frame.h"

namespace minirtc {

namespace {

inline uint8_t ClampByte(int value) {
  return static_cast<uint8_t>(std::clamp(value, 0, 255));
}

inline uint16_t ReadBe16(const uint8_t* p) {
  return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | p[1]);
}

inline uint32_t ReadBe32(const uint8_t* p) {
  return (static_cast<uint32_t>(p[0]) << 24) |
         (static_cast<uint32_t>(p[1]) << 16) |
         (static_cast<uint32_t>(p[2]) << 8) |
         static_cast<uint32_t>(p[3]);
}

bool Is10BitPixelFormat(OSType pixel_format) {
  return pixel_format == kPixelFormat420BiPlanar10VideoRange ||
         pixel_format == kPixelFormat420BiPlanar10FullRange;
}

}  // namespace

bool IsSupportedVideoToolboxPixelBuffer(CVPixelBufferRef buffer) {
  if (!buffer) return false;
  const OSType pixel_format = CVPixelBufferGetPixelFormatType(buffer);
  switch (pixel_format) {
    case kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange:
    case kCVPixelFormatType_420YpCbCr8BiPlanarFullRange:
    case kPixelFormat420BiPlanar10VideoRange:
    case kPixelFormat420BiPlanar10FullRange:
    case kPixelFormat444BiPlanarVideoRange:
    case kPixelFormat444BiPlanarFullRange:
      return CVPixelBufferIsPlanar(buffer) &&
             CVPixelBufferGetPlaneCount(buffer) >= 2;
    case kCVPixelFormatType_444YpCbCr8:
    case kCVPixelFormatType_32BGRA:
      return !CVPixelBufferIsPlanar(buffer);
    default:
      return false;
  }
}

VideoColorInfo PixelVideoColor(CVPixelBufferRef buffer,
                               const VideoColorInfo* fallback) {
  VideoColorInfo info{};
  if (fallback) info = *fallback;
  if (!buffer) return info;
  const OSType pixel_format = CVPixelBufferGetPixelFormatType(buffer);
  if (pixel_format == kCVPixelFormatType_32BGRA) {
    info.matrix = MiniRtcColorMatrixBt709;
    info.range = MiniRtcColorRangeFull;
    info.transfer = MiniRtcColorTransferSdr;
    info.bit_depth = MiniRtcVideoBitDepth8;
    return info;
  }

  const bool is_10bit = Is10BitPixelFormat(pixel_format);
  if (is_10bit) {
    info.bit_depth = MiniRtcVideoBitDepth10;
  }

  CFTypeRef matrix =
      CVBufferCopyAttachment(buffer, kCVImageBufferYCbCrMatrixKey, nullptr);
  if (matrix) {
    if (CFEqual(matrix, CFSTR("ITU_R_2020"))) {
      info.matrix = MiniRtcColorMatrixBt2020;
    } else if (CFEqual(matrix, kCVImageBufferYCbCrMatrix_ITU_R_709_2)) {
      info.matrix = MiniRtcColorMatrixBt709;
    } else if (CFEqual(matrix, kCVImageBufferYCbCrMatrix_ITU_R_601_4)) {
      info.matrix = MiniRtcColorMatrixBt601;
    }
    CFRelease(matrix);
  }

  CFTypeRef transfer =
      CVBufferCopyAttachment(buffer, kCVImageBufferTransferFunctionKey, nullptr);
  if (transfer) {
    if (CFEqual(transfer, CFSTR("SMPTE_ST_2084_PQ"))) {
      info.transfer = MiniRtcColorTransferPqSt2084;
    } else if (CFEqual(transfer, CFSTR("ITU_R_2100_HLG"))) {
      info.transfer = MiniRtcColorTransferHlg;
    } else if (!fallback) {
      info.transfer = MiniRtcColorTransferSdr;
    }
    CFRelease(transfer);
  }

  if (pixel_format == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange ||
      pixel_format == kPixelFormat444BiPlanarFullRange ||
      pixel_format == kPixelFormat420BiPlanar10FullRange) {
    info.range = MiniRtcColorRangeFull;
  } else if (pixel_format == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange ||
             pixel_format == kPixelFormat444BiPlanarVideoRange ||
             pixel_format == kPixelFormat420BiPlanar10VideoRange) {
    info.range = MiniRtcColorRangeLimited;
  } else if (pixel_format == kCVPixelFormatType_444YpCbCr8) {
    CFTypeRef full_range_attachment =
        CVBufferCopyAttachment(buffer, CFSTR("FullRangeVideo"), nullptr);
    if (full_range_attachment) {
      info.range = (full_range_attachment == kCFBooleanTrue)
                       ? MiniRtcColorRangeFull
                       : MiniRtcColorRangeLimited;
      CFRelease(full_range_attachment);
    }
  }

  CFTypeRef mastering = CVBufferCopyAttachment(
      buffer, CFSTR("MasteringDisplayColorVolume"), nullptr);
  if (mastering) {
    if (CFGetTypeID(mastering) == CFDataGetTypeID()) {
      auto data = static_cast<CFDataRef>(mastering);
      if (CFDataGetLength(data) >= 24) {
        const uint8_t* bytes = CFDataGetBytePtr(data);
        const uint32_t max_lum_10000 = ReadBe32(bytes + 16);
        const uint32_t min_lum_10000 = ReadBe32(bytes + 20);
        info.hdr_metadata.max_display_mastering_luminance =
            max_lum_10000 / 10000u;
        info.hdr_metadata.min_display_mastering_luminance = min_lum_10000;
        info.hdr_metadata.valid = true;
      }
    }
    CFRelease(mastering);
  }

  CFTypeRef cll = CVBufferCopyAttachment(
      buffer, CFSTR("ContentLightLevelInfo"), nullptr);
  if (cll) {
    if (CFGetTypeID(cll) == CFDataGetTypeID()) {
      auto data = static_cast<CFDataRef>(cll);
      if (CFDataGetLength(data) >= 4) {
        const uint8_t* bytes = CFDataGetBytePtr(data);
        info.hdr_metadata.max_cll = ReadBe16(bytes);
        info.hdr_metadata.max_fall = ReadBe16(bytes + 2);
        info.hdr_metadata.valid = true;
      }
    }
    CFRelease(cll);
  }

  return info;
}

SdrColor PixelColor(CVPixelBufferRef buffer) {
  return PixelVideoColor(buffer).ToSdrColor();
}

static void RetainPixelBufferOwner(void* owner) {
  if (owner) {
    CVPixelBufferRetain(static_cast<CVPixelBufferRef>(owner));
  }
}

static void ReleasePixelBufferOwner(void* owner) {
  if (owner) {
    CVPixelBufferRelease(static_cast<CVPixelBufferRef>(owner));
  }
}

int CopyPixelBufferToNv12(void* owner, uint8_t* destination,
                          size_t destination_size) {
  auto pixel_buffer = static_cast<CVPixelBufferRef>(owner);
  if (!pixel_buffer || !destination ||
      !IsSupportedVideoToolboxPixelBuffer(pixel_buffer)) {
    return -1;
  }
  const OSType pixel_format = CVPixelBufferGetPixelFormatType(pixel_buffer);
  const size_t width = CVPixelBufferGetWidth(pixel_buffer);
  const size_t height = CVPixelBufferGetHeight(pixel_buffer);
  size_t required_size;
  if (width > INT_MAX || height > INT_MAX ||
      !GetNv12FrameSize(width, height, &required_size) ||
      destination_size < required_size ||
      CVPixelBufferLockBaseAddress(pixel_buffer,
                                   kCVPixelBufferLock_ReadOnly) !=
          kCVReturnSuccess) {
    return -1;
  }

  int result = 0;
  bool needs_normalize = true;
  if (pixel_format == kPixelFormat420BiPlanar10VideoRange ||
      pixel_format == kPixelFormat420BiPlanar10FullRange) {
    const auto* y_plane = static_cast<const uint16_t*>(
        CVPixelBufferGetBaseAddressOfPlane(pixel_buffer, 0));
    const auto* uv_plane = static_cast<const uint16_t*>(
        CVPixelBufferGetBaseAddressOfPlane(pixel_buffer, 1));
    const size_t y_stride = CVPixelBufferGetBytesPerRowOfPlane(pixel_buffer, 0);
    const size_t uv_stride = CVPixelBufferGetBytesPerRowOfPlane(pixel_buffer, 1);
    const VideoColorInfo color = PixelVideoColor(pixel_buffer);
    needs_normalize = false;
    if (!ConvertP010ToSdrBt601Nv12(y_plane, y_stride, uv_plane, uv_stride,
                                   static_cast<int>(width),
                                   static_cast<int>(height), color,
                                   destination)) {
      result = -1;
    }
  } else if (pixel_format == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange ||
             pixel_format == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange) {
    const auto* y_plane = static_cast<const uint8_t*>(
        CVPixelBufferGetBaseAddressOfPlane(pixel_buffer, 0));
    const auto* uv_plane = static_cast<const uint8_t*>(
        CVPixelBufferGetBaseAddressOfPlane(pixel_buffer, 1));
    const size_t y_stride = CVPixelBufferGetBytesPerRowOfPlane(pixel_buffer, 0);
    const size_t uv_stride = CVPixelBufferGetBytesPerRowOfPlane(pixel_buffer, 1);
    if (!y_plane || !uv_plane || y_stride < width || uv_stride < width) {
      result = -1;
    } else {
      for (size_t row = 0; row < height; ++row) {
        memcpy(destination + row * width, y_plane + row * y_stride, width);
      }
      uint8_t* uv_destination = destination + width * height;
      for (size_t row = 0; row < height / 2U; ++row) {
        memcpy(uv_destination + row * width, uv_plane + row * uv_stride, width);
      }
    }
  } else if (pixel_format == kPixelFormat444BiPlanarVideoRange ||
             pixel_format == kPixelFormat444BiPlanarFullRange) {
    const auto* y_plane = static_cast<const uint8_t*>(
        CVPixelBufferGetBaseAddressOfPlane(pixel_buffer, 0));
    const auto* uv_plane = static_cast<const uint8_t*>(
        CVPixelBufferGetBaseAddressOfPlane(pixel_buffer, 1));
    const size_t y_stride = CVPixelBufferGetBytesPerRowOfPlane(pixel_buffer, 0);
    const size_t uv_stride = CVPixelBufferGetBytesPerRowOfPlane(pixel_buffer, 1);
    if (!y_plane || !uv_plane || y_stride < width || uv_stride < width * 2U) {
      result = -1;
    } else {
      for (size_t row = 0; row < height; ++row) {
        memcpy(destination + row * width, y_plane + row * y_stride, width);
      }
      uint8_t* uv_destination = destination + width * height;
      for (size_t row = 0; row < height; row += 2U) {
        const uint8_t* uv0 = uv_plane + row * uv_stride;
        const uint8_t* uv1 = uv_plane + (row + 1U) * uv_stride;
        uint8_t* dst = uv_destination + (row / 2U) * width;
        for (size_t col = 0; col < width; col += 2U) {
          const size_t s = col * 2U;
          const int u = uv0[s] + uv0[s + 2U] + uv1[s] + uv1[s + 2U] + 2;
          const int v = uv0[s + 1U] + uv0[s + 3U] + uv1[s + 1U] + uv1[s + 3U] + 2;
          dst[col] = static_cast<uint8_t>(u >> 2);
          dst[col + 1U] = static_cast<uint8_t>(v >> 2);
        }
      }
    }
  } else if (pixel_format == kCVPixelFormatType_444YpCbCr8) {
    // Packed 'v308': 3 bytes/pixel ordered Cr(V), Y, Cb(U).
    const auto* base =
        static_cast<const uint8_t*>(CVPixelBufferGetBaseAddress(pixel_buffer));
    const size_t stride = CVPixelBufferGetBytesPerRow(pixel_buffer);
    if (!base || stride < width * 3U) {
      result = -1;
    } else {
      for (size_t row = 0; row < height; ++row) {
        const uint8_t* src = base + row * stride;
        uint8_t* y_dst = destination + row * width;
        for (size_t col = 0; col < width; ++col) {
          y_dst[col] = src[col * 3U + 1U];
        }
      }
      uint8_t* uv_destination = destination + width * height;
      for (size_t row = 0; row < height; row += 2U) {
        const uint8_t* r0 = base + row * stride;
        const uint8_t* r1 = base + (row + 1U) * stride;
        uint8_t* dst = uv_destination + (row / 2U) * width;
        for (size_t col = 0; col < width; col += 2U) {
          const size_t s0 = col * 3U;
          const size_t s1 = (col + 1U) * 3U;
          const int v = r0[s0] + r0[s1] + r1[s0] + r1[s1] + 2;
          const int u =
              r0[s0 + 2U] + r0[s1 + 2U] + r1[s0 + 2U] + r1[s1 + 2U] + 2;
          dst[col] = static_cast<uint8_t>(u >> 2);
          dst[col + 1U] = static_cast<uint8_t>(v >> 2);
        }
      }
    }
  } else if (pixel_format == kCVPixelFormatType_32BGRA) {
    const auto* base =
        static_cast<const uint8_t*>(CVPixelBufferGetBaseAddress(pixel_buffer));
    const size_t stride = CVPixelBufferGetBytesPerRow(pixel_buffer);
    needs_normalize = false;
    if (!base || stride < width * 4U) {
      result = -1;
    } else {
      for (size_t row = 0; row < height; ++row) {
        const uint8_t* src = base + row * stride;
        uint8_t* y_dst = destination + row * width;
        for (size_t col = 0; col < width; ++col) {
          const int b = src[col * 4U];
          const int g = src[col * 4U + 1U];
          const int r = src[col * 4U + 2U];
          y_dst[col] = ClampByte(((66 * r + 129 * g + 25 * b + 128) >> 8) + 16);
        }
      }
      uint8_t* uv_destination = destination + width * height;
      for (size_t row = 0; row < height; row += 2U) {
        const uint8_t* r0 = base + row * stride;
        const uint8_t* r1 = base + (row + 1U) * stride;
        uint8_t* dst = uv_destination + (row / 2U) * width;
        for (size_t col = 0; col < width; col += 2U) {
          const size_t s0 = col * 4U;
          const size_t s1 = (col + 1U) * 4U;
          const int b = (r0[s0] + r0[s1] + r1[s0] + r1[s1] + 2) >> 2;
          const int g = (r0[s0 + 1U] + r0[s1 + 1U] + r1[s0 + 1U] + r1[s1 + 1U] + 2) >> 2;
          const int r = (r0[s0 + 2U] + r0[s1 + 2U] + r1[s0 + 2U] + r1[s1 + 2U] + 2) >> 2;
          dst[col] = ClampByte(((-38 * r - 74 * g + 112 * b + 128) >> 8) + 128);
          dst[col + 1U] = ClampByte(((112 * r - 94 * g - 18 * b + 128) >> 8) + 128);
        }
      }
    }
  } else {
    result = -1;
  }

  CVPixelBufferUnlockBaseAddress(pixel_buffer, kCVPixelBufferLock_ReadOnly);
  if (result == 0 && needs_normalize) {
    PixelColor(pixel_buffer).Normalize(destination, static_cast<int>(width),
                                       static_cast<int>(height));
  }
  return result;
}

MiniRtcNativeVideoFrame DescribePixelBuffer(
    CVPixelBufferRef pixel_buffer, const VideoColorInfo* fallback_color) {
  MiniRtcNativeVideoFrame native_frame{};
  native_frame.struct_size = sizeof(native_frame);
  native_frame.type = MiniRtcNativeVideoFrameCVPixelBuffer;
  native_frame.width = static_cast<uint32_t>(CVPixelBufferGetWidth(pixel_buffer));
  native_frame.height = static_cast<uint32_t>(CVPixelBufferGetHeight(pixel_buffer));
  native_frame.payload.cv_pixel_buffer = pixel_buffer;
  native_frame.owner = pixel_buffer;
  native_frame.retain = &RetainPixelBufferOwner;
  native_frame.release = &ReleasePixelBufferOwner;
  native_frame.copy_to_nv12 = &CopyPixelBufferToNv12;
  const VideoColorInfo color = PixelVideoColor(pixel_buffer, fallback_color);
  MiniRtcNativeVideoFrameSetColorSpace(&native_frame, color.ToAbi());
  return native_frame;
}

}  // namespace minirtc
