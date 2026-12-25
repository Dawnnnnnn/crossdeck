/*
 * Copyright (c) 2026 by CrossDesk contributors, All Rights Reserved.
 */

#ifndef _CROSSDESK_CLI_SECURE_WIPE_H_
#define _CROSSDESK_CLI_SECURE_WIPE_H_

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <strings.h>
#endif

#include <atomic>
#include <cstddef>
#include <cstring>
#include <string>

namespace crossdesk::cli {

inline void SecureZeroMemoryBuffer(void *ptr, std::size_t len) noexcept {
  if (!ptr || len == 0) return;
#if defined(_WIN32)
  SecureZeroMemory(ptr, len);
#elif (defined(__GLIBC__) && \
       (__GLIBC__ > 2 || (__GLIBC__ == 2 && __GLIBC_MINOR__ >= 25))) || \
    defined(__FreeBSD__) || defined(__OpenBSD__) || defined(__NetBSD__)
  explicit_bzero(ptr, len);
#else
  volatile unsigned char *p = static_cast<volatile unsigned char *>(ptr);
  while (len--) {
    *p++ = 0;
  }
  std::atomic_signal_fence(std::memory_order_seq_cst);
#if defined(__GNUC__) || defined(__clang__)
  __asm__ __volatile__("" : : "r"(ptr) : "memory");
#endif
#endif
}

inline void SecureWipe(std::string &value) noexcept {
  if (!value.empty()) {
    SecureZeroMemoryBuffer(value.data(), value.size());
  }
  value.clear();
}

inline void SecureWipe(std::wstring &value) noexcept {
  if (!value.empty()) {
    SecureZeroMemoryBuffer(value.data(), value.size() * sizeof(wchar_t));
  }
  value.clear();
}

inline void ScrubArgvBuffer(char *arg, std::size_t offset = 0) noexcept {
  if (!arg) return;
  const std::size_t len = std::strlen(arg);
  if (offset >= len) return;
  SecureZeroMemoryBuffer(arg + offset, len - offset);
}

class ScopedStringWipe {
public:
  explicit ScopedStringWipe(std::string &target) noexcept : target_(&target) {}
  ~ScopedStringWipe() noexcept {
    if (target_) SecureWipe(*target_);
  }
  void Release() noexcept { target_ = nullptr; }

  ScopedStringWipe(const ScopedStringWipe &) = delete;
  ScopedStringWipe &operator=(const ScopedStringWipe &) = delete;

private:
  std::string *target_ = nullptr;
};

class ScopedWStringWipe {
public:
  explicit ScopedWStringWipe(std::wstring &target) noexcept : target_(&target) {}
  ~ScopedWStringWipe() noexcept {
    if (target_) SecureWipe(*target_);
  }
  void Release() noexcept { target_ = nullptr; }

  ScopedWStringWipe(const ScopedWStringWipe &) = delete;
  ScopedWStringWipe &operator=(const ScopedWStringWipe &) = delete;

private:
  std::wstring *target_ = nullptr;
};

} // namespace crossdesk::cli

#endif // _CROSSDESK_CLI_SECURE_WIPE_H_
