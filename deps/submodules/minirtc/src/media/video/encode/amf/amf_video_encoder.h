/*
 * @Author: DI JUNKUN
 * @Date: 2026-12-04
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _AMF_VIDEO_ENCODER_H_
#define _AMF_VIDEO_ENCODER_H_

#include "video_encoder_factory.h"

struct ID3D11Device;

namespace minirtc {

// Returns true when at least one hardware AMD adapter is present and no
// hardware NVIDIA adapter is installed.
bool HasAmdAdapterWithoutNvidia();

// A null device selects an AMD adapter for CPU input.
std::unique_ptr<MediaCodec> CreateAmfVideoEncoder(
    const std::shared_ptr<SystemClock>& clock, VideoCodecType codec,
    ID3D11Device* device, const MediaCodecConfig& config);

// Probes whether a local AMD adapter supports hardware encoding for `codec`
// (and 10-bit P010 when `hdr_10bit` is true) via AMF capability queries only,
// without calling AMFComponent::Init(). Results are cached per (codec, hdr_10bit).
bool ProbeAmfVideoEncoderSupport(VideoCodecType codec, bool hdr_10bit = false);

// Probes whether a local AMD adapter supports 10-bit P010 hardware encoding
// for HEVC or AV1 via AMF capability queries (zero VCN Init sessions).
bool CheckIsAmf10BitEncodeSupported(VideoCodecType codec);

}  // namespace minirtc

#endif
