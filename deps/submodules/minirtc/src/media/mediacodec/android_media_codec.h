/*
 * @Author: DI JUNKUN
 * @Date: 2026-10-02
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _ANDROID_MEDIA_CODEC_H_
#define _ANDROID_MEDIA_CODEC_H_

#include <android/native_window.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include "android_low_latency_policy.h"
#include "h264_bitstream_parser.h"
#include "h265_decoder_config.h"
#include "media_codec.h"

namespace minirtc {
struct AndroidCodecState;
struct AndroidCodecInfo;
struct AndroidOutputWindowSlot;
struct AndroidDrainWakeSignal;
// Internal NDK backend shared by the video encoder and decoder adapters.
// Input methods and bitrate changes are serialized; output is drained
// independently of input. Software fallback belongs to the adapters.
class AndroidMediaCodec final {
 public:
  enum class Mode { Encoder, Decoder };
  enum class Result {
    Ok,
    TryAgain,
    InvalidInput,
    NeedKeyFrame,
    ConfigureFailed,
    CodecError,
  };

  AndroidMediaCodec(std::shared_ptr<SystemClock> clock, VideoCodecType type,
                    Mode mode, bool native_output = false,
                    ANativeWindow* output_window = nullptr);
  ~AndroidMediaCodec();
  void SetOutputWindow(ANativeWindow* output_window);
  int InitEncoder(const MediaCodecConfig& config);
  int InitDecoder();
  Result Encode(const RawFrame& frame,
                std::function<int(const EncodedFrame&)> callback);
  Result Decode(const ReceivedFrame& frame,
                std::function<void(const DecodedFrame*)> callback);
  int ForceIdr();
  int SetTargetBitrate(int bitrate);
  int GetResolution(int* width, int* height) const;
  std::string GetName() const;
  // Invalidate retained Surface frames before an adapter switches to software.
  void Stop();
  // Stop the active hardware instance outside mutex_ and advance the
  // per-instance runtime degradation level if further hardware tiers remain.
  // Returns true when callers should retry hardware at the next keyframe.
  bool StopAndTryDegrade(bool force_failure = false);
  static bool IsValidSize(int width, int height);

 private:
  bool ConfigureLocked(std::unique_lock<std::mutex>& lock, int width,
                       int height);
  std::shared_ptr<AndroidCodecState> ConfigureCandidateUnlocked(
      const AndroidCodecInfo& info, int width, int height, bool request_cbr,
      bool surface_output, const MediaCodecConfig& config_snapshot,
      const std::vector<uint8_t>& hevc_csd,
      const AndroidDecoderRuntimePlan& runtime_plan);
  ANativeWindow* AcquireBoundOutputWindowLocked() const;
  void RememberOutputWindow(ANativeWindow* window);
  void DrainLoop();
  void StopCodecLocked(std::unique_lock<std::mutex>& lock,
                       bool count_failure_for_degrade);
  bool FinalizeStoppedState(std::shared_ptr<AndroidCodecState> old_state,
                            bool count_failure_for_degrade,
                            bool force_failure);
  int64_t NextPts();
  std::shared_ptr<SystemClock> clock_;
  VideoCodecType type_;
  const bool encoder_, native_output_;
  bool prefer_buffer_output_ = false;
  AndroidDecoderRuntimeDegradeLevel runtime_degrade_level_ =
      AndroidDecoderRuntimeDegradeLevel::kAsyncLowLatency;
  int consecutive_input_timeouts_ = 0;
  MediaCodecConfig config_;
  mutable std::mutex mutex_;
  bool stopping_ = false;
  uint64_t stop_generation_ = 0;
  std::thread drain_thread_;
  std::shared_ptr<AndroidDrainWakeSignal> wake_signal_;
  std::shared_ptr<AndroidCodecState> state_;
  std::shared_ptr<AndroidOutputWindowSlot> output_window_slot_;
  H264BitstreamParser parser_;
  H265DecoderConfig hevc_config_;
  int width_ = 0, height_ = 0;
  std::atomic<int64_t> next_pts_{0};
};
}  // namespace minirtc

#endif
