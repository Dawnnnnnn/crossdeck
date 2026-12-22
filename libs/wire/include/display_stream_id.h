/*
 * @Author: DI JUNKUN
 * @Date: 2026-09-01
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _DISPLAY_STREAM_ID_H_
#define _DISPLAY_STREAM_ID_H_

#include <cstddef>
#include <string>
#include <string_view>

namespace crossdesk {

// Default maximum concurrent RemoteApp window slots (slot 0..3).
// Slot 0 reuses "Display1" for backward compatibility; slots 1..3 use
// "RemoteApp2".."RemoteApp4".
inline constexpr int kMaxRemoteAppSlots = 4;

// MiniRTC stream identifiers are wire-facing logical identifiers. Keep
// them independent from platform display handles and user-visible names, both
// of which may change or contain duplicate/Unicode text.
inline std::string MakeDisplayStreamId(size_t display_index) {
  return "Display" + std::to_string(display_index + 1);
}

inline std::string MakeRemoteAppStreamId(int slot) {
  if (slot == 0) {
    return MakeDisplayStreamId(0);
  }
  if (slot > 0 && slot < kMaxRemoteAppSlots) {
    return "RemoteApp" + std::to_string(slot + 1);
  }
  return {};
}

inline bool IsRemoteAppStreamPrefix(std::string_view stream_id) {
  constexpr std::string_view kPrefix = "RemoteApp";
  return stream_id.size() >= kPrefix.size() &&
         stream_id.compare(0, kPrefix.size(), kPrefix) == 0;
}

// Parses dedicated secondary RemoteApp stream identifiers ("RemoteApp2".."RemoteApp4")
// into zero-based slot indices (1..max_slots-1). Does not match "Display1" or
// "RemoteApp1", rejecting leading zeros, non-digits, and out-of-range slots.
inline bool ParseRemoteAppStreamSlot(std::string_view stream_id, int* out_slot,
                                     int max_slots = kMaxRemoteAppSlots) {
  constexpr std::string_view kPrefix = "RemoteApp";
  if (max_slots <= 1 || stream_id.size() <= kPrefix.size() ||
      stream_id.compare(0, kPrefix.size(), kPrefix) != 0) {
    return false;
  }
  const std::string_view digits = stream_id.substr(kPrefix.size());
  if (digits.empty() || digits.front() == '0') {
    return false;
  }
  int parsed = 0;
  for (char ch : digits) {
    if (ch < '0' || ch > '9') {
      return false;
    }
    if (parsed > (max_slots - (ch - '0')) / 10) {
      return false;
    }
    parsed = parsed * 10 + (ch - '0');
  }
  if (parsed < 2 || parsed > max_slots) {
    return false;
  }
  if (out_slot) {
    *out_slot = parsed - 1;
  }
  return true;
}

inline bool IsRemoteAppSecondaryStreamId(std::string_view stream_id,
                                         int max_slots = kMaxRemoteAppSlots) {
  return ParseRemoteAppStreamSlot(stream_id, nullptr, max_slots);
}

inline bool IsRegisteredDisplayStreamId(const std::string& stream_id,
                                        size_t display_count) {
  if (stream_id.empty()) {
    return false;
  }

  for (size_t index = 0; index < display_count; ++index) {
    if (stream_id == MakeDisplayStreamId(index)) {
      return true;
    }
  }
  return false;
}

// Resolves a backend-reported identifier to a stream registered with MiniRTC.
// Backends should report MakeDisplayStreamId(index); the fallbacks keep older
// capture plugins and hotplug transitions safe.
inline std::string ResolveDisplayStreamId(
    const char* reported_id, size_t display_count, int preferred_index = -1,
    const std::string& previous_id = {}) {
  const std::string candidate = reported_id ? reported_id : "";
  if (IsRegisteredDisplayStreamId(candidate, display_count)) {
    return candidate;
  }

  if (preferred_index >= 0 &&
      preferred_index < static_cast<int>(display_count)) {
    return MakeDisplayStreamId(static_cast<size_t>(preferred_index));
  }

  if (IsRegisteredDisplayStreamId(previous_id, display_count)) {
    return previous_id;
  }

  if (display_count == 1) {
    return MakeDisplayStreamId(0);
  }

  return {};
}

}  // namespace crossdesk

#endif