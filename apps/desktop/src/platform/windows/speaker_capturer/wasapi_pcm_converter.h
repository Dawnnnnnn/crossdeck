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
// channel count, any sample rate) to 48 kHz mono S16 PCM. Inputs already at
// 48 kHz bypass resampling completely; other rates use phase-continuous linear
// interpolation across arbitrary chunk boundaries.
class WasapiPcmConverter {
 public:
  bool Configure(const WasapiFormatDesc& format) noexcept {
    if (!format.IsValid()) {
      configured_ = false;
      format_ = WasapiFormatDesc{};
      Reset();
      return false;
    }
    format_ = format;
    step_ = static_cast<double>(format_.sample_rate) /
            static_cast<double>(kWasapiTargetSampleRate);
    configured_ = true;
    Reset();
    return true;
  }

  void Reset() noexcept {
    has_prev_ = false;
    prev_sample_ = 0.0;
    src_pos_ = 0.0;
  }

  bool IsConfigured() const noexcept { return configured_; }
  bool IsDirect48k() const noexcept {
    return configured_ && format_.sample_rate == kWasapiTargetSampleRate;
  }
  const WasapiFormatDesc& Format() const noexcept { return format_; }

  size_t ConvertAndAppend(const uint8_t* data, size_t frames, bool silent,
                          std::vector<int16_t>& out) {
    if (!configured_ || frames == 0u) return 0u;
    const bool treat_silent = silent || (data == nullptr);

    if (format_.sample_rate == kWasapiTargetSampleRate) {
      const size_t before = out.size();
      out.reserve(before + frames);
      if (treat_silent) {
        out.insert(out.end(), frames, static_cast<int16_t>(0));
        return frames;
      }
      if (format_.sample_format == WasapiSampleFormat::kPcm16 &&
          format_.channels == 1u && format_.block_align == sizeof(int16_t)) {
        out.resize(before + frames);
        std::memcpy(out.data() + before, data, frames * sizeof(int16_t));
        return frames;
      }
      const size_t stride = static_cast<size_t>(format_.block_align);
      for (size_t i = 0u; i < frames; ++i) {
        out.push_back(FloatToS16(DecodeMonoFrame(data + i * stride)));
      }
      return frames;
    }

    mono_buf_.resize(frames);
    if (treat_silent) {
      std::fill(mono_buf_.begin(), mono_buf_.end(), 0.0);
    } else {
      const size_t stride = static_cast<size_t>(format_.block_align);
      for (size_t i = 0u; i < frames; ++i) {
        mono_buf_[i] = DecodeMonoFrame(data + i * stride);
      }
    }

    const size_t before = out.size();
    const size_t est =
        static_cast<size_t>(std::ceil(static_cast<double>(frames) / step_)) +
        2u;
    out.reserve(before + est);

    const int64_t n = static_cast<int64_t>(frames);
    for (;;) {
      const int64_t idx = static_cast<int64_t>(std::floor(src_pos_));
      if (idx + 1 >= n) break;
      const double frac = src_pos_ - static_cast<double>(idx);
      const double s0 = (idx < 0) ? (has_prev_ ? prev_sample_ : 0.0)
                                  : mono_buf_[static_cast<size_t>(idx)];
      const double s1 = mono_buf_[static_cast<size_t>(idx + 1)];
      out.push_back(FloatToS16(s0 + (s1 - s0) * frac));
      src_pos_ += step_;
    }

    prev_sample_ = mono_buf_[frames - 1u];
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

  double DecodeMonoFrame(const uint8_t* frame) const noexcept {
    const uint16_t ch = format_.channels;
    double sum = 0.0;
    switch (format_.sample_format) {
      case WasapiSampleFormat::kFloat32: {
        for (uint16_t c = 0u; c < ch; ++c) {
          float sample = 0.0f;
          std::memcpy(&sample, frame + static_cast<size_t>(c) * 4u,
                      sizeof(sample));
          if (std::isfinite(sample)) {
            sum += static_cast<double>(sample);
          }
        }
        break;
      }
      case WasapiSampleFormat::kPcm16: {
        for (uint16_t c = 0u; c < ch; ++c) {
          int16_t sample = 0;
          std::memcpy(&sample, frame + static_cast<size_t>(c) * 2u,
                      sizeof(sample));
          sum += static_cast<double>(sample) / 32768.0;
        }
        break;
      }
      case WasapiSampleFormat::kPcm24: {
        for (uint16_t c = 0u; c < ch; ++c) {
          const uint8_t* p = frame + static_cast<size_t>(c) * 3u;
          const uint32_t u = static_cast<uint32_t>(p[0]) |
                             (static_cast<uint32_t>(p[1]) << 8u) |
                             (static_cast<uint32_t>(p[2]) << 16u);
          const int32_t sample = (u & 0x00800000u) != 0u
                                     ? static_cast<int32_t>(u | 0xFF000000u)
                                     : static_cast<int32_t>(u);
          sum += static_cast<double>(sample) / 8388608.0;
        }
        break;
      }
      case WasapiSampleFormat::kPcm32: {
        for (uint16_t c = 0u; c < ch; ++c) {
          int32_t sample = 0;
          std::memcpy(&sample, frame + static_cast<size_t>(c) * 4u,
                      sizeof(sample));
          sum += static_cast<double>(sample) / 2147483648.0;
        }
        break;
      }
      default:
        return 0.0;
    }
    return std::clamp(sum / static_cast<double>(ch), -1.0, 1.0);
  }

  WasapiFormatDesc format_{};
  bool configured_ = false;
  double step_ = 1.0;
  bool has_prev_ = false;
  double prev_sample_ = 0.0;
  double src_pos_ = 0.0;
  std::vector<double> mono_buf_;
};

}  // namespace crossdesk

#endif  // _WASAPI_PCM_CONVERTER_H_
