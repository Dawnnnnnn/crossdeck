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
      // Avoid vendor.qti-ext-dec-picture-order.enable by default: on newer
      // Android 16/17 QTI Codec2 drivers it can stall frame output without
      // failing AMediaCodec_configure().
      return {
          {"vendor.qti-ext-dec-low-latency.enable", 1},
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

// Conservative operating-rate ceiling: avoids Short.MAX_VALUE (32767) which
// triggers resource rejection or stalls on some Qualcomm Codec2 drivers.
inline constexpr int32_t kAndroidHighOperatingRate = 240;
inline constexpr int32_t kAndroidFallbackOperatingRate = 120;

// Build an ordered fallback waterfall for AMediaCodec_configure.
// When the component advertises standard FEATURE_LowLatency (Android 11+),
// Tier 0 uses ONLY the official public API ("low-latency"=1 + "priority"=0 +
// safe operating-rate) without pushing private vendor keys. Private vendor
// keys are reserved for legacy components lacking standard low-latency.
inline std::vector<AndroidDecoderConfigureTier>
BuildAndroidDecoderLowLatencyWaterfall(const std::string& component_name,
                                       bool has_standard_low_latency) {
  std::vector<AndroidDecoderConfigureTier> tiers;
  if (has_standard_low_latency) {
    tiers.push_back({true, kAndroidHighOperatingRate, {}});
    tiers.push_back({true, kAndroidFallbackOperatingRate, {}});
    tiers.push_back({true, 0, {}});
    tiers.push_back({false, 0, {}});
    return tiers;
  }
  const auto vendor_keys = GetAndroidVendorLowLatencyKeys(component_name);
  if (!vendor_keys.empty()) {
    tiers.push_back({false, kAndroidHighOperatingRate, vendor_keys});
    tiers.push_back({false, kAndroidFallbackOperatingRate, vendor_keys});
  } else {
    tiers.push_back({false, kAndroidHighOperatingRate, {}});
  }
  tiers.push_back({false, kAndroidFallbackOperatingRate, {}});
  tiers.push_back({false, 0, {}});
  return tiers;
}

inline std::vector<AndroidDecoderConfigureTier>
BuildAndroidDecoderConfigureTiers(const std::string& component_name,
                                  bool has_standard_low_latency,
                                  bool allow_low_latency) {
  if (!allow_low_latency) {
    return {{false, 0, {}}};
  }
  return BuildAndroidDecoderLowLatencyWaterfall(component_name,
                                                has_standard_low_latency);
}

// Per-instance 4-level runtime degradation state machine for hardware decoders.
// Recovers automatically when a codec accepts AMediaCodec_configure/start
// synchronously but subsequently emits OnAsyncError or stalls before first frame.
enum class AndroidDecoderRuntimeDegradeLevel : uint8_t {
  kAsyncLowLatency = 0,  // Surface + async callbacks + low-latency waterfall
  kSyncLowLatency = 1,   // Surface + sync dequeue + low-latency waterfall
  kSyncBaseline = 2,     // Surface + sync dequeue + baseline format keys
  kByteBufferSync = 3,   // ByteBuffer (NV12/I420) + sync dequeue + baseline
};

struct AndroidDecoderRuntimePlan {
  bool allow_async = true;
  bool allow_low_latency = true;
  bool prefer_buffer_output = false;
};

inline AndroidDecoderRuntimePlan ResolveAndroidDecoderRuntimePlan(
    AndroidDecoderRuntimeDegradeLevel level) noexcept {
  switch (level) {
    case AndroidDecoderRuntimeDegradeLevel::kAsyncLowLatency:
      return {true, true, false};
    case AndroidDecoderRuntimeDegradeLevel::kSyncLowLatency:
      return {false, true, false};
    case AndroidDecoderRuntimeDegradeLevel::kSyncBaseline:
      return {false, false, false};
    case AndroidDecoderRuntimeDegradeLevel::kByteBufferSync:
    default:
      return {false, false, true};
  }
}

inline bool CanAdvanceAndroidDecoderRuntimeDegradeLevel(
    AndroidDecoderRuntimeDegradeLevel current) noexcept {
  return current != AndroidDecoderRuntimeDegradeLevel::kByteBufferSync;
}

inline AndroidDecoderRuntimeDegradeLevel AdvanceAndroidDecoderRuntimeDegradeLevel(
    AndroidDecoderRuntimeDegradeLevel current, bool actual_async,
    bool actual_low_latency, bool actual_surface,
    bool surface_rejected) noexcept {
  if (surface_rejected || !actual_surface) {
    return AndroidDecoderRuntimeDegradeLevel::kByteBufferSync;
  }
  if (current == AndroidDecoderRuntimeDegradeLevel::kAsyncLowLatency) {
    if (actual_async) {
      return AndroidDecoderRuntimeDegradeLevel::kSyncLowLatency;
    }
    return actual_low_latency
               ? AndroidDecoderRuntimeDegradeLevel::kSyncBaseline
               : AndroidDecoderRuntimeDegradeLevel::kByteBufferSync;
  }
  if (current == AndroidDecoderRuntimeDegradeLevel::kSyncLowLatency) {
    return actual_low_latency
               ? AndroidDecoderRuntimeDegradeLevel::kSyncBaseline
               : AndroidDecoderRuntimeDegradeLevel::kByteBufferSync;
  }
  return AndroidDecoderRuntimeDegradeLevel::kByteBufferSync;
}

// Cold-start input dequeue wait (before first decoded frame) is relaxed to
// 200 ms so hardware codec bring-up never falsely trips backpressure; steady
// state uses 40 ms and returns TryAgain before escalating to runtime degrade.
inline constexpr int64_t kAndroidColdStartInputWaitMs = 200;
inline constexpr int64_t kAndroidSteadyStateInputWaitMs = 40;
inline constexpr int kAndroidMaxConsecutiveInputTimeouts = 6;
inline constexpr int64_t kAndroidOutputWatchdogTimeoutUs = 2'000'000;

inline int64_t ComputeAndroidInputWaitMs(bool first_output_seen) noexcept {
  return first_output_seen ? kAndroidSteadyStateInputWaitMs
                           : kAndroidColdStartInputWaitMs;
}

// Output stall watchdog: even for codecs that may reorder pictures (HEVC),
// enforce the 2-second watchdog until the first decoded frame is observed so
// a wedged driver degrades promptly instead of spinning forever on black.
inline bool IsAndroidOutputWatchdogTripped(size_t pending_count,
                                           bool may_reorder_pictures,
                                           bool first_output_seen,
                                           int64_t oldest_pending_age_us) noexcept {
  if (pending_count == 0) return false;
  if (pending_count > 120) return true;
  const bool enforce_timeout = !may_reorder_pictures || !first_output_seen;
  return enforce_timeout &&
         oldest_pending_age_us > kAndroidOutputWatchdogTimeoutUs;
}

}  // namespace minirtc

#endif
