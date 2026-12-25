#include "audio_encoder.h"

#include <chrono>
#include <cstdlib>
#include <cstring>

#include "log.h"

#define MAX_PACKET_SIZE 4000

namespace minirtc {

AudioEncoder::AudioEncoder(int sample_rate, int channel_num, int frame_size,
                           MiniRtcAudioContentType content_type)
    : sample_rate_(sample_rate),
      channel_num_(channel_num),
      frame_size_(frame_size),
      content_type_(content_type) {}

AudioEncoder::~AudioEncoder() {
  if (opus_encoder_) {
    opus_encoder_destroy(opus_encoder_);
    opus_encoder_ = nullptr;
  }
}

int AudioEncoder::Init(const MediaCodecConfig& config) {
  if (opus_encoder_) {
    opus_encoder_destroy(opus_encoder_);
    opus_encoder_ = nullptr;
  }
  int err;
  const bool system_audio = content_type_ == MiniRtcAudioContentTypeSystemAudio;
  // Use RESTRICTED_LOWDELAY (CELT-only, 2.5 ms lookahead vs 6.5 ms in AUDIO)
  // for desktop/system audio to shave 4 ms of coding latency while producing a
  // 100% standard RFC 6716 Opus bitstream compatible with every decoder.
  const int application =
      system_audio ? OPUS_APPLICATION_RESTRICTED_LOWDELAY : OPUS_APPLICATION_VOIP;
  opus_encoder_ = opus_encoder_create(sample_rate_, channel_num_, application,
                                      &err);
  if (err != OPUS_OK || opus_encoder_ == nullptr) {
    LOG_ERROR("Create opus encoder failed: {}", opus_strerror(err));
    return -1;
  }

  if (opus_encoder_ctl(opus_encoder_, OPUS_SET_LSB_DEPTH(16)) != OPUS_OK ||
      opus_encoder_ctl(opus_encoder_, OPUS_SET_EXPERT_FRAME_DURATION(
                                          OPUS_FRAMESIZE_10_MS)) != OPUS_OK) {
    LOG_ERROR("Failed configuring Opus encoder bit depth / frame duration");
    opus_encoder_destroy(opus_encoder_);
    opus_encoder_ = nullptr;
    return -1;
  }

  if (system_audio) {
    // System/desktop audio must never be locked down to 32 kbps by speech
    // in-band FEC settings. Use high-fidelity 48 kHz bitrates (128 kbps for
    // stereo, 96 kbps for mono); transport loss recovery is handled by Opus RED.
    const opus_int32 target_bitrate = channel_num_ >= 2 ? 128000 : 96000;
    if (opus_encoder_ctl(opus_encoder_, OPUS_SET_BITRATE(target_bitrate)) !=
            OPUS_OK ||
        opus_encoder_ctl(opus_encoder_, OPUS_SET_PACKET_LOSS_PERC(0)) !=
            OPUS_OK) {
      LOG_ERROR("Failed configuring Opus system-audio bitrate");
      opus_encoder_destroy(opus_encoder_);
      opus_encoder_ = nullptr;
      return -1;
    }
    // SILK in-band FEC does not apply in RESTRICTED_LOWDELAY (CELT-only) mode;
    // best-effort disable in-band FEC without failing Init if libopus rejects it.
    (void)opus_encoder_ctl(opus_encoder_, OPUS_SET_INBAND_FEC(0));
  } else {
    const int fec_mode = config.audio_fec_enabled ? 1 : 0;
    if (opus_encoder_ctl(opus_encoder_, OPUS_SET_PACKET_LOSS_PERC(
                                            config.audio_fec_enabled ? 10 : 0)) !=
            OPUS_OK ||
        (config.audio_fec_enabled &&
         opus_encoder_ctl(opus_encoder_, OPUS_SET_BITRATE(32000)) != OPUS_OK) ||
        opus_encoder_ctl(opus_encoder_, OPUS_SET_INBAND_FEC(fec_mode)) !=
            OPUS_OK) {
      LOG_ERROR("Failed configuring Opus speech bitrate / in-band FEC");
      opus_encoder_destroy(opus_encoder_);
      opus_encoder_ = nullptr;
      return -1;
    }
  }

  return 0;
}

int AudioEncoder::Encode(
    const uint8_t* data, size_t size,
    EncodedAudioCallback on_encoded_audio_buffer) {
  if (!data || size == 0 || !on_encoded_audio_buffer) {
    return -1;
  }

  if (!opus_encoder_) {
    LOG_ERROR("Opus encoder not initialized");
    return -1;
  }

  // Ensure input frame size is an exact multiple of channel_num_ * int16_t.
  const size_t expected_bytes =
      static_cast<size_t>(frame_size_) * 2 * static_cast<size_t>(channel_num_);
  if (size != expected_bytes) {
    LOG_ERROR(
        "Input frame size mismatch: expected {} bytes ({}ch x {} samples), got {}",
        expected_bytes, channel_num_, frame_size_, size);
    return -1;
  }
  const int input_samples_per_channel = frame_size_;

  // Local output buffer (thread-safe)
  unsigned char out_data[MAX_PACKET_SIZE] = {0};

  int ret =
      opus_encode(opus_encoder_, reinterpret_cast<const opus_int16*>(data),
                  frame_size_, out_data, MAX_PACKET_SIZE);
  if (ret < 0) {
    LOG_ERROR("Opus encode failed: {}", opus_strerror(ret));
    return -1;
  }

  return on_encoded_audio_buffer(reinterpret_cast<char*>(out_data), ret,
                                 input_samples_per_channel);
}
}  // namespace minirtc