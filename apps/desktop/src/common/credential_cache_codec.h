#ifndef _CREDENTIAL_CACHE_CODEC_H_
#define _CREDENTIAL_CACHE_CODEC_H_

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

#include "credential_cache.h"

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <wincrypt.h>
#if defined(_MSC_VER)
#pragma comment(lib, "Crypt32.lib")
#endif
#endif

namespace crossdesk::credential_cache {

inline constexpr char kDpapiCacheMagic[8] = {'C', 'D', 'D', 'P',
                                             'A', 'P', 'I', '1'};
inline constexpr size_t kDpapiCacheMagicSize = sizeof(kDpapiCacheMagic);

inline bool HasDpapiMagicPrefix(std::string_view raw) noexcept {
  return raw.size() >= kDpapiCacheMagicSize &&
         std::memcmp(raw.data(), kDpapiCacheMagic, kDpapiCacheMagicSize) == 0;
}

inline void SecureCleanse(void* data, size_t size) noexcept {
  if (!data || size == 0) {
    return;
  }
#if defined(_WIN32)
  SecureZeroMemory(data, size);
#else
  volatile unsigned char* bytes = static_cast<volatile unsigned char*>(data);
  for (size_t i = 0; i < size; ++i) {
    bytes[i] = 0;
  }
#endif
}

inline void SecureCleanse(std::string& buffer) noexcept {
  if (!buffer.empty()) {
    SecureCleanse(buffer.data(), buffer.size());
    buffer.clear();
  }
}

template <typename T>
class ScopedCleanse {
  static_assert(std::is_trivially_copyable_v<T>,
                "ScopedCleanse requires a trivially copyable type");

 public:
  explicit ScopedCleanse(T& value) noexcept : value_(&value) {}
  ~ScopedCleanse() {
    if (value_) {
      SecureCleanse(value_, sizeof(T));
    }
  }
  ScopedCleanse(const ScopedCleanse&) = delete;
  ScopedCleanse& operator=(const ScopedCleanse&) = delete;

 private:
  T* value_;
};

class ScopedStringCleanse {
 public:
  explicit ScopedStringCleanse(std::string& buffer) noexcept
      : buffer_(&buffer) {}
  ~ScopedStringCleanse() {
    if (buffer_) {
      SecureCleanse(*buffer_);
    }
  }
  ScopedStringCleanse(const ScopedStringCleanse&) = delete;
  ScopedStringCleanse& operator=(const ScopedStringCleanse&) = delete;

 private:
  std::string* buffer_;
};

// Protects `data[0..size)` into `encoded` as `"CDDPAPI1" + ciphertext`.
// ProtectFn signature: bool(const void* data, size_t size, std::string& cipher)
template <typename ProtectFn>
bool EncodeProtectedPayload(const void* data, size_t size, std::string& encoded,
                            ProtectFn&& protect_fn) {
  SecureCleanse(encoded);
  if (!data || size == 0) {
    return false;
  }
  std::string ciphertext;
  ScopedStringCleanse cleanse_ciphertext(ciphertext);
  if (!protect_fn(data, size, ciphertext) || ciphertext.empty()) {
    return false;
  }
  encoded.reserve(kDpapiCacheMagicSize + ciphertext.size());
  encoded.assign(kDpapiCacheMagic, kDpapiCacheMagicSize);
  encoded.append(ciphertext);
  return true;
}

// Encodes `data[0..size)` using DPAPI when available, falling back to raw
// plaintext ONLY when `protect_fn` returns false (for example in SYSTEM or
// no-profile environments where DPAPI is unavailable).
template <typename ProtectFn>
bool EncodePayloadWithFallback(const void* data, size_t size,
                               std::string& encoded, bool* used_dpapi,
                               ProtectFn&& protect_fn) {
  if (used_dpapi) {
    *used_dpapi = false;
  }
  SecureCleanse(encoded);
  if (!data || size == 0) {
    return false;
  }
  if (EncodeProtectedPayload(data, size, encoded,
                             std::forward<ProtectFn>(protect_fn))) {
    if (used_dpapi) {
      *used_dpapi = true;
    }
    return true;
  }
  encoded.assign(static_cast<const char*>(data), size);
  return true;
}

// Decodes either a `CDDPAPI1`-wrapped payload or a legacy raw plaintext payload
// whose exact size equals `expected_size`.
// UnprotectFn signature:
//   bool(const void* cipher, size_t cipher_size, std::string& plaintext)
template <typename UnprotectFn>
bool DecodePayloadExact(std::string_view raw, void* out, size_t expected_size,
                        bool* was_dpapi, const char** failure_reason,
                        UnprotectFn&& unprotect_fn) {
  if (was_dpapi) {
    *was_dpapi = false;
  }
  if (failure_reason) {
    *failure_reason = nullptr;
  }
  if (!out || expected_size == 0) {
    if (failure_reason) {
      *failure_reason = "invalid output buffer";
    }
    return false;
  }
  if (HasDpapiMagicPrefix(raw)) {
    if (was_dpapi) {
      *was_dpapi = true;
    }
    if (raw.size() <= kDpapiCacheMagicSize) {
      if (failure_reason) {
        *failure_reason = "truncated DPAPI cache payload";
      }
      return false;
    }
    std::string decrypted;
    ScopedStringCleanse cleanse_decrypted(decrypted);
    const size_t cipher_size = raw.size() - kDpapiCacheMagicSize;
    if (!unprotect_fn(raw.data() + kDpapiCacheMagicSize, cipher_size,
                      decrypted)) {
      if (failure_reason) {
        *failure_reason = "DPAPI decryption failed";
      }
      return false;
    }
    if (decrypted.size() != expected_size) {
      if (failure_reason) {
        *failure_reason = "decrypted cache payload size mismatch";
      }
      return false;
    }
    std::memcpy(out, decrypted.data(), expected_size);
    return true;
  }
  if (raw.size() == expected_size) {
    std::memcpy(out, raw.data(), expected_size);
    return true;
  }
  if (failure_reason) {
    *failure_reason = "unexpected cache payload size";
  }
  return false;
}

// Extracts the local AES-128 key/IV from a v3, v2, or v1 credential cache
// payload (supporting both `CDDPAPI1`-wrapped and legacy raw plaintext formats)
// while securely zeroing intermediate plaintext buffers on every exit path.
template <typename UnprotectFn>
bool ExtractLocalCipherFromPayload(std::string_view file_name,
                                   std::string_view raw,
                                   unsigned char (&out_key)[16],
                                   unsigned char (&out_iv)[16],
                                   const char** failure_reason,
                                   UnprotectFn&& unprotect_fn) {
  if (failure_reason) {
    *failure_reason = nullptr;
  }
  if (file_name == "secure_cache_v3.enc") {
    CacheV3 local{};
    ScopedCleanse<CacheV3> cleanse_local(local);
    if (!DecodePayloadExact(raw, &local, sizeof(local), nullptr, failure_reason,
                            std::forward<UnprotectFn>(unprotect_fn))) {
      return false;
    }
    if (!Valid(local)) {
      if (failure_reason) {
        *failure_reason = "invalid v3 cache checksum";
      }
      return false;
    }
    std::memcpy(out_key, local.base.key, sizeof(local.base.key));
    std::memcpy(out_iv, local.base.iv, sizeof(local.base.iv));
    return true;
  }
  if (file_name == "secure_cache_v2.enc") {
    CacheV2 local{};
    ScopedCleanse<CacheV2> cleanse_local(local);
    if (!DecodePayloadExact(raw, &local, sizeof(local), nullptr, failure_reason,
                            std::forward<UnprotectFn>(unprotect_fn))) {
      return false;
    }
    std::memcpy(out_key, local.key, sizeof(local.key));
    std::memcpy(out_iv, local.iv, sizeof(local.iv));
    return true;
  }
  if (file_name == "secure_cache.enc") {
    CacheV1 local{};
    ScopedCleanse<CacheV1> cleanse_local(local);
    if (!DecodePayloadExact(raw, &local, sizeof(local), nullptr, failure_reason,
                            std::forward<UnprotectFn>(unprotect_fn))) {
      return false;
    }
    std::memcpy(out_key, local.key, sizeof(local.key));
    std::memcpy(out_iv, local.iv, sizeof(local.iv));
    return true;
  }
  if (failure_reason) {
    *failure_reason = "unsupported cache file name";
  }
  return false;
}

#if defined(_WIN32)
namespace detail {
struct ScopedDpapiBlob {
  DATA_BLOB blob{};
  ~ScopedDpapiBlob() {
    if (blob.pbData) {
      SecureZeroMemory(blob.pbData, blob.cbData);
      LocalFree(blob.pbData);
    }
  }
  ScopedDpapiBlob() = default;
  ScopedDpapiBlob(const ScopedDpapiBlob&) = delete;
  ScopedDpapiBlob& operator=(const ScopedDpapiBlob&) = delete;
};
}  // namespace detail

inline bool Win32DpapiProtect(const void* data, size_t size,
                              std::string& ciphertext) {
  SecureCleanse(ciphertext);
  if (!data || size == 0 ||
      size > static_cast<size_t>((std::numeric_limits<DWORD>::max)())) {
    return false;
  }
  DATA_BLOB input{static_cast<DWORD>(size),
                  const_cast<BYTE*>(static_cast<const BYTE*>(data))};
  detail::ScopedDpapiBlob output;
  if (!CryptProtectData(&input, L"CrossDeck credential cache", nullptr, nullptr,
                        nullptr, CRYPTPROTECT_UI_FORBIDDEN, &output.blob)) {
    return false;
  }
  if (!output.blob.pbData || output.blob.cbData == 0) {
    return false;
  }
  ciphertext.assign(reinterpret_cast<const char*>(output.blob.pbData),
                    output.blob.cbData);
  return true;
}

inline bool Win32DpapiUnprotect(const void* cipher, size_t cipher_size,
                                std::string& plaintext) {
  SecureCleanse(plaintext);
  if (!cipher || cipher_size == 0 ||
      cipher_size > static_cast<size_t>((std::numeric_limits<DWORD>::max)())) {
    return false;
  }
  DATA_BLOB input{static_cast<DWORD>(cipher_size),
                  const_cast<BYTE*>(static_cast<const BYTE*>(cipher))};
  detail::ScopedDpapiBlob output;
  if (!CryptUnprotectData(&input, nullptr, nullptr, nullptr, nullptr,
                          CRYPTPROTECT_UI_FORBIDDEN, &output.blob)) {
    return false;
  }
  if (!output.blob.pbData || output.blob.cbData == 0) {
    return false;
  }
  plaintext.assign(reinterpret_cast<const char*>(output.blob.pbData),
                   output.blob.cbData);
  return true;
}

inline bool EncodeWindowsPayload(const void* data, size_t size,
                                 std::string& encoded) {
  return EncodeProtectedPayload(data, size, encoded, Win32DpapiProtect);
}

inline bool EncodeWindowsPayloadWithFallback(const void* data, size_t size,
                                             std::string& encoded,
                                             bool* used_dpapi = nullptr) {
  return EncodePayloadWithFallback(data, size, encoded, used_dpapi,
                                   Win32DpapiProtect);
}

inline bool DecodeWindowsPayloadExact(std::string_view raw, void* out,
                                      size_t expected_size,
                                      bool* was_dpapi = nullptr,
                                      const char** failure_reason = nullptr) {
  return DecodePayloadExact(raw, out, expected_size, was_dpapi, failure_reason,
                            Win32DpapiUnprotect);
}

inline bool ExtractLocalCipherFromWindowsPayload(
    std::string_view file_name, std::string_view raw,
    unsigned char (&out_key)[16], unsigned char (&out_iv)[16],
    const char** failure_reason = nullptr) {
  return ExtractLocalCipherFromPayload(file_name, raw, out_key, out_iv,
                                       failure_reason, Win32DpapiUnprotect);
}
#endif

}  // namespace crossdesk::credential_cache

#endif
