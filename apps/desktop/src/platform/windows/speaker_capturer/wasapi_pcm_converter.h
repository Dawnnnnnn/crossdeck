#ifndef _WASAPI_PCM_CONVERTER_H_
#define _WASAPI_PCM_CONVERTER_H_

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#include <guiddef.h>
#include <mmeapi.h>
#include <mmreg.h>
#endif

namespace crossdesk {

enum class WasapiSampleFormat {
  kUnknown = 0,
  kFloat32,
  kPcm16,
  kPcm24,
  kPcm32,
};

struct WasapiFormatDesc {
  WasapiSampleFormat sample_format = WasapiSampleFormat::kUnknown;
  uint32_t sample_rate = 0;
  uint16_t channels = 0;
  uint16_t bits_per_sample = 0;
  uint16_t valid_bits_per_sample = 0;
  uint16_t block_align = 0;

  bool IsValid() const noexcept {
    if (sample_format == WasapiSampleFormat::kUnknown) return false;
    if (sample_rate < 8000u || sample_rate > 384000u) return false;
    if (channels == 0u || channels > 64u) return false;
    if (bits_per_sample == 0u || (bits_per_sample % 8u) != 0u) return false;
    const uint32_t min_block_align =
        static_cast<uint32_t>(channels) *
        static_cast<uint32_t>(bits_per_sample / 8u);
    return block_align >= min_block_align;
  }
};

constexpr uint32_t kWasapiTargetSampleRate = 48000u;
constexpr uint16_t kWaveFormatTagPcm = 0x0001u;
constexpr uint16_t kWaveFormatTagIeeeFloat = 0x0003u;
constexpr uint16_t kWaveFormatTagExtensible = 0xFFFEu;

// Little-endian GUID bytes for KSDATAFORMAT_SUBTYPE_PCM and
// KSDATAFORMAT_SUBTYPE_IEEE_FLOAT so parsing works across platforms without
// linking Windows GUID libraries.
constexpr std::array<uint8_t, 16> kKsSubtypePcmBytes = {
    0x01u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x10u, 0x00u,
    0x80u, 0x00u, 0x00u, 0xAAu, 0x00u, 0x38u, 0x9Bu, 0x71u};
constexpr std::array<uint8_t, 16> kKsSubtypeIeeeFloatBytes = {
    0x03u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x10u, 0x00u,
    0x80u, 0x00u, 0x00u, 0xAAu, 0x00u, 0x38u, 0x9Bu, 0x71u};

inline WasapiFormatDesc ParseWasapiFormatHeader(
    uint16_t format_tag, uint16_t channels, uint32_t sample_rate,
    uint16_t bits_per_sample, uint16_t block_align, uint16_t cb_size,
    uint16_t valid_bits_per_sample, const uint8_t* subformat_guid) noexcept {
  WasapiFormatDesc desc{};
  desc.sample_rate = sample_rate;
  desc.channels = channels;
  desc.bits_per_sample = bits_per_sample;
  desc.valid_bits_per_sample =
      valid_bits_per_sample != 0u ? valid_bits_per_sample : bits_per_sample;
  desc.block_align = block_align;

  const auto resolve_pcm = [&](uint16_t bits,
                               uint16_t valid_bits) -> WasapiSampleFormat {
    if (bits == 16u && (valid_bits == 0u || valid_bits == 16u)) {
      return WasapiSampleFormat::kPcm16;
    }
    if (bits == 24u && (valid_bits == 0u || valid_bits == 24u)) {
      return WasapiSampleFormat::kPcm24;
    }
    // Windows WAVEFORMATEXTENSIBLE pads 16/24-bit valid samples MSB-aligned
    // inside 32-bit containers, so signed 32-bit scaling preserves exact levels.
    if (bits == 32u && (valid_bits == 0u || valid_bits == 16u ||
                        valid_bits == 24u || valid_bits == 32u)) {
      return WasapiSampleFormat::kPcm32;
    }
    return WasapiSampleFormat::kUnknown;
  };

  if (format_tag == kWaveFormatTagIeeeFloat) {
    if (bits_per_sample == 32u) {
      desc.sample_format = WasapiSampleFormat::kFloat32;
    }
  } else if (format_tag == kWaveFormatTagPcm) {
    desc.sample_format = resolve_pcm(bits_per_sample, 0u);
  } else if (format_tag == kWaveFormatTagExtensible) {
    if (cb_size >= 22u && subformat_guid != nullptr) {
      if (std::memcmp(subformat_guid, kKsSubtypeIeeeFloatBytes.data(),
                      kKsSubtypeIeeeFloatBytes.size()) == 0) {
        if (bits_per_sample == 32u &&
            (valid_bits_per_sample == 0u || valid_bits_per_sample == 32u)) {
          desc.sample_format = WasapiSampleFormat::kFloat32;
        }
      } else if (std::memcmp(subformat_guid, kKsSubtypePcmBytes.data(),
                             kKsSubtypePcmBytes.size()) == 0) {
        desc.sample_format =
            resolve_pcm(bits_per_sample, valid_bits_per_sample);
      }
    }
  }

  if (!desc.IsValid()) {
    return WasapiFormatDesc{};
  }
  return desc;
}

#ifdef _WIN32
inline WasapiFormatDesc ParseWaveFormatEx(const WAVEFORMATEX* fmt) noexcept {
  if (!fmt) return WasapiFormatDesc{};
  uint16_t valid_bits = 0u;
  std::array<uint8_t, 16> subformat{};
  const uint8_t* subformat_ptr = nullptr;
  if (fmt->wFormatTag == kWaveFormatTagExtensible && fmt->cbSize >= 22u) {
    const auto* ext = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(fmt);
    valid_bits = ext->Samples.wValidBitsPerSample;
    static_assert(sizeof(ext->SubFormat) == 16u, "GUID size must be 16 bytes");
    std::memcpy(subformat.data(), &ext->SubFormat, subformat.size());
    subformat_ptr = subformat.data();
  }
  return ParseWasapiFormatHeader(fmt->wFormatTag, fmt->nChannels,
                                 fmt->nSamplesPerSec, fmt->wBitsPerSample,
                                 fmt->nBlockAlign, fmt->cbSize, valid_bits,
                                 subformat_ptr);
}
#endif

// Converts arbitrary WASAPI mix formats (IEEE float32 or PCM 16/24/32-bit, any
// channel count, any sample rate) to 48 kHz mono (1ch) or stereo (2ch) S16 PCM.
// Defaults to 1ch mono to preserve backward compatibility with existing callers
// and unit tests; pass output_channels = 2 for 48 kHz stereo output (1ch input
// is duplicated to both L and R; >2ch surround mixes down cleanly to L/R).
// Inputs already at 48 kHz bypass resampling completely; other rates use
// phase-continuous linear interpolation across arbitrary chunk boundaries.
class WasapiPcmConverter {
 public:
  bool Configure(const WasapiFormatDesc& format,
                 uint16_t output_channels = 1u) noexcept {
    if (!format.IsValid() || (output_channels != 1u && output_channels != 2u)) {
      configured_ = false;
      format_ = WasapiFormatDesc{};
      output_channels_ = 1u;
      Reset();
      return false;
    }
    format_ = format;
    output_channels_ = output_channels;
    step_ = static_cast<double>(format_.sample_rate) /
            static_cast<double>(kWasapiTargetSampleRate);
    configured_ = true;
    Reset();
    return true;
  }

  void Reset() noexcept {
    has_prev_ = false;
    prev_left_ = 0.0;
    prev_right_ = 0.0;
    src_pos_ = 0.0;
  }

  bool IsConfigured() const noexcept { return configured_; }
  bool IsDirect48k() const noexcept {
    return configured_ && format_.sample_rate == kWasapiTargetSampleRate;
  }
  uint16_t OutputChannels() const noexcept { return output_channels_; }
  const WasapiFormatDesc& Format() const noexcept { return format_; }

  size_t ConvertAndAppend(const uint8_t* data, size_t frames, bool silent,
                          std::vector<int16_t>& out) {
    if (!configured_ || frames == 0u) return 0u;
    const bool treat_silent = silent || (data == nullptr);
    const size_t out_ch = static_cast<size_t>(output_channels_);

    if (format_.sample_rate == kWasapiTargetSampleRate) {
      const size_t before = out.size();
      const size_t total_samples = frames * out_ch;
      out.reserve(before + total_samples);
      if (treat_silent) {
        out.insert(out.end(), total_samples, static_cast<int16_t>(0));
        return total_samples;
      }
      if (format_.sample_format == WasapiSampleFormat::kPcm16 &&
          format_.channels == output_channels_ &&
          format_.block_align == static_cast<uint16_t>(out_ch * sizeof(int16_t))) {
        out.resize(before + total_samples);
        std::memcpy(out.data() + before, data, total_samples * sizeof(int16_t));
        return total_samples;
      }
      const size_t stride = static_cast<size_t>(format_.block_align);
      if (output_channels_ == 1u) {
        for (size_t i = 0u; i < frames; ++i) {
          out.push_back(FloatToS16(DecodeMonoFrame(data + i * stride)));
        }
      } else {
        for (size_t i = 0u; i < frames; ++i) {
          double left = 0.0;
          double right = 0.0;
          DecodeStereoFrame(data + i * stride, left, right);
          out.push_back(FloatToS16(left));
          out.push_back(FloatToS16(right));
        }
      }
      return total_samples;
    }

    left_buf_.resize(frames);
    if (output_channels_ == 2u) {
      right_buf_.resize(frames);
    }
    if (treat_silent) {
      std::fill(left_buf_.begin(), left_buf_.end(), 0.0);
      if (output_channels_ == 2u) {
        std::fill(right_buf_.begin(), right_buf_.end(), 0.0);
      }
    } else {
      const size_t stride = static_cast<size_t>(format_.block_align);
      if (output_channels_ == 1u) {
        for (size_t i = 0u; i < frames; ++i) {
          left_buf_[i] = DecodeMonoFrame(data + i * stride);
        }
      } else {
        for (size_t i = 0u; i < frames; ++i) {
          DecodeStereoFrame(data + i * stride, left_buf_[i], right_buf_[i]);
        }
      }
    }

    const size_t before = out.size();
    const size_t est =
        (static_cast<size_t>(std::ceil(static_cast<double>(frames) / step_)) +
         2u) *
        out_ch;
    out.reserve(before + est);

    const int64_t n = static_cast<int64_t>(frames);
    for (;;) {
      const int64_t idx = static_cast<int64_t>(std::floor(src_pos_));
      if (idx + 1 >= n) break;
      const double frac = src_pos_ - static_cast<double>(idx);
      const double l0 = (idx < 0) ? (has_prev_ ? prev_left_ : 0.0)
                                  : left_buf_[static_cast<size_t>(idx)];
      const double l1 = left_buf_[static_cast<size_t>(idx + 1)];
      out.push_back(FloatToS16(l0 + (l1 - l0) * frac));
      if (output_channels_ == 2u) {
        const double r0 = (idx < 0) ? (has_prev_ ? prev_right_ : 0.0)
                                    : right_buf_[static_cast<size_t>(idx)];
        const double r1 = right_buf_[static_cast<size_t>(idx + 1)];
        out.push_back(FloatToS16(r0 + (r1 - r0) * frac));
      }
      src_pos_ += step_;
    }

    prev_left_ = left_buf_[frames - 1u];
    if (output_channels_ == 2u) {
      prev_right_ = right_buf_[frames - 1u];
    }
    has_prev_ = true;
    src_pos_ -= static_cast<double>(frames);
    if (src_pos_ < -1.0) src_pos_ = -1.0;
    return out.size() - before;
  }

  size_t Convert(const uint8_t* data, size_t frames, bool silent,
                 std::vector<int16_t>& out) {
    out.clear();
    return ConvertAndAppend(data, frames, silent, out);
  }

 private:
  static int16_t FloatToS16(double sample) noexcept {
    const double clamped = std::clamp(sample, -1.0, 1.0);
    const long rounded = std::lround(clamped * 32768.0);
    return static_cast<int16_t>(std::clamp<long>(rounded, -32768L, 32767L));
  }

  double DecodeChannelSample(const uint8_t* frame, uint16_t c) const noexcept {
    switch (format_.sample_format) {
      case WasapiSampleFormat::kFloat32: {
        float sample = 0.0f;
        std::memcpy(&sample, frame + static_cast<size_t>(c) * 4u,
                    sizeof(sample));
        return std::isfinite(sample) ? static_cast<double>(sample) : 0.0;
      }
      case WasapiSampleFormat::kPcm16: {
        int16_t sample = 0;
        std::memcpy(&sample, frame + static_cast<size_t>(c) * 2u,
                    sizeof(sample));
        return static_cast<double>(sample) / 32768.0;
      }
      case WasapiSampleFormat::kPcm24: {
        const uint8_t* p = frame + static_cast<size_t>(c) * 3u;
        const uint32_t u = static_cast<uint32_t>(p[0]) |
                           (static_cast<uint32_t>(p[1]) << 8u) |
                           (static_cast<uint32_t>(p[2]) << 16u);
        const int32_t sample = (u & 0x00800000u) != 0u
                                   ? static_cast<int32_t>(u | 0xFF000000u)
                                   : static_cast<int32_t>(u);
        return static_cast<double>(sample) / 8388608.0;
      }
      case WasapiSampleFormat::kPcm32: {
        int32_t sample = 0;
        std::memcpy(&sample, frame + static_cast<size_t>(c) * 4u,
                    sizeof(sample));
        return static_cast<double>(sample) / 2147483648.0;
      }
      default:
        return 0.0;
    }
  }

  double DecodeMonoFrame(const uint8_t* frame) const noexcept {
    const uint16_t ch = format_.channels;
    double sum = 0.0;
    for (uint16_t c = 0u; c < ch; ++c) {
      sum += DecodeChannelSample(frame, c);
    }
    return std::clamp(sum / static_cast<double>(ch), -1.0, 1.0);
  }

  void DecodeStereoFrame(const uint8_t* frame, double& out_left,
                         double& out_right) const noexcept {
    const uint16_t ch = format_.channels;
    if (ch == 1u) {
      const double mono = std::clamp(DecodeChannelSample(frame, 0u), -1.0, 1.0);
      out_left = mono;
      out_right = mono;
      return;
    }
    if (ch == 2u) {
      out_left = std::clamp(DecodeChannelSample(frame, 0u), -1.0, 1.0);
      out_right = std::clamp(DecodeChannelSample(frame, 1u), -1.0, 1.0);
      return;
    }
    // Standard ITU-R BS.775 / Windows multichannel downmix to stereo:
    // ch0=FL, ch1=FR, ch2=FC (mixed equally to L/R at -3 dB),
    // ch3=LFE (skipped for >=6ch to prevent clipping), remaining even->L odd->R at -3 dB.
    constexpr double kInvSqrt2 = 0.70710678118654752440;
    double left = DecodeChannelSample(frame, 0u);
    double right = DecodeChannelSample(frame, 1u);
    double weight = 1.0;
    if (ch == 3u) {
      const double center = DecodeChannelSample(frame, 2u) * kInvSqrt2;
      left += center;
      right += center;
      weight += kInvSqrt2;
    } else if (ch == 4u) {
      // Quad: FL, FR, BL, BR.
      left += DecodeChannelSample(frame, 2u) * kInvSqrt2;
      right += DecodeChannelSample(frame, 3u) * kInvSqrt2;
      weight += kInvSqrt2;
    } else {
      // 5.1 / 7.1+: FL(0), FR(1), FC(2), LFE(3), BL/SL/etc.(4+).
      const double center = DecodeChannelSample(frame, 2u) * kInvSqrt2;
      left += center;
      right += center;
      weight += kInvSqrt2;
      for (uint16_t c = 4u; c < ch; ++c) {
        const double s = DecodeChannelSample(frame, c) * kInvSqrt2;
        if ((c & 1u) == 0u) {
          left += s;
        } else {
          right += s;
        }
      }
      const uint16_t surround_pairs = static_cast<uint16_t>((ch - 4u + 1u) / 2u);
      weight += static_cast<double>(surround_pairs) * kInvSqrt2;
    }
    // Gentle normalization preserves full stereo separation while avoiding hard clipping.
    const double scale = (weight > 1.0) ? (1.0 / std::sqrt(weight)) : 1.0;
    out_left = std::clamp(left * scale, -1.0, 1.0);
    out_right = std::clamp(right * scale, -1.0, 1.0);
  }

  WasapiFormatDesc format_{};
  uint16_t output_channels_ = 1u;
  bool configured_ = false;
  double step_ = 1.0;
  bool has_prev_ = false;
  double prev_left_ = 0.0;
  double prev_right_ = 0.0;
  double src_pos_ = 0.0;
  std::vector<double> left_buf_;
  std::vector<double> right_buf_;
};

}  // namespace crossdesk

#endif  // _WASAPI_PCM_CONVERTER_H_
