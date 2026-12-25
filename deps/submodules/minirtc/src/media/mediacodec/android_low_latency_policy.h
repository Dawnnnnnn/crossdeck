/*
 * @Author: DI JUNKUN
 * @Date: 2026-12-25
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _ANDROID_LOW_LATENCY_POLICY_H_
#define _ANDROID_LOW_LATENCY_POLICY_H_

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <string>
#include <vector>

namespace minirtc {

enum class AndroidSocVendor : uint8_t {
  kUnknown = 0,
  kQualcomm,
  kMediaTek,
  kExynos,
  kHiSilicon,
  kAmlogic,
};

struct AndroidVendorIntKey {
  const char* key = nullptr;
  int32_t value = 0;
};

struct AndroidDecoderConfigureTier {
  bool enable_standard_low_latency = false;
  int32_t operating_rate = 0;  // <= 0 omits "operating-rate"
  std::vector<AndroidVendorIntKey> vendor_keys;
};

inline std::string LowercaseCodecName(std::string name) {
  std::transform(name.begin(), name.end(), name.begin(), [](unsigned char c) {
    return static_cast<char>(std::tolower(c));
  });
  return name;
}

inline AndroidSocVendor DetectAndroidSocVendor(const std::string& component_name) {
  const std::string lower = LowercaseCodecName(component_name);
  if (lower.find("c2.qti.") == 0 || lower.find("omx.qcom.") == 0 ||
      lower.find(".qti.") != std::string::npos ||
      lower.find(".qcom.") != std::string::npos) {
    return AndroidSocVendor::kQualcomm;
  }
  if (lower.find("c2.mtk.") == 0 || lower.find("omx.mtk.") == 0 ||
      lower.find(".mtk.") != std::string::npos) {
    return AndroidSocVendor::kMediaTek;
  }
  if (lower.find("c2.exynos.") == 0 || lower.find("omx.exynos.") == 0 ||
      lower.find(".exynos.") != std::string::npos) {
    return AndroidSocVendor::kExynos;
  }
  if (lower.find("c2.hisi.") == 0 || lower.find("omx.hisi.") == 0 ||
      lower.find(".hisi.") != std::string::npos) {
    return AndroidSocVendor::kHiSilicon;
  }
  if (lower.find("c2.amlogic.") == 0 || lower.find("omx.amlogic.") == 0 ||
      lower.find(".amlogic.") != std::string::npos) {
    return AndroidSocVendor::kAmlogic;
  }
  return AndroidSocVendor::kUnknown;
}

inline bool IsCodec2Component(const std::string& component_name) {
  const std::string lower = LowercaseCodecName(component_name);
  return lower.find("c2.") == 0;
}

inline bool IsExynosLowLatencyPreferred(const std::string& component_name) {
  const std::string lower = LowercaseCodecName(component_name);
  return lower.find("c2.exynos.") == 0;
}

// Compute a ranking score for hardware decoder candidate ordering (higher is
// preferred). Keeps 10-bit capability dominant when decoding 10-bit streams,
// then prioritizes Exynos C2 low-latency instances, standard FEATURE_LowLatency,
// and Codec 2.0 over legacy OMX components.
inline int ComputeAndroidDecoderPriorityScore(const std::string& component_name,
                                              bool low_latency_feature,
                                              bool supports_10bit,
                                              bool want_10bit) {
  int score = 0;
  if (want_10bit && supports_10bit) {
    score += 1000;
  }
  if (low_latency_feature) {
    score += 200;
  }
  const AndroidSocVendor vendor = DetectAndroidSocVendor(component_name);
  const bool is_c2 = IsCodec2Component(component_name);
  if (vendor == AndroidSocVendor::kExynos) {
    // Exynos C2 instances expose genuine low-latency decode pipelines whereas
    // legacy OMX.Exynos decoders often buffer multiple DPB frames.
    score += is_c2 ? 120 : -40;
  } else if (is_c2) {
    score += 40;
  }
  const std::string lower = LowercaseCodecName(component_name);
  if (lower.find("lowlatency") != std::string::npos ||
      lower.find("low_latency") != std::string::npos ||
      lower.find("low-latency") != std::string::npos) {
    score += 80;
  }
  return score;
}

inline std::vector<AndroidVendorIntKey> GetAndroidVendorLowLatencyKeys(
    const std::string& component_name) {
  switch (DetectAndroidSocVendor(component_name)) {
    case AndroidSocVendor::kQualcomm:
      return {
          {"vendor.qti-ext-dec-low-latency.enable", 1},
          {"vendor.qti-ext-dec-picture-order.enable", 1},
      };
    case AndroidSocVendor::kMediaTek:
      return {
          {"vdec-lowlatency", 1},
      };
    case AndroidSocVendor::kExynos:
      if (IsCodec2Component(component_name)) {
        return {
            {"vendor.rtc-ext-dec-low-latency.enable", 1},
        };
      }
      return {};
    case AndroidSocVendor::kHiSilicon:
      return {
          {"vendor.hisi-ext-low-latency-video-dec.video-scene-for-low-latency-req", 1},
          {"vendor.hisi-ext-low-latency-video-dec.video-scene-for-low-latency-rdy", -1},
      };
    case AndroidSocVendor::kAmlogic:
      return {
          {"vendor.low-latency.enable", 1},
      };
    case AndroidSocVendor::kUnknown:
    default:
      return {};
  }
}

inline constexpr int32_t kAndroidHighOperatingRate = 32767;
inline constexpr int32_t kAndroidFallbackOperatingRate = 120;

// Build an ordered fallback waterfall for AMediaCodec_configure so vendor
// low-latency hints and max operating-rate are attempted first while OEM
// driver rejections gracefully degrade without crashing or falling back to SW.
inline std::vector<AndroidDecoderConfigureTier>
BuildAndroidDecoderLowLatencyWaterfall(const std::string& component_name,
                                       bool has_standard_low_latency) {
  const auto vendor_keys = GetAndroidVendorLowLatencyKeys(component_name);
  std::vector<AndroidDecoderConfigureTier> tiers;
  if (!vendor_keys.empty()) {
    tiers.push_back(
        {has_standard_low_latency, kAndroidHighOperatingRate, vendor_keys});
    tiers.push_back(
        {has_standard_low_latency, kAndroidFallbackOperatingRate, vendor_keys});
  } else {
    tiers.push_back({has_standard_low_latency, kAndroidHighOperatingRate, {}});
  }
  tiers.push_back({has_standard_low_latency, kAndroidFallbackOperatingRate, {}});
  tiers.push_back({has_standard_low_latency, 0, {}});
  if (has_standard_low_latency) {
    tiers.push_back({false, 0, {}});
  }
  return tiers;
}

}  // namespace minirtc

#endif
