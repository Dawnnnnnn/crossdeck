/*
 * @Author: DI JUNKUN
 * @Date: 2026-11-28
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _CV_PIXEL_BUFFER_FRAME_H_
#define _CV_PIXEL_BUFFER_FRAME_H_

#include <CoreVideo/CoreVideo.h>

#include "minirtc_types.h"
#include "../shared/sdr_color.h"

namespace minirtc {

// CoreVideo 8-bit 4:4:4 bi-planar pixel format FourCCs ('444f' / '444v'),
// matching kCVPixelFormatType_444YpCbCr8BiPlanarFullRange / VideoRange.
inline constexpr OSType kPixelFormat444BiPlanarFullRange = 0x34343466u;
inline constexpr OSType kPixelFormat444BiPlanarVideoRange = 0x34343476u;

// CoreVideo 10-bit 4:2:0 bi-planar pixel format FourCCs ('x420' / 'xf20'),
// matching kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange / FullRange.
inline constexpr OSType kPixelFormat420BiPlanar10VideoRange = 0x78343230u;
inline constexpr OSType kPixelFormat420BiPlanar10FullRange = 0x78663230u;

bool IsSupportedVideoToolboxPixelBuffer(CVPixelBufferRef buffer);
SdrColor PixelColor(CVPixelBufferRef buffer);
VideoColorInfo PixelVideoColor(CVPixelBufferRef buffer,
                               const VideoColorInfo* fallback = nullptr);
int CopyPixelBufferToNv12(void* owner, uint8_t* destination, size_t destination_size);
// The caller owns the pixel buffer. Consumers retain the returned descriptor's owner.
MiniRtcNativeVideoFrame DescribePixelBuffer(
    CVPixelBufferRef pixel_buffer, const VideoColorInfo* fallback_color = nullptr);

}  // namespace minirtc

#endif
