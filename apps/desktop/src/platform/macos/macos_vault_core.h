#ifndef _CROSSDESK_MACOS_VAULT_CORE_H_
#define _CROSSDESK_MACOS_VAULT_CORE_H_

#if !defined(_WIN32)

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <openssl/core_names.h>
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/kdf.h>
#include <openssl/params.h>
#include <openssl/rand.h>

namespace crossdesk::credential_store::macos_vault {

namespace fs = std::filesystem;

constexpr size_t kMaxEntrySize = 1025;
constexpr size_t kMaxKeySize = 512;
constexpr uint32_t kMaxVaultEntries = 4096;
constexpr size_t kMaxVaultPlaintextSize = 2 * 1024 * 1024;

// Encrypted vault format:
//   [0..7]   magic ("CDVLT01\0" for legacy v1, "CDVLT02\0" for CSPRNG-rooted v2)
//   [8..11]  version (uint32 LE: 1 or 2)
//   [12..15] flags (uint32 LE = 0)
//   [16..47] salt (32 random bytes, rotated on every write)
//   [48..59] iv (12 random bytes for AES-256-GCM, rotated on every write)
//   [60..63] plaintext_len (uint32 LE)
//   [64..]   ciphertext (plaintext_len bytes) + GCM tag (16 bytes)
// The full 64-byte header is authenticated as AES-256-GCM AAD.
constexpr std::array<uint8_t, 8> kLegacyV1Magic = {'C', 'D', 'V', 'L', 'T', '0', '1', '\0'};
constexpr uint32_t kLegacyV1FormatVersion = 1;
constexpr std::array<uint8_t, 8> kVaultV2Magic = {'C', 'D', 'V', 'L', 'T', '0', '2', '\0'};
constexpr uint32_t kVaultV2FormatVersion = 2;
constexpr size_t kVaultSaltSize = 32;
constexpr size_t kVaultIvSize = 12;
constexpr size_t kVaultKeySize = 32;
constexpr size_t kVaultTagSize = 16;
constexpr size_t kVaultHeaderSize = 8 + 4 + 4 + kVaultSaltSize + kVaultIvSize + 4;
constexpr size_t kMaxVaultFileSize = kVaultHeaderSize + kMaxVaultPlaintextSize + kVaultTagSize;

// Per-user 0600 wrapped master key file format (vault.v2.key):
//   [0..7]   magic ("CDKEY02\0")
//   [8..11]  version (uint32 LE = 2)
//   [12..15] flags (uint32 LE: 0 = hardware UUID + uid, 1 = uid-only fallback)
//   [16..47] salt (32 random bytes)
//   [48..59] iv (12 random bytes for AES-256-GCM)
//   [60..91] ciphertext (32-byte CSPRNG master key)
//   [92..107] GCM tag (16 bytes)
// The full 60-byte header is authenticated as AES-256-GCM AAD.
constexpr std::array<uint8_t, 8> kKeyFileV2Magic = {'C', 'D', 'K', 'E', 'Y', '0', '2', '\0'};
constexpr uint32_t kKeyFileV2Version = 2;
constexpr uint32_t kKeyFileFlagHardwareBound = 0u;
constexpr uint32_t kKeyFileFlagUidOnly = 1u;
constexpr size_t kKeyFileHeaderSize = 8 + 4 + 4 + kVaultSaltSize + kVaultIvSize;
constexpr size_t kKeyFileTotalSize = kKeyFileHeaderSize + kVaultKeySize + kVaultTagSize;

struct CleansedKey {
  std::array<uint8_t, kVaultKeySize> bytes{};
  ~CleansedKey() { OPENSSL_cleanse(bytes.data(), bytes.size()); }
};

struct CleansedBytes {
  std::vector<uint8_t> data;
  ~CleansedBytes() {
    if (!data.empty()) OPENSSL_cleanse(data.data(), data.size());
  }
};

struct CleansedEntryMap {
  std::map<std::string, std::string> entries;
  ~CleansedEntryMap() {
    for (auto& [key, value] : entries) {
      if (!value.empty()) OPENSSL_cleanse(value.data(), value.size());
    }
  }
};

inline void WriteU32LE(uint8_t* dst, uint32_t value) {
  dst[0] = static_cast<uint8_t>(value & 0xFFu);
  dst[1] = static_cast<uint8_t>((value >> 8) & 0xFFu);
  dst[2] = static_cast<uint8_t>((value >> 16) & 0xFFu);
  dst[3] = static_cast<uint8_t>((value >> 24) & 0xFFu);
}

inline uint32_t ReadU32LE(const uint8_t* src) {
  return static_cast<uint32_t>(src[0]) |
         (static_cast<uint32_t>(src[1]) << 8) |
         (static_cast<uint32_t>(src[2]) << 16) |
         (static_cast<uint32_t>(src[3]) << 24);
}

inline void AppendU32LE(std::vector<uint8_t>& out, uint32_t value) {
  uint8_t buf[4];
  WriteU32LE(buf, value);
  out.insert(out.end(), buf, buf + 4);
}

inline bool ValidStringEntry(const std::string& key, const std::string& value) {
  return !key.empty() && key.size() <= kMaxKeySize &&
         !value.empty() && value.size() <= kMaxEntrySize;
}

inline bool EnsureVaultDirectory(const fs::path& directory) {
  if (directory.empty()) return false;
  std::error_code ec;
  const auto parent = directory.parent_path();
  if (!parent.empty()) {
    fs::create_directories(parent, ec);
    if (ec) return false;
  }
  if (mkdir(directory.c_str(), 0700) != 0 && errno != EEXIST) return false;
  struct stat st{};
  if (lstat(directory.c_str(), &st) != 0 || !S_ISDIR(st.st_mode) || st.st_uid != getuid()) {
    return false;
  }
  return chmod(directory.c_str(), 0700) == 0;
}

inline std::string RandomHexSuffix() {
  uint8_t raw[16];
  if (RAND_bytes(raw, sizeof(raw)) != 1) return {};
  static constexpr char kHex[] = "0123456789abcdef";
  std::string out;
  out.reserve(sizeof(raw) * 2);
  for (uint8_t b : raw) {
    out.push_back(kHex[b >> 4]);
    out.push_back(kHex[b & 0x0Fu]);
  }
  return out;
}

inline bool WritePrivateFileAtomic(const fs::path& path, const uint8_t* data, size_t size) {
  const auto dir = path.parent_path();
  if (!EnsureVaultDirectory(dir)) return false;
  const std::string suffix = RandomHexSuffix();
  if (suffix.empty()) return false;
  const fs::path temp = dir / (".vault.v2.tmp." + suffix);

  const int fd = open(temp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
  if (fd < 0) return false;

  bool ok = (fchmod(fd, 0600) == 0);
  size_t offset = 0;
  while (ok && offset < size) {
    const ssize_t written = write(fd, data + offset, size - offset);
    if (written < 0) {
      if (errno == EINTR) continue;
      ok = false;
      break;
    }
    if (written == 0) {
      ok = false;
      break;
    }
    offset += static_cast<size_t>(written);
  }
  if (ok) ok = (fsync(fd) == 0);
  close(fd);

  if (!ok || rename(temp.c_str(), path.c_str()) != 0) {
    unlink(temp.c_str());
    return false;
  }

  const int dir_fd = open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  if (dir_fd >= 0) {
    (void)fsync(dir_fd);
    close(dir_fd);
  }
  return true;
}

inline void SecureEraseAndRemoveFile(const fs::path& path) {
  if (path.empty()) return;
  const int fd = open(path.c_str(), O_WRONLY | O_NOFOLLOW | O_CLOEXEC);
  if (fd >= 0) {
    struct stat st{};
    if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_uid == getuid() &&
        st.st_size > 0 && static_cast<uint64_t>(st.st_size) <= kMaxVaultFileSize) {
      const size_t total = static_cast<size_t>(st.st_size);
      std::array<uint8_t, 4096> scratch{};
      auto overwrite_pass = [&](bool random_fill) {
        if (lseek(fd, 0, SEEK_SET) != 0) return;
        size_t remaining = total;
        while (remaining > 0) {
          const size_t chunk = std::min(remaining, scratch.size());
          if (random_fill) {
            if (RAND_bytes(scratch.data(), static_cast<int>(chunk)) != 1) {
              std::memset(scratch.data(), 0xA5, chunk);
            }
          } else {
            std::memset(scratch.data(), 0, chunk);
          }
          size_t written_chunk = 0;
          while (written_chunk < chunk) {
            const ssize_t n = write(fd, scratch.data() + written_chunk, chunk - written_chunk);
            if (n < 0) {
              if (errno == EINTR) continue;
              return;
            }
            if (n == 0) return;
            written_chunk += static_cast<size_t>(n);
          }
          remaining -= chunk;
        }
        (void)fsync(fd);
      };
      overwrite_pass(/*random_fill=*/true);
      overwrite_pass(/*random_fill=*/false);
      OPENSSL_cleanse(scratch.data(), scratch.size());
      (void)ftruncate(fd, 0);
      (void)fsync(fd);
    }
    close(fd);
  }
  (void)unlink(path.c_str());
  const auto dir = path.parent_path();
  const int dir_fd = open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  if (dir_fd >= 0) {
    (void)fsync(dir_fd);
    close(dir_fd);
  }
}

enum class FileReadStatus { kOk, kNotFound, kError };

inline FileReadStatus ReadPrivateFile(const fs::path& path, std::vector<uint8_t>* out) {
  if (!out) return FileReadStatus::kError;
  out->clear();
  const int fd = open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
  if (fd < 0) {
    return errno == ENOENT ? FileReadStatus::kNotFound : FileReadStatus::kError;
  }
  struct stat st{};
  if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_uid != getuid() ||
      (st.st_mode & 0077) != 0 || st.st_size < 0 ||
      static_cast<uint64_t>(st.st_size) > kMaxVaultFileSize) {
    close(fd);
    return FileReadStatus::kError;
  }
  out->resize(static_cast<size_t>(st.st_size));
  size_t offset = 0;
  while (offset < out->size()) {
    const ssize_t n = read(fd, out->data() + offset, out->size() - offset);
    if (n < 0) {
      if (errno == EINTR) continue;
      close(fd);
      out->clear();
      return FileReadStatus::kError;
    }
    if (n == 0) break;
    offset += static_cast<size_t>(n);
  }
  close(fd);
  if (offset != out->size()) {
    out->clear();
    return FileReadStatus::kError;
  }
  return FileReadStatus::kOk;
}

inline bool FileExistsNoFollow(const fs::path& path) {
  if (path.empty()) return false;
  struct stat st{};
  return lstat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode);
}

inline bool HkdfSha256Derive(const uint8_t* ikm, size_t ikm_len,
                             const uint8_t salt[kVaultSaltSize],
                             const unsigned char* info, size_t info_len,
                             uint8_t out_key[kVaultKeySize]) {
  if (!ikm || ikm_len == 0) return false;
  std::unique_ptr<EVP_KDF, decltype(&EVP_KDF_free)> kdf(
      EVP_KDF_fetch(nullptr, "HKDF", nullptr), EVP_KDF_free);
  if (!kdf) return false;
  std::unique_ptr<EVP_KDF_CTX, decltype(&EVP_KDF_CTX_free)> kctx(
      EVP_KDF_CTX_new(kdf.get()), EVP_KDF_CTX_free);
  if (!kctx) return false;

  char digest_name[] = "SHA256";
  OSSL_PARAM params[5];
  params[0] = OSSL_PARAM_construct_utf8_string(OSSL_KDF_PARAM_DIGEST, digest_name, 0);
  params[1] = OSSL_PARAM_construct_octet_string(
      OSSL_KDF_PARAM_KEY, const_cast<uint8_t*>(ikm), ikm_len);
  params[2] = OSSL_PARAM_construct_octet_string(
      OSSL_KDF_PARAM_SALT, const_cast<uint8_t*>(salt), kVaultSaltSize);
  params[3] = OSSL_PARAM_construct_octet_string(
      OSSL_KDF_PARAM_INFO, const_cast<unsigned char*>(info), info_len);
  params[4] = OSSL_PARAM_construct_end();

  const bool ok = EVP_KDF_derive(kctx.get(), out_key, kVaultKeySize, params) == 1;
  if (!ok) OPENSSL_cleanse(out_key, kVaultKeySize);
  return ok;
}

inline bool DeriveV2WriteKey(const uint8_t master_key[kVaultKeySize],
                             const uint8_t salt[kVaultSaltSize],
                             uint8_t out_key[kVaultKeySize]) {
  static constexpr unsigned char kInfoV2[] = "io.crossdeck.app.credential-vault.v2";
  return HkdfSha256Derive(master_key, kVaultKeySize, salt, kInfoV2, sizeof(kInfoV2) - 1, out_key);
}

// Legacy v1 key derivation used strictly for one-time migration out of vault.v1.enc.
inline bool DeriveLegacyV1Key(const std::string& hardware_uuid,
                              uint32_t uid,
                              const uint8_t salt[kVaultSaltSize],
                              uint8_t out_key[kVaultKeySize]) {
  if (hardware_uuid.empty()) return false;
  std::string ikm = hardware_uuid + ":" + std::to_string(uid);
  static constexpr unsigned char kInfoV1[] = "io.crossdeck.app.credential-vault.v1";
  const bool ok = HkdfSha256Derive(reinterpret_cast<const uint8_t*>(ikm.data()), ikm.size(),
                                   salt, kInfoV1, sizeof(kInfoV1) - 1, out_key);
  OPENSSL_cleanse(ikm.data(), ikm.size());
  return ok;
}

inline bool DeriveKeyFileWrapKey(const std::string& hardware_uuid,
                                 uint32_t uid,
                                 uint32_t flags,
                                 const uint8_t salt[kVaultSaltSize],
                                 uint8_t out_key[kVaultKeySize]) {
  std::string ikm;
  if (flags == kKeyFileFlagHardwareBound) {
    if (hardware_uuid.empty()) return false;
    ikm = hardware_uuid + ":" + std::to_string(uid);
  } else if (flags == kKeyFileFlagUidOnly) {
    ikm = "uid:" + std::to_string(uid);
  } else {
    return false;
  }
  static constexpr unsigned char kInfoKeyFile[] = "io.crossdeck.app.vault-keyfile.v2";
  const bool ok = HkdfSha256Derive(reinterpret_cast<const uint8_t*>(ikm.data()), ikm.size(),
                                   salt, kInfoKeyFile, sizeof(kInfoKeyFile) - 1, out_key);
  OPENSSL_cleanse(ikm.data(), ikm.size());
  return ok;
}

inline bool WrapMasterKeyBlob(const CleansedKey& master_key,
                              const std::string& hardware_uuid,
                              uint32_t uid,
                              std::vector<uint8_t>* blob) {
  if (!blob) return false;
  blob->clear();

  uint8_t salt[kVaultSaltSize];
  uint8_t iv[kVaultIvSize];
  if (RAND_bytes(salt, sizeof(salt)) != 1 || RAND_bytes(iv, sizeof(iv)) != 1) return false;

  const uint32_t flags = hardware_uuid.empty() ? kKeyFileFlagUidOnly : kKeyFileFlagHardwareBound;
  CleansedKey wrap_key;
  if (!DeriveKeyFileWrapKey(hardware_uuid, uid, flags, salt, wrap_key.bytes.data())) return false;

  uint8_t header[kKeyFileHeaderSize];
  std::memcpy(header, kKeyFileV2Magic.data(), kKeyFileV2Magic.size());
  WriteU32LE(header + 8, kKeyFileV2Version);
  WriteU32LE(header + 12, flags);
  std::memcpy(header + 16, salt, kVaultSaltSize);
  std::memcpy(header + 48, iv, kVaultIvSize);

  blob->resize(kKeyFileTotalSize);
  std::memcpy(blob->data(), header, kKeyFileHeaderSize);

  std::unique_ptr<EVP_CIPHER_CTX, decltype(&EVP_CIPHER_CTX_free)> ctx(
      EVP_CIPHER_CTX_new(), EVP_CIPHER_CTX_free);
  bool ok = false;
  if (ctx) {
    int len = 0;
    int total = 0;
    uint8_t* ciphertext = blob->data() + kKeyFileHeaderSize;
    uint8_t* tag = ciphertext + kVaultKeySize;
    ok = EVP_EncryptInit_ex(ctx.get(), EVP_aes_256_gcm(), nullptr, nullptr, nullptr) == 1 &&
         EVP_CIPHER_CTX_ctrl(ctx.get(), EVP_CTRL_GCM_SET_IVLEN, kVaultIvSize, nullptr) == 1 &&
         EVP_EncryptInit_ex(ctx.get(), nullptr, nullptr, wrap_key.bytes.data(), iv) == 1 &&
         EVP_EncryptUpdate(ctx.get(), nullptr, &len, header,
                           static_cast<int>(kKeyFileHeaderSize)) == 1 &&
         EVP_EncryptUpdate(ctx.get(), ciphertext, &len, master_key.bytes.data(),
                           static_cast<int>(kVaultKeySize)) == 1;
    total += len;
    if (ok) {
      int final_len = 0;
      ok = EVP_EncryptFinal_ex(ctx.get(), ciphertext + total, &final_len) == 1 &&
           static_cast<size_t>(total + final_len) == kVaultKeySize &&
           EVP_CIPHER_CTX_ctrl(ctx.get(), EVP_CTRL_GCM_GET_TAG, kVaultTagSize, tag) == 1;
    }
  }
  if (!ok) blob->clear();
  return ok;
}

inline bool UnwrapMasterKeyBlob(const std::vector<uint8_t>& blob,
                                const std::string& hardware_uuid,
                                uint32_t uid,
                                CleansedKey* out_master_key) {
  if (!out_master_key || blob.size() != kKeyFileTotalSize) return false;
  if (std::memcmp(blob.data(), kKeyFileV2Magic.data(), kKeyFileV2Magic.size()) != 0) return false;
  if (ReadU32LE(blob.data() + 8) != kKeyFileV2Version) return false;
  const uint32_t flags = ReadU32LE(blob.data() + 12);
  const uint8_t* salt = blob.data() + 16;
  const uint8_t* iv = blob.data() + 48;

  CleansedKey wrap_key;
  if (!DeriveKeyFileWrapKey(hardware_uuid, uid, flags, salt, wrap_key.bytes.data())) return false;

  CleansedKey unwrapped;
  std::unique_ptr<EVP_CIPHER_CTX, decltype(&EVP_CIPHER_CTX_free)> ctx(
      EVP_CIPHER_CTX_new(), EVP_CIPHER_CTX_free);
  bool ok = false;
  if (ctx) {
    int len = 0;
    int total = 0;
    const uint8_t* ciphertext = blob.data() + kKeyFileHeaderSize;
    const uint8_t* tag = ciphertext + kVaultKeySize;
    ok = EVP_DecryptInit_ex(ctx.get(), EVP_aes_256_gcm(), nullptr, nullptr, nullptr) == 1 &&
         EVP_CIPHER_CTX_ctrl(ctx.get(), EVP_CTRL_GCM_SET_IVLEN, kVaultIvSize, nullptr) == 1 &&
         EVP_DecryptInit_ex(ctx.get(), nullptr, nullptr, wrap_key.bytes.data(), iv) == 1 &&
         EVP_DecryptUpdate(ctx.get(), nullptr, &len, blob.data(),
                           static_cast<int>(kKeyFileHeaderSize)) == 1 &&
         EVP_DecryptUpdate(ctx.get(), unwrapped.bytes.data(), &len, ciphertext,
                           static_cast<int>(kVaultKeySize)) == 1;
    total += len;
    if (ok) {
      int final_len = 0;
      ok = EVP_CIPHER_CTX_ctrl(ctx.get(), EVP_CTRL_GCM_SET_TAG, kVaultTagSize,
                               const_cast<uint8_t*>(tag)) == 1 &&
           EVP_DecryptFinal_ex(ctx.get(), unwrapped.bytes.data() + total, &final_len) == 1 &&
           static_cast<size_t>(total + final_len) == kVaultKeySize;
    }
  }
  if (!ok) return false;
  std::memcpy(out_master_key->bytes.data(), unwrapped.bytes.data(), kVaultKeySize);
  return true;
}

inline bool SerializeVaultEntries(const std::map<std::string, std::string>& entries,
                                  std::vector<uint8_t>* plaintext) {
  if (!plaintext || entries.size() > kMaxVaultEntries) return false;
  plaintext->clear();
  AppendU32LE(*plaintext, static_cast<uint32_t>(entries.size()));
  for (const auto& [key, value] : entries) {
    if (!ValidStringEntry(key, value)) return false;
    if (plaintext->size() + 8 + key.size() + value.size() > kMaxVaultPlaintextSize) return false;
    AppendU32LE(*plaintext, static_cast<uint32_t>(key.size()));
    plaintext->insert(plaintext->end(), key.begin(), key.end());
    AppendU32LE(*plaintext, static_cast<uint32_t>(value.size()));
    plaintext->insert(plaintext->end(), value.begin(), value.end());
  }
  return true;
}

inline bool DeserializeVaultEntries(const std::vector<uint8_t>& plaintext,
                                    std::map<std::string, std::string>* entries) {
  if (!entries || plaintext.size() < 4 || plaintext.size() > kMaxVaultPlaintextSize) return false;
  entries->clear();
  size_t offset = 0;
  const uint32_t count = ReadU32LE(plaintext.data() + offset);
  offset += 4;
  if (count > kMaxVaultEntries) return false;
  for (uint32_t i = 0; i < count; ++i) {
    if (plaintext.size() - offset < 4) return false;
    const uint32_t key_len = ReadU32LE(plaintext.data() + offset);
    offset += 4;
    if (key_len == 0 || key_len > kMaxKeySize || plaintext.size() - offset < key_len) return false;
    std::string key(reinterpret_cast<const char*>(plaintext.data() + offset), key_len);
    offset += key_len;

    if (plaintext.size() - offset < 4) return false;
    const uint32_t val_len = ReadU32LE(plaintext.data() + offset);
    offset += 4;
    if (val_len == 0 || val_len > kMaxEntrySize || plaintext.size() - offset < val_len) {
      return false;
    }
    std::string value(reinterpret_cast<const char*>(plaintext.data() + offset), val_len);
    offset += val_len;

    entries->insert_or_assign(std::move(key), std::move(value));
  }
  return offset == plaintext.size();
}

inline bool EncryptV2VaultBlob(const std::map<std::string, std::string>& entries,
                               const uint8_t master_key[kVaultKeySize],
                               std::vector<uint8_t>* blob) {
  if (!blob) return false;
  blob->clear();
  CleansedBytes plaintext;
  if (!SerializeVaultEntries(entries, &plaintext.data)) return false;

  uint8_t salt[kVaultSaltSize];
  uint8_t iv[kVaultIvSize];
  if (RAND_bytes(salt, sizeof(salt)) != 1 || RAND_bytes(iv, sizeof(iv)) != 1) return false;

  CleansedKey key;
  if (!DeriveV2WriteKey(master_key, salt, key.bytes.data())) return false;

  uint8_t header[kVaultHeaderSize];
  std::memcpy(header, kVaultV2Magic.data(), kVaultV2Magic.size());
  WriteU32LE(header + 8, kVaultV2FormatVersion);
  WriteU32LE(header + 12, 0u);
  std::memcpy(header + 16, salt, kVaultSaltSize);
  std::memcpy(header + 48, iv, kVaultIvSize);
  WriteU32LE(header + 60, static_cast<uint32_t>(plaintext.data.size()));

  blob->resize(kVaultHeaderSize + plaintext.data.size() + kVaultTagSize);
  std::memcpy(blob->data(), header, kVaultHeaderSize);

  std::unique_ptr<EVP_CIPHER_CTX, decltype(&EVP_CIPHER_CTX_free)> ctx(
      EVP_CIPHER_CTX_new(), EVP_CIPHER_CTX_free);
  bool ok = false;
  if (ctx) {
    int len = 0;
    int total = 0;
    uint8_t* ciphertext = blob->data() + kVaultHeaderSize;
    uint8_t* tag = ciphertext + plaintext.data.size();
    ok = EVP_EncryptInit_ex(ctx.get(), EVP_aes_256_gcm(), nullptr, nullptr, nullptr) == 1 &&
         EVP_CIPHER_CTX_ctrl(ctx.get(), EVP_CTRL_GCM_SET_IVLEN, kVaultIvSize, nullptr) == 1 &&
         EVP_EncryptInit_ex(ctx.get(), nullptr, nullptr, key.bytes.data(), iv) == 1 &&
         EVP_EncryptUpdate(ctx.get(), nullptr, &len, header, static_cast<int>(kVaultHeaderSize)) == 1;
    if (ok && !plaintext.data.empty()) {
      ok = EVP_EncryptUpdate(ctx.get(), ciphertext, &len, plaintext.data.data(),
                             static_cast<int>(plaintext.data.size())) == 1;
      total += len;
    }
    if (ok) {
      int final_len = 0;
      ok = EVP_EncryptFinal_ex(ctx.get(), ciphertext + total, &final_len) == 1 &&
           static_cast<size_t>(total + final_len) == plaintext.data.size() &&
           EVP_CIPHER_CTX_ctrl(ctx.get(), EVP_CTRL_GCM_GET_TAG, kVaultTagSize, tag) == 1;
    }
  }
  if (!ok) blob->clear();
  return ok;
}

inline bool DecryptAesGcmVaultBlob(const std::vector<uint8_t>& blob,
                                   const std::array<uint8_t, 8>& expected_magic,
                                   uint32_t expected_version,
                                   const uint8_t key[kVaultKeySize],
                                   std::map<std::string, std::string>* entries) {
  if (!entries || blob.size() < kVaultHeaderSize + kVaultTagSize || blob.size() > kMaxVaultFileSize) {
    return false;
  }
  if (std::memcmp(blob.data(), expected_magic.data(), expected_magic.size()) != 0) return false;
  if (ReadU32LE(blob.data() + 8) != expected_version) return false;
  if (ReadU32LE(blob.data() + 12) != 0u) return false;

  const uint8_t* iv = blob.data() + 48;
  const uint32_t plaintext_len = ReadU32LE(blob.data() + 60);
  if (plaintext_len > kMaxVaultPlaintextSize ||
      blob.size() != kVaultHeaderSize + static_cast<size_t>(plaintext_len) + kVaultTagSize) {
    return false;
  }

  CleansedBytes plaintext;
  plaintext.data.resize(plaintext_len);
  std::unique_ptr<EVP_CIPHER_CTX, decltype(&EVP_CIPHER_CTX_free)> ctx(
      EVP_CIPHER_CTX_new(), EVP_CIPHER_CTX_free);
  bool ok = false;
  if (ctx) {
    int len = 0;
    int total = 0;
    const uint8_t* ciphertext = blob.data() + kVaultHeaderSize;
    const uint8_t* tag = ciphertext + plaintext_len;
    ok = EVP_DecryptInit_ex(ctx.get(), EVP_aes_256_gcm(), nullptr, nullptr, nullptr) == 1 &&
         EVP_CIPHER_CTX_ctrl(ctx.get(), EVP_CTRL_GCM_SET_IVLEN, kVaultIvSize, nullptr) == 1 &&
         EVP_DecryptInit_ex(ctx.get(), nullptr, nullptr, key, iv) == 1 &&
         EVP_DecryptUpdate(ctx.get(), nullptr, &len, blob.data(),
                           static_cast<int>(kVaultHeaderSize)) == 1;
    if (ok && plaintext_len > 0) {
      ok = EVP_DecryptUpdate(ctx.get(), plaintext.data.data(), &len, ciphertext,
                             static_cast<int>(plaintext_len)) == 1;
      total += len;
    }
    if (ok) {
      int final_len = 0;
      ok = EVP_CIPHER_CTX_ctrl(ctx.get(), EVP_CTRL_GCM_SET_TAG, kVaultTagSize,
                               const_cast<uint8_t*>(tag)) == 1 &&
           EVP_DecryptFinal_ex(ctx.get(), plaintext.data.data() + total, &final_len) == 1 &&
           static_cast<size_t>(total + final_len) == plaintext_len;
    }
  }
  if (!ok) return false;
  return DeserializeVaultEntries(plaintext.data, entries);
}

inline bool DecryptV2VaultBlob(const std::vector<uint8_t>& blob,
                               const uint8_t master_key[kVaultKeySize],
                               std::map<std::string, std::string>* entries) {
  if (blob.size() < kVaultHeaderSize + kVaultTagSize) return false;
  const uint8_t* salt = blob.data() + 16;
  CleansedKey key;
  if (!DeriveV2WriteKey(master_key, salt, key.bytes.data())) return false;
  return DecryptAesGcmVaultBlob(blob, kVaultV2Magic, kVaultV2FormatVersion, key.bytes.data(),
                                entries);
}

inline bool DecryptLegacyV1VaultBlob(const std::vector<uint8_t>& blob,
                                     const std::string& hardware_uuid,
                                     uint32_t uid,
                                     std::map<std::string, std::string>* entries) {
  if (blob.size() < kVaultHeaderSize + kVaultTagSize) return false;
  const uint8_t* salt = blob.data() + 16;
  CleansedKey key;
  if (!DeriveLegacyV1Key(hardware_uuid, uid, salt, key.bytes.data())) return false;
  return DecryptAesGcmVaultBlob(blob, kLegacyV1Magic, kLegacyV1FormatVersion, key.bytes.data(),
                                entries);
}

// Helper for writing legacy v1 blobs strictly inside unit tests.
inline bool EncryptLegacyV1VaultBlobForTest(const std::map<std::string, std::string>& entries,
                                            const std::string& hardware_uuid,
                                            uint32_t uid,
                                            std::vector<uint8_t>* blob) {
  if (!blob) return false;
  blob->clear();
  CleansedBytes plaintext;
  if (!SerializeVaultEntries(entries, &plaintext.data)) return false;

  uint8_t salt[kVaultSaltSize];
  uint8_t iv[kVaultIvSize];
  if (RAND_bytes(salt, sizeof(salt)) != 1 || RAND_bytes(iv, sizeof(iv)) != 1) return false;

  CleansedKey key;
  if (!DeriveLegacyV1Key(hardware_uuid, uid, salt, key.bytes.data())) return false;

  uint8_t header[kVaultHeaderSize];
  std::memcpy(header, kLegacyV1Magic.data(), kLegacyV1Magic.size());
  WriteU32LE(header + 8, kLegacyV1FormatVersion);
  WriteU32LE(header + 12, 0u);
  std::memcpy(header + 16, salt, kVaultSaltSize);
  std::memcpy(header + 48, iv, kVaultIvSize);
  WriteU32LE(header + 60, static_cast<uint32_t>(plaintext.data.size()));

  blob->resize(kVaultHeaderSize + plaintext.data.size() + kVaultTagSize);
  std::memcpy(blob->data(), header, kVaultHeaderSize);

  std::unique_ptr<EVP_CIPHER_CTX, decltype(&EVP_CIPHER_CTX_free)> ctx(
      EVP_CIPHER_CTX_new(), EVP_CIPHER_CTX_free);
  bool ok = false;
  if (ctx) {
    int len = 0;
    int total = 0;
    uint8_t* ciphertext = blob->data() + kVaultHeaderSize;
    uint8_t* tag = ciphertext + plaintext.data.size();
    ok = EVP_EncryptInit_ex(ctx.get(), EVP_aes_256_gcm(), nullptr, nullptr, nullptr) == 1 &&
         EVP_CIPHER_CTX_ctrl(ctx.get(), EVP_CTRL_GCM_SET_IVLEN, kVaultIvSize, nullptr) == 1 &&
         EVP_EncryptInit_ex(ctx.get(), nullptr, nullptr, key.bytes.data(), iv) == 1 &&
         EVP_EncryptUpdate(ctx.get(), nullptr, &len, header, static_cast<int>(kVaultHeaderSize)) == 1;
    if (ok && !plaintext.data.empty()) {
      ok = EVP_EncryptUpdate(ctx.get(), ciphertext, &len, plaintext.data.data(),
                             static_cast<int>(plaintext.data.size())) == 1;
      total += len;
    }
    if (ok) {
      int final_len = 0;
      ok = EVP_EncryptFinal_ex(ctx.get(), ciphertext + total, &final_len) == 1 &&
           static_cast<size_t>(total + final_len) == plaintext.data.size() &&
           EVP_CIPHER_CTX_ctrl(ctx.get(), EVP_CTRL_GCM_GET_TAG, kVaultTagSize, tag) == 1;
    }
  }
  if (!ok) blob->clear();
  return ok;
}

enum class FileVaultStatus { kOk, kNotFound, kCorrupt, kIoError };
enum class KeychainReadStatus { kOk, kNotFound, kDeferred, kUnavailable };
enum class MigrationOutcome { kAlreadyDone, kMigratedWithData, kMigratedEmpty, kDeferred, kFailed };

struct VaultBackendHooks {
  fs::path vault_dir;
  std::string hardware_uuid;
  uint32_t uid = 0;

  // Read 32-byte v2 master key from macOS login Keychain.
  std::function<KeychainReadStatus(bool allow_interactive, CleansedKey* out_key, int* out_os_status)>
      load_keychain_master_key;

  // Best-effort sync of the 32-byte CSPRNG master key to macOS login Keychain.
  // Never deletes a locked/protected existing Keychain entry.
  std::function<bool(const CleansedKey& key, bool allow_interactive, int* out_os_status)>
      store_keychain_master_key;

  // Read legacy Keychain entries for one-time migration (never deletes them).
  std::function<KeychainReadStatus(bool allow_interactive,
                                   const std::vector<std::string>& remembered_targets,
                                   std::map<std::string, std::string>* out_entries)>
      read_legacy_keychain;

  // Optional non-secret diagnostic sink for the calling thread.
  std::function<void(const std::string& detail)> set_last_error;
};

class VaultEngine {
 public:
  explicit VaultEngine(VaultBackendHooks hooks) : hooks_(std::move(hooks)) {}

  fs::path LegacyV1VaultFilePath() const {
    return hooks_.vault_dir.empty() ? fs::path{} : hooks_.vault_dir / "vault.v1.enc";
  }
  fs::path LegacyV1MigratedMarkerPath() const {
    return hooks_.vault_dir.empty() ? fs::path{} : hooks_.vault_dir / "vault.v1.migrated";
  }
  fs::path VaultV2FilePath() const {
    return hooks_.vault_dir.empty() ? fs::path{} : hooks_.vault_dir / "vault.v2.enc";
  }
  fs::path VaultV2KeyFilePath() const {
    return hooks_.vault_dir.empty() ? fs::path{} : hooks_.vault_dir / "vault.v2.key";
  }
  fs::path VaultV2MigratedMarkerPath() const {
    return hooks_.vault_dir.empty() ? fs::path{} : hooks_.vault_dir / "vault.v2.migrated";
  }

  FileVaultStatus ReadKeyFile(CleansedKey* out_key) const {
    if (!out_key) return FileVaultStatus::kIoError;
    const auto path = VaultV2KeyFilePath();
    if (path.empty()) return FileVaultStatus::kIoError;
    std::vector<uint8_t> blob;
    const auto read_status = ReadPrivateFile(path, &blob);
    if (read_status == FileReadStatus::kNotFound) return FileVaultStatus::kNotFound;
    if (read_status != FileReadStatus::kOk) return FileVaultStatus::kIoError;
    if (!UnwrapMasterKeyBlob(blob, hooks_.hardware_uuid, hooks_.uid, out_key)) {
      return FileVaultStatus::kCorrupt;
    }
    return FileVaultStatus::kOk;
  }

  bool WriteKeyFileVerified(const CleansedKey& master_key) const {
    const auto path = VaultV2KeyFilePath();
    if (path.empty()) return false;
    std::vector<uint8_t> blob;
    if (!WrapMasterKeyBlob(master_key, hooks_.hardware_uuid, hooks_.uid, &blob)) {
      return false;
    }
    if (!WritePrivateFileAtomic(path, blob.data(), blob.size())) {
      ReportError("keyfile write failed: errno=" + std::to_string(errno));
      return false;
    }
    CleansedKey verified;
    if (ReadKeyFile(&verified) != FileVaultStatus::kOk ||
        CRYPTO_memcmp(verified.bytes.data(), master_key.bytes.data(), kVaultKeySize) != 0) {
      ReportError("keyfile readback verification failed");
      return false;
    }
    return true;
  }

  FileVaultStatus OpenV2Vault(const CleansedKey& master_key, CleansedEntryMap* out) const {
    if (!out) return FileVaultStatus::kIoError;
    const auto path = VaultV2FilePath();
    if (path.empty()) return FileVaultStatus::kIoError;
    std::vector<uint8_t> blob;
    const auto read_status = ReadPrivateFile(path, &blob);
    if (read_status == FileReadStatus::kNotFound) return FileVaultStatus::kNotFound;
    if (read_status != FileReadStatus::kOk) return FileVaultStatus::kIoError;
    if (!DecryptV2VaultBlob(blob, master_key.bytes.data(), &out->entries)) {
      return FileVaultStatus::kCorrupt;
    }
    return FileVaultStatus::kOk;
  }

  bool WriteV2VaultVerified(const CleansedKey& master_key,
                            const std::map<std::string, std::string>& entries,
                            const std::string* verify_key = nullptr,
                            const std::string* verify_value = nullptr) const {
    const auto path = VaultV2FilePath();
    if (path.empty()) return false;
    std::vector<uint8_t> blob;
    if (!EncryptV2VaultBlob(entries, master_key.bytes.data(), &blob)) {
      ReportError("v2 vault encryption failed");
      return false;
    }
    if (!WritePrivateFileAtomic(path, blob.data(), blob.size())) {
      ReportError("v2 vault write failed: errno=" + std::to_string(errno));
      return false;
    }
    CleansedEntryMap verified;
    if (OpenV2Vault(master_key, &verified) != FileVaultStatus::kOk) {
      ReportError("v2 vault readback failed");
      return false;
    }
    if (verify_key && verify_value) {
      const auto it = verified.entries.find(*verify_key);
      if (it == verified.entries.end() || it->second != *verify_value) {
        ReportError("v2 vault entry verification mismatch");
        return false;
      }
      return true;
    }
    return verified.entries.size() == entries.size();
  }

  void WriteV2MigrationMarker() const {
    const auto marker = VaultV2MigratedMarkerPath();
    if (marker.empty()) return;
    static constexpr uint8_t kMarkerContent[] = "v2\n";
    (void)WritePrivateFileAtomic(marker, kMarkerContent, sizeof(kMarkerContent) - 1);
  }

  void CleanupLegacyV1Artifacts() const {
    const auto v1_path = LegacyV1VaultFilePath();
    if (FileExistsNoFollow(v1_path)) {
      SecureEraseAndRemoveFile(v1_path);
    }
    const auto v1_marker = LegacyV1MigratedMarkerPath();
    if (FileExistsNoFollow(v1_marker)) {
      SecureEraseAndRemoveFile(v1_marker);
    }
  }

  MigrationOutcome EnsureMigratedToV2Vault(bool allow_interactive,
                                           const std::vector<std::string>& remembered_targets,
                                           CleansedKey* out_master_key = nullptr) const {
    const auto v2_path = VaultV2FilePath();
    const auto v2_marker = VaultV2MigratedMarkerPath();
    const auto v1_path = LegacyV1VaultFilePath();
    if (v2_path.empty() || v2_marker.empty()) {
      ReportError("vault directory unavailable");
      return MigrationOutcome::kFailed;
    }

    const bool has_v2_file = FileExistsNoFollow(v2_path);
    const bool has_v1_file = FileExistsNoFollow(v1_path);

    if (has_v2_file) {
      CleansedKey key;
      const auto resolve = ResolveMasterKeyForExistingV2Vault(allow_interactive, &key);
      if (resolve == KeychainReadStatus::kDeferred) return MigrationOutcome::kDeferred;
      if (resolve != KeychainReadStatus::kOk) return MigrationOutcome::kFailed;
      if (has_v1_file) {
        CleansedEntryMap verified;
        if (OpenV2Vault(key, &verified) == FileVaultStatus::kOk) {
          CleanupLegacyV1Artifacts();
        }
      }
      if (out_master_key) {
        std::memcpy(out_master_key->bytes.data(), key.bytes.data(), kVaultKeySize);
      }
      return MigrationOutcome::kAlreadyDone;
    }

    if (has_v1_file) {
      std::vector<uint8_t> legacy_blob;
      if (ReadPrivateFile(v1_path, &legacy_blob) != FileReadStatus::kOk) {
        ReportError("legacy v1 vault read failed");
        return MigrationOutcome::kFailed;
      }
      CleansedEntryMap migrated;
      if (!DecryptLegacyV1VaultBlob(legacy_blob, hooks_.hardware_uuid, hooks_.uid,
                                    &migrated.entries)) {
        ReportError("legacy v1 vault decrypt failed");
        return MigrationOutcome::kFailed;
      }

      CleansedKey master_key;
      const auto key_status =
          ProvisionMasterKey(allow_interactive, /*reuse_existing_key=*/true, &master_key);
      if (key_status == KeychainReadStatus::kDeferred) return MigrationOutcome::kDeferred;
      if (key_status != KeychainReadStatus::kOk) return MigrationOutcome::kFailed;

      if (!WriteV2VaultVerified(master_key, migrated.entries)) {
        return MigrationOutcome::kFailed;
      }
      CleanupLegacyV1Artifacts();
      WriteV2MigrationMarker();
      if (out_master_key) {
        std::memcpy(out_master_key->bytes.data(), master_key.bytes.data(), kVaultKeySize);
      }
      return migrated.entries.empty() ? MigrationOutcome::kMigratedEmpty
                                      : MigrationOutcome::kMigratedWithData;
    }

    if (FileExistsNoFollow(v2_marker)) {
      if (out_master_key) {
        const auto key_status = LoadAnyUsableMasterKey(allow_interactive, out_master_key);
        if (key_status == KeychainReadStatus::kDeferred) return MigrationOutcome::kDeferred;
      }
      return MigrationOutcome::kAlreadyDone;
    }

    // Neither vault.v2.enc nor vault.v1.enc exists yet: import any accessible
    // legacy Keychain entries without deleting protected Keychain root items.
    CleansedEntryMap migrated;
    if (hooks_.read_legacy_keychain) {
      const auto legacy_status =
          hooks_.read_legacy_keychain(allow_interactive, remembered_targets, &migrated.entries);
      if (legacy_status == KeychainReadStatus::kDeferred) return MigrationOutcome::kDeferred;
    }

    CleansedKey master_key;
    const auto key_status =
        ProvisionMasterKey(allow_interactive, /*reuse_existing_key=*/true, &master_key);
    if (key_status == KeychainReadStatus::kDeferred) return MigrationOutcome::kDeferred;
    if (key_status != KeychainReadStatus::kOk) return MigrationOutcome::kFailed;

    if (!WriteV2VaultVerified(master_key, migrated.entries)) {
      return MigrationOutcome::kFailed;
    }

    // Intentionally preserve protected legacy Keychain root entries rather than
    // deleting them during migration.
    WriteV2MigrationMarker();
    if (out_master_key) {
      std::memcpy(out_master_key->bytes.data(), master_key.bytes.data(), kVaultKeySize);
    }
    return migrated.entries.empty() ? MigrationOutcome::kMigratedEmpty
                                    : MigrationOutcome::kMigratedWithData;
  }

  bool LoadEntry(const std::string& entry_key,
                 bool allow_interactive,
                 std::string* out_value,
                 bool* missing = nullptr) const {
    if (missing) *missing = false;
    if (!out_value) return false;
    out_value->clear();

    CleansedKey master_key;
    const auto migration = EnsureMigratedToV2Vault(allow_interactive, {}, &master_key);
    if (migration == MigrationOutcome::kDeferred || migration == MigrationOutcome::kFailed) {
      return false;
    }

    if (!FileExistsNoFollow(VaultV2FilePath())) {
      if (missing) *missing = true;
      return false;
    }

    CleansedEntryMap vault;
    const auto status = OpenV2Vault(master_key, &vault);
    if (status == FileVaultStatus::kNotFound) {
      if (missing) *missing = true;
      return false;
    }
    if (status != FileVaultStatus::kOk) {
      ReportError("v2 vault open failed during load");
      return false;
    }

    const auto it = vault.entries.find(entry_key);
    if (it == vault.entries.end()) {
      if (missing) *missing = true;
      return false;
    }
    if (it->second.empty() || it->second.size() > kMaxEntrySize) return false;
    *out_value = it->second;
    return true;
  }

  bool SaveEntry(const std::string& entry_key,
                 const std::string& value,
                 bool allow_interactive) const {
    if (!ValidStringEntry(entry_key, value)) {
      ReportError("invalid credential entry size");
      return false;
    }

    CleansedKey master_key;
    const auto migration = EnsureMigratedToV2Vault(allow_interactive, {}, &master_key);
    if (migration == MigrationOutcome::kDeferred) {
      ReportError("credential store deferred in background access mode");
      return false;
    }

    const bool has_v2_file = FileExistsNoFollow(VaultV2FilePath());
    if (migration == MigrationOutcome::kFailed) {
      // Never discard recoverable data while running in non-interactive
      // background mode if an existing vault.v2.enc might still be unlocked
      // interactively in the foreground.
      if (!allow_interactive && has_v2_file) {
        ReportError("v2 vault unreadable in background mode");
        return false;
      }
      // Recover cleanly when Keychain ACL rejects a self-signed app update
      // (e.g., OSStatus -25293 errSecAuthFailed / -128 errSecUserCanceled /
      // headless -25308) or when a legacy v1 file is unreadable. Reuse an
      // already readable master key if v2 is absent or if the local keyfile is
      // valid (corrupt vault.v2.enc); otherwise generate a fresh 32-byte
      // CSPRNG master key persisted to 0600 vault.v2.key without touching any
      // locked Keychain entry.
      const bool has_valid_keyfile = (ReadKeyFile(&master_key) == FileVaultStatus::kOk);
      if (!has_valid_keyfile) {
        const bool reuse_existing = !has_v2_file;
        const auto prov = ProvisionMasterKey(allow_interactive, reuse_existing, &master_key);
        if (prov != KeychainReadStatus::kOk) return false;
      }
    } else if (!has_v2_file) {
      const auto prov =
          ProvisionMasterKey(allow_interactive, /*reuse_existing_key=*/true, &master_key);
      if (prov != KeychainReadStatus::kOk) return false;
    }

    CleansedEntryMap vault;
    const auto status = OpenV2Vault(master_key, &vault);
    if (status == FileVaultStatus::kIoError) {
      ReportError("v2 vault I/O error during save");
      return false;
    }
    if (status == FileVaultStatus::kCorrupt) {
      vault.entries.clear();
    }

    if (status == FileVaultStatus::kOk) {
      const auto it = vault.entries.find(entry_key);
      if (it != vault.entries.end() && it->second == value) return true;
    }
    vault.entries[entry_key] = value;
    if (!WriteV2VaultVerified(master_key, vault.entries, &entry_key, &value)) return false;
    WriteV2MigrationMarker();
    return true;
  }

  bool RemoveEntry(const std::string& entry_key, bool allow_interactive) const {
    CleansedKey master_key;
    const auto migration = EnsureMigratedToV2Vault(allow_interactive, {}, &master_key);
    if (migration == MigrationOutcome::kDeferred || migration == MigrationOutcome::kFailed) {
      return false;
    }
    if (!FileExistsNoFollow(VaultV2FilePath())) return true;

    CleansedEntryMap vault;
    const auto status = OpenV2Vault(master_key, &vault);
    if (status == FileVaultStatus::kNotFound) return true;
    if (status == FileVaultStatus::kCorrupt) {
      vault.entries.clear();
      return WriteV2VaultVerified(master_key, vault.entries);
    }
    if (status != FileVaultStatus::kOk) return false;

    if (vault.entries.erase(entry_key) == 0) return true;
    return WriteV2VaultVerified(master_key, vault.entries);
  }

 private:
  void ReportError(const std::string& detail) const {
    if (hooks_.set_last_error) hooks_.set_last_error(detail);
  }

  // Resolve the master key that decrypts an existing vault.v2.enc.
  // 1. Prefer the per-user 0600 wrapped keyfile (vault.v2.key), which survives
  //    every self-signed macOS update without triggering Keychain ACL prompts
  //    or -25293 errSecAuthFailed errors.
  // 2. Fall back to macOS login Keychain (e.g., upgrading from v1.7.13-39 /
  //    v1.8.0 where only the Keychain copy existed); if it decrypts
  //    vault.v2.enc, mirror the recovered key into 0600 vault.v2.key so all
  //    subsequent updates survive seamlessly.
  KeychainReadStatus ResolveMasterKeyForExistingV2Vault(bool allow_interactive,
                                                        CleansedKey* out_key) const {
    CleansedKey file_key;
    const auto keyfile_status = ReadKeyFile(&file_key);
    if (keyfile_status == FileVaultStatus::kOk) {
      CleansedEntryMap probe;
      const auto vault_status = OpenV2Vault(file_key, &probe);
      if (vault_status == FileVaultStatus::kOk) {
        std::memcpy(out_key->bytes.data(), file_key.bytes.data(), kVaultKeySize);
        return KeychainReadStatus::kOk;
      }
      if (vault_status == FileVaultStatus::kIoError) {
        ReportError("v2 vault I/O error with local keyfile");
        return KeychainReadStatus::kUnavailable;
      }
      // keyfile did not decrypt vault.v2.enc (e.g. out-of-sync restore); try Keychain below.
    }

    if (hooks_.load_keychain_master_key) {
      CleansedKey kc_key;
      int os_status = 0;
      const auto kc_status = hooks_.load_keychain_master_key(allow_interactive, &kc_key, &os_status);
      if (kc_status == KeychainReadStatus::kOk) {
        CleansedEntryMap probe;
        if (OpenV2Vault(kc_key, &probe) == FileVaultStatus::kOk) {
          // Self-heal: persist wrapped copy to 0600 vault.v2.key so future
          // self-signed updates never lose access if Keychain ACL invalidates.
          if (keyfile_status != FileVaultStatus::kOk ||
              CRYPTO_memcmp(file_key.bytes.data(), kc_key.bytes.data(), kVaultKeySize) != 0) {
            (void)WriteKeyFileVerified(kc_key);
          }
          std::memcpy(out_key->bytes.data(), kc_key.bytes.data(), kVaultKeySize);
          return KeychainReadStatus::kOk;
        }
        ReportError("v2 vault decrypt failed with Keychain master key");
        return KeychainReadStatus::kUnavailable;
      }
      if (kc_status == KeychainReadStatus::kDeferred) {
        ReportError("Keychain master key deferred: OSStatus=" + std::to_string(os_status));
        return KeychainReadStatus::kDeferred;
      }
      if (os_status != 0) {
        ReportError("Keychain master key unavailable: OSStatus=" + std::to_string(os_status));
      } else {
        ReportError("v2 vault master key unavailable");
      }
      return kc_status;
    }

    ReportError("v2 vault master key unavailable");
    return KeychainReadStatus::kNotFound;
  }

  KeychainReadStatus LoadAnyUsableMasterKey(bool allow_interactive, CleansedKey* out_key) const {
    if (ReadKeyFile(out_key) == FileVaultStatus::kOk) {
      return KeychainReadStatus::kOk;
    }
    if (hooks_.load_keychain_master_key) {
      int os_status = 0;
      const auto kc_status = hooks_.load_keychain_master_key(allow_interactive, out_key, &os_status);
      if (kc_status == KeychainReadStatus::kOk) {
        (void)WriteKeyFileVerified(*out_key);
        return KeychainReadStatus::kOk;
      }
      return kc_status;
    }
    return KeychainReadStatus::kNotFound;
  }

  KeychainReadStatus ProvisionMasterKey(bool allow_interactive,
                                        bool reuse_existing_key,
                                        CleansedKey* out_key) const {
    if (reuse_existing_key) {
      if (ReadKeyFile(out_key) == FileVaultStatus::kOk) {
        return KeychainReadStatus::kOk;
      }
      if (hooks_.load_keychain_master_key) {
        int os_status = 0;
        const auto kc_status =
            hooks_.load_keychain_master_key(allow_interactive, out_key, &os_status);
        if (kc_status == KeychainReadStatus::kOk) {
          if (!WriteKeyFileVerified(*out_key)) return KeychainReadStatus::kUnavailable;
          return KeychainReadStatus::kOk;
        }
        if (kc_status == KeychainReadStatus::kDeferred && !allow_interactive) {
          return KeychainReadStatus::kDeferred;
        }
      }
    }

    CleansedKey generated;
    if (RAND_bytes(generated.bytes.data(), static_cast<int>(kVaultKeySize)) != 1) {
      ReportError("CSPRNG master key generation failed");
      return KeychainReadStatus::kUnavailable;
    }

    // Persist the random 32-byte master key to the per-user 0600 machine-bound
    // keyfile first so self-signed builds remain durable across every update
    // and in headless/locked-Keychain environments.
    if (!WriteKeyFileVerified(generated)) {
      return KeychainReadStatus::kUnavailable;
    }

    // Best-effort silent mirror to standard macOS login Keychain without ever
    // deleting a locked/protected existing entry or blocking saves.
    if (hooks_.store_keychain_master_key) {
      int os_status = 0;
      (void)hooks_.store_keychain_master_key(generated, /*allow_interactive=*/false, &os_status);
    }

    std::memcpy(out_key->bytes.data(), generated.bytes.data(), kVaultKeySize);
    return KeychainReadStatus::kOk;
  }

  VaultBackendHooks hooks_;
};

}  // namespace crossdesk::credential_store::macos_vault

#endif  // !defined(_WIN32)
#endif  // _CROSSDESK_MACOS_VAULT_CORE_H_
