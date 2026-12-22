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

bool IsSupportedVideoToolboxPixelBuffer(CVPixelBufferRef buffer);
SdrColor PixelColor(CVPixelBufferRef buffer);
int CopyPixelBufferToNv12(void* owner, uint8_t* destination, size_t destination_size);
// The caller owns the pixel buffer. Consumers retain the returned descriptor's owner.
MiniRtcNativeVideoFrame DescribePixelBuffer(CVPixelBufferRef pixel_buffer);

}  // namespace minirtc

#endif
