#ifndef CROSSDESK_COMMON_WINDOWS_INPUT_MARKER_H_
#define CROSSDESK_COMMON_WINDOWS_INPUT_MARKER_H_

#include <atomic>
#include <chrono>
#include <cstdint>
#include <mutex>
#include <random>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace crossdesk {

namespace input_marker_detail {

// Retired static values excluded from CSPRNG output so a local attacker
// hardcoding the old constants can never collide with a runtime token.
inline constexpr std::uintptr_t kRetiredKeyboardMarker = 0x4353444Bu;
inline constexpr std::uintptr_t kRetiredMouseMarker = 0x4353444Du;

inline bool FillCsprngBytes(void* buffer, std::size_t size) noexcept {
  if (!buffer || size == 0) return false;
#if defined(_WIN32)
  // Dynamically load bcrypt.dll from System32 to avoid adding a static
  // bcrypt.lib link dependency to every target that includes this header.
  using BCryptGenRandomFn = LONG(WINAPI*)(void*, unsigned char*, unsigned long,
                                          unsigned long);
  constexpr unsigned long kUseSystemPreferredRng = 0x00000002u;
  HMODULE bcrypt =
      LoadLibraryExW(L"bcrypt.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
  if (bcrypt != nullptr) {
    const auto gen_random = reinterpret_cast<BCryptGenRandomFn>(
        GetProcAddress(bcrypt, "BCryptGenRandom"));
    const bool ok =
        gen_random != nullptr &&
        gen_random(nullptr, static_cast<unsigned char*>(buffer),
                   static_cast<unsigned long>(size),
                   kUseSystemPreferredRng) == 0;
    FreeLibrary(bcrypt);
    if (ok) return true;
  }
#endif
  try {
    std::random_device rd;
    auto* bytes = static_cast<unsigned char*>(buffer);
    std::size_t offset = 0;
    while (offset < size) {
      const unsigned int word = rd();
      for (std::size_t i = 0; i < sizeof(word) && offset < size; ++i) {
        bytes[offset++] = static_cast<unsigned char>((word >> (i * 8u)) & 0xffu);
      }
    }
    return true;
  } catch (...) {
    return false;
  }
}

inline std::uintptr_t GenerateNonZeroMarker(std::uintptr_t exclude_other) noexcept {
  for (int attempt = 0; attempt < 32; ++attempt) {
    std::uintptr_t value = 0;
    if (!FillCsprngBytes(&value, sizeof(value))) {
      // High-resolution fallback entropy if both BCrypt and random_device fail.
      const auto ticks = static_cast<uint64_t>(
          std::chrono::high_resolution_clock::now().time_since_epoch().count());
      uint64_t mixed = ticks ^ (ticks >> 29u) ^ 0x9e3779b97f4a7c15ULL;
#if defined(_WIN32)
      mixed ^= (static_cast<uint64_t>(GetCurrentProcessId()) << 32u) ^
               static_cast<uint64_t>(GetTickCount64());
#endif
      mixed ^= static_cast<uint64_t>(attempt + 1) * 0xbf58476d1ce4e5b9ULL;
      mixed = (mixed ^ (mixed >> 30u)) * 0xbf58476d1ce4e5b9ULL;
      mixed = (mixed ^ (mixed >> 27u)) * 0x94d049bb133111ebULL;
      value = static_cast<std::uintptr_t>(mixed ^ (mixed >> 31u));
    }
    if (value != 0 && value != exclude_other &&
        value != kRetiredKeyboardMarker && value != kRetiredMouseMarker) {
      return value;
    }
  }
  const std::uintptr_t fallback =
      static_cast<std::uintptr_t>(0x5A17C3E9u) ^ (exclude_other << 1u);
  return fallback != 0 ? fallback : static_cast<std::uintptr_t>(1u);
}

struct RuntimeMarkerState {
  std::mutex mutex;
  std::atomic<bool> initialized{false};
  std::atomic<std::uintptr_t> keyboard{0};
  std::atomic<std::uintptr_t> mouse{0};
};

inline RuntimeMarkerState& State() noexcept {
  static RuntimeMarkerState state;
  return state;
}

inline void EnsureInitialized() noexcept {
  auto& st = State();
  if (st.initialized.load(std::memory_order_acquire)) return;
  std::lock_guard<std::mutex> lock(st.mutex);
  if (st.initialized.load(std::memory_order_relaxed)) return;
  const std::uintptr_t kb = GenerateNonZeroMarker(0);
  const std::uintptr_t ms = GenerateNonZeroMarker(kb);
  st.keyboard.store(kb, std::memory_order_relaxed);
  st.mouse.store(ms, std::memory_order_relaxed);
  st.initialized.store(true, std::memory_order_release);
}

}  // namespace input_marker_detail

// Returns the per-process CSPRNG-generated dwExtraInfo marker for injected
// keyboard events (or the marker synchronized over the privileged pipe).
inline std::uintptr_t GetInjectedKeyboardInputMarker() noexcept {
  input_marker_detail::EnsureInitialized();
  return input_marker_detail::State().keyboard.load(std::memory_order_acquire);
}

// Returns the per-process CSPRNG-generated dwExtraInfo marker for injected
// mouse events (or the marker synchronized over the privileged pipe).
inline std::uintptr_t GetInjectedMouseInputMarker() noexcept {
  input_marker_detail::EnsureInitialized();
  return input_marker_detail::State().mouse.load(std::memory_order_acquire);
}

// Synchronizes or injects explicit non-zero, distinct runtime markers (used
// for privileged service/helper alignment and deterministic unit tests).
inline bool SetInjectedInputMarkers(std::uintptr_t keyboard_marker,
                                    std::uintptr_t mouse_marker) noexcept {
  if (keyboard_marker == 0 || mouse_marker == 0 ||
      keyboard_marker == mouse_marker) {
    return false;
  }
  auto& st = input_marker_detail::State();
  std::lock_guard<std::mutex> lock(st.mutex);
  st.keyboard.store(keyboard_marker, std::memory_order_relaxed);
  st.mouse.store(mouse_marker, std::memory_order_relaxed);
  st.initialized.store(true, std::memory_order_release);
  return true;
}

// Resets marker state so the next query draws fresh CSPRNG tokens (for tests).
inline void ResetInjectedInputMarkersForTest() noexcept {
  auto& st = input_marker_detail::State();
  std::lock_guard<std::mutex> lock(st.mutex);
  st.keyboard.store(0, std::memory_order_relaxed);
  st.mouse.store(0, std::memory_order_relaxed);
  st.initialized.store(false, std::memory_order_release);
}

inline bool IsInjectedKeyboardInputMarker(std::uintptr_t value) noexcept {
  return value != 0 && value == GetInjectedKeyboardInputMarker();
}

inline bool IsInjectedMouseInputMarker(std::uintptr_t value) noexcept {
  return value != 0 && value == GetInjectedMouseInputMarker();
}

// Compatibility proxy so existing assignments/comparisons using
// kInjectedKeyboardInputMarker / kInjectedMouseInputMarker transparently read
// the per-process CSPRNG-generated markers with zero call-site churn.
class DynamicInjectedInputMarker {
 public:
  explicit constexpr DynamicInjectedInputMarker(bool is_mouse) noexcept
      : is_mouse_(is_mouse) {}

  operator std::uintptr_t() const noexcept {
    return is_mouse_ ? GetInjectedMouseInputMarker()
                     : GetInjectedKeyboardInputMarker();
  }

 private:
  bool is_mouse_;
};

// SendInput copies dwExtraInfo into KBDLLHOOKSTRUCT/MSLLHOOKSTRUCT. Tag
// CrossDesk-generated input with unpredictable runtime tokens so local
// processes cannot bypass PrivacyInputGuard with static constants.
inline constexpr DynamicInjectedInputMarker kInjectedKeyboardInputMarker{false};
inline constexpr DynamicInjectedInputMarker kInjectedMouseInputMarker{true};

}  // namespace crossdesk

#endif  // CROSSDESK_COMMON_WINDOWS_INPUT_MARKER_H_
