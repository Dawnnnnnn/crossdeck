/*
 * @Author: DI JUNKUN
 * @Date: 2025-05-28
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _VIDEO_TOOLBOX_DECODER_H_
#define _VIDEO_TOOLBOX_DECODER_H_

#include <memory>

#include "video_decoder.h"

namespace minirtc {

class VideoToolboxDecoder : public MediaCodec {
 public:
  explicit VideoToolboxDecoder(std::shared_ptr<SystemClock> clock,
                               bool native_video_output = false,
                               VideoCodecType codec = VideoCodecType::H264);
  ~VideoToolboxDecoder();

  int Init() override;
  void RecoverAtKeyFrame() override;
  int Decode(std::unique_ptr<ReceivedFrame> received_frame,
             std::function<void(const DecodedFrame*)> on_receive_decoded_frame)
      override;
  std::string GetDecoderName() const override;

  // Returns true only when VideoToolbox confirms hardware-accelerated HEVC
  // 4:4:4 (RExt) decompression to a Metal-compatible pixel format.
  static bool IsHardwareHevc444DecodeSupported();

  // Returns true when VideoToolbox confirms hardware-accelerated HEVC Main10
  // (10-bit 4:2:0) decompression to a Metal-compatible 'x420'/'xf20' format.
  static bool IsHardwareHevc10BitDecodeSupported();

  // Returns true when VideoToolbox confirms hardware-accelerated AV1 10-bit
  // decompression (macOS 14+ Apple Silicon M3+ / iOS 17+ A17 Pro+).
  static bool IsHardwareAv1_10BitDecodeSupported();

 private:
  class Impl;
  std::shared_ptr<Impl> impl_;
};
}  // namespace minirtc

#endif
