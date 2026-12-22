/*
 * Copyright (c) 2026 CrossDeck Contributors, All Rights Reserved.
 */

#ifndef _MEMORY_TRIM_H_
#define _MEMORY_TRIM_H_

#include <chrono>
#include <mutex>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <malloc.h>
#elif defined(__APPLE__)
#include <malloc/malloc.h>
#elif defined(__linux__) && defined(__GLIBC__) && !defined(__OHOS__) && \
    !defined(__ANDROID__)
#include <malloc.h>
#endif

namespace crossdesk {
namespace memory_trim_detail {

inline constexpr auto kTrimCooldown = std::chrono::seconds(30);

struct TrimState {
  std::mutex mutex;
  bool has_trimmed = false;
  std::chrono::steady_clock::time_point last_trim{};
};

inline TrimState& State() {
  static TrimState state;
  return state;
}

inline bool PlatformTrimProcessMemory() noexcept {
#if defined(_WIN32)
  (void)_heapmin();
  (void)HeapCompact(GetProcessHeap(), 0);
  (void)SetProcessWorkingSetSizeEx(GetCurrentProcess(),
                                   static_cast<SIZE_T>(-1),
                                   static_cast<SIZE_T>(-1), 0);
  return true;
#elif defined(__APPLE__)
  malloc_zone_pressure_relief(nullptr, 0);
  return true;
#elif defined(__linux__) && defined(__GLIBC__) && !defined(__OHOS__) && \
    !defined(__ANDROID__)
  (void)malloc_trim(0);
  return true;
#else
  return false;
#endif
}

inline bool TrimProcessMemoryIfIdleAt(
    std::chrono::steady_clock::time_point now, bool force = false) {
  auto& state = State();
  {
    std::lock_guard<std::mutex> lock(state.mutex);
    if (!force && state.has_trimmed && now >= state.last_trim &&
        (now - state.last_trim) < kTrimCooldown) {
      return false;
    }
    state.last_trim = now;
    state.has_trimmed = true;
  }
  return PlatformTrimProcessMemory();
}

}  // namespace memory_trim_detail

// Reclaims freed heap pages and gently trims the working set while the process
// is idle (e.g. after all sessions disconnect or while hidden in the tray).
// Enforces a 30-second cooldown unless force is true.
inline bool TrimProcessMemoryIfIdle(bool force = false) {
  return memory_trim_detail::TrimProcessMemoryIfIdleAt(
      std::chrono::steady_clock::now(), force);
}

}  // namespace crossdesk

#endif  // _MEMORY_TRIM_H_
