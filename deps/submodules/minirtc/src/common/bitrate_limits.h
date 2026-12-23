#ifndef MINIRTC_BITRATE_LIMITS_H_
#define MINIRTC_BITRATE_LIMITS_H_

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <string_view>

namespace minirtc {

inline constexpr int kDefaultMaxNetworkBitrateBps = 20'000'000;
inline constexpr int kDefaultMaxEncoderBitrateBps = 30'000'000;
// Per-preset desktop media payload bitrate ceilings (bps).
inline constexpr int kVideoQualityLowMaxBitrateBps = 4'000'000;
inline constexpr int kVideoQualityMediumMaxBitrateBps = 10'000'000;
inline constexpr int kVideoQualityHighMaxBitrateBps = 20'000'000;
inline constexpr int kVideoQualityUltraMaxBitrateBps = 35'000'000;
inline constexpr int kVideoQualityOriginalMaxBitrateBps = 50'000'000;
// The fastest desktop tier can use ~100 Mbps of payload. Allow transport
// overhead and the encoder's existing 50% peak headroom independently.
inline constexpr int kMaxScreenNetworkBitrateBps = 125'000'000;
inline constexpr int kMaxScreenEncoderBitrateBps = 150'000'000;
inline constexpr int kMaxEncoderOvershootPercent = 50;

inline constexpr int kDefaultDirectStartBitrateBps = 2'500'000;
inline constexpr int kDefaultRelayStartBitrateBps = 1'500'000;
inline constexpr int kDefaultLanDirectStartBitrateBps = 5'000'000;
// Maximum confirmed wire RTT (microseconds) eligible for 5 Mbps LAN startup:
// - host+host local pair: <= 5 ms (covers Gigabit wired & Wi-Fi 6 LAN)
// - non-host direct P2P pair (srflx/prflx): <= 3 ms (strict local/metro fiber)
inline constexpr int64_t kLanStartupHostMaxRttUs = 5'000;
inline constexpr int64_t kLanStartupDirectMaxRttUs = 3'000;

// Preserves sub-millisecond positive RTT samples (e.g. 200-999 us on Gigabit
// LAN) as at least 1 ms so downstream `rtt_ms > 0` checks never confuse sub-ms
// LAN with "no RTT sample".
inline int64_t NormalizeRttUsToMs(int64_t rtt_us, int64_t max_rtt_ms = 2000) {
  if (rtt_us <= 0) return 0;
  const int64_t rounded_ms = (rtt_us + 500) / 1000;
  const int64_t clamped = rounded_ms < 1 ? 1 : rounded_ms;
  return clamped > max_rtt_ms ? max_rtt_ms : clamped;
}

// Strict LAN startup gate:
// - TURN relay -> always false (1.5 Mbps)
// - Unknown / zero RTT (rtt_us <= 0) -> always false (conservative 2.5 Mbps)
// - host+host direct pair with 0 < rtt_us <= 5000 us -> true (5 Mbps)
// - non-host direct pair with 0 < rtt_us <= 3000 us -> true (5 Mbps)
// - WAN (> 5 ms, or non-host > 3 ms) -> false (2.5 Mbps)
inline bool IsLanStartupEligible(bool relay_path, int64_t rtt_us,
                                 bool host_lan_pair) {
  if (relay_path || rtt_us <= 0) return false;
  const int64_t max_rtt_us =
      host_lan_pair ? kLanStartupHostMaxRttUs : kLanStartupDirectMaxRttUs;
  return rtt_us <= max_rtt_us;
}

struct StartingBitrates {
  int direct_bps = kDefaultDirectStartBitrateBps;
  int relay_bps = kDefaultRelayStartBitrateBps;
  int lan_direct_bps = kDefaultLanDirectStartBitrateBps;

  static bool IsValid(int bps) {
    return bps >= 300'000 && bps <= kDefaultMaxNetworkBitrateBps;
  }

  // Selects the effective startup bitrate for the active ICE route.
  // Respects explicit user overrides of `direct_bps` whenever it differs from
  // the default 2.5 Mbps value.
  int EffectiveStartBitrate(bool relay_path, bool lan_direct) const {
    if (relay_path) return relay_bps;
    if (lan_direct && direct_bps == kDefaultDirectStartBitrateBps &&
        IsValid(lan_direct_bps)) {
      return lan_direct_bps;
    }
    return direct_bps;
  }

  static StartingBitrates Normalize(int direct_bps, int relay_bps) {
    StartingBitrates rates;
    if (IsValid(direct_bps)) rates.direct_bps = direct_bps;
    if (IsValid(relay_bps)) rates.relay_bps = relay_bps;
    return rates;
  }

  static int Parse(std::string_view value, int fallback) {
    if (value.empty()) return fallback;
    int bps = 0;
    const auto result =
        std::from_chars(value.data(), value.data() + value.size(), bps);
    return result.ec == std::errc{} &&
                   result.ptr == value.data() + value.size() && IsValid(bps)
               ? bps : fallback;
  }
};

inline int ClampEncoderTargetBitrate(int bitrate, int max_bitrate) {
  return (std::min)(bitrate, max_bitrate);
}

inline int EncoderPeakBitrate(int target_bitrate, int max_bitrate) {
  const int64_t peak_bitrate =
      static_cast<int64_t>(target_bitrate) *
      (100 + kMaxEncoderOvershootPercent) / 100;
  return static_cast<int>(
      (std::min<int64_t>)(peak_bitrate, static_cast<int64_t>(max_bitrate)));
}

inline int EncoderOvershootPercent(int target_bitrate, int max_bitrate) {
  if (target_bitrate <= 0 || target_bitrate >= max_bitrate) {
    return 0;
  }
  const int64_t allowed_percent =
      static_cast<int64_t>(max_bitrate - target_bitrate) * 100 /
      target_bitrate;
  return static_cast<int>((std::min<int64_t>)(
      allowed_percent, static_cast<int64_t>(kMaxEncoderOvershootPercent)));
}

}  // namespace minirtc

#endif  // MINIRTC_BITRATE_LIMITS_H_
