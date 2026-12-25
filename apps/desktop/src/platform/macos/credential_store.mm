#include "credential_store.h"

#import <Foundation/Foundation.h>
#import <Security/Security.h>
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <fcntl.h>
#include <openssl/core_names.h>
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/kdf.h>
#include <openssl/params.h>
#include <openssl/rand.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace crossdesk::credential_store {
namespace {
namespace fs = std::filesystem;

// The desktop client holds its per-user single-instance lease. Serialize its
// UI and worker threads across each read/modify/write of the shared store.
std::mutex vault_mutex;
constexpr size_t kMaxEntrySize = 1025;
constexpr size_t kMaxKeySize = 512;
constexpr uint32_t kMaxVaultEntries = 4096;
constexpr size_t kMaxVaultPlaintextSize = 2 * 1024 * 1024;

// Encrypted vault format:
//   [0..7]   magic ("CDVLT01\0" for legacy v1, "CDVLT02\0" for Keychain-rooted v2)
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

void WriteU32LE(uint8_t* dst, uint32_t value) {
  dst[0] = static_cast<uint8_t>(value & 0xFFu);
  dst[1] = static_cast<uint8_t>((value >> 8) & 0xFFu);
  dst[2] = static_cast<uint8_t>((value >> 16) & 0xFFu);
  dst[3] = static_cast<uint8_t>((value >> 24) & 0xFFu);
}

uint32_t ReadU32LE(const uint8_t* src) {
  return static_cast<uint32_t>(src[0]) |
         (static_cast<uint32_t>(src[1]) << 8) |
         (static_cast<uint32_t>(src[2]) << 16) |
         (static_cast<uint32_t>(src[3]) << 24);
}

void AppendU32LE(std::vector<uint8_t>& out, uint32_t value) {
  uint8_t buf[4];
  WriteU32LE(buf, value);
  out.insert(out.end(), buf, buf + 4);
}

std::string EntryKeyUtf8(Purpose purpose, const std::string& target) {
  return std::string(purpose == Purpose::Connection ? "connection/" : "unlock/") + target;
}

NSDictionary* Query(NSString* service, NSString* account) {
  return @{(__bridge id)kSecClass: (__bridge id)kSecClassGenericPassword,
           (__bridge id)kSecAttrService: service, (__bridge id)kSecAttrAccount: account};
}

NSDictionary* VaultQuery() {
  return Query(@"CrossDeck Saved Passwords", @"CrossDeck/v1");
}

NSDictionary* MasterKeyQuery() {
  return Query(@"CrossDeck Vault Master Key", @"io.crossdeck.app/vault-master-key/v2");
}

NSDictionary* LegacyQuery(Purpose purpose, NSString* target) {
  return Query(purpose == Purpose::Connection ? @"CrossDeck Connection" : @"CrossDeck Windows Unlock",
               target);
}

NSString* EntryKey(Purpose purpose, NSString* target) {
  return [(purpose == Purpose::Connection ? @"connection/" : @"unlock/") stringByAppendingString:target];
}

// The file-based login keychain uses a process-wide UI setting. Hold the vault
// mutex throughout the scope and restore the caller's setting on every exit.
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
class Interaction {
 public:
  explicit Interaction(bool silent) {
    if (silent) {
      allowed_ = SecKeychainGetUserInteractionAllowed(&previous_) == errSecSuccess &&
                 (!previous_ || SecKeychainSetUserInteractionAllowed(false) == errSecSuccess);
      restore_ = allowed_ && previous_;
    }
  }
  ~Interaction() { if (restore_) SecKeychainSetUserInteractionAllowed(previous_); }
  bool allowed() const { return allowed_; }

 private:
  Boolean previous_ = false;
  bool allowed_ = true;
  bool restore_ = false;
};

// Build a SecAccessRef anchored to the calling app's current Designated
// Requirement (which for the fixed 20-year CrossDeck release certificate is
// pinned to the leaf certificate hash, allowing seamless silent access across
// updates signed with the same release certificate).
SecAccessRef CreateSelfAnchoredKeychainAccess() {
  SecTrustedApplicationRef trusted_app = nullptr;
  if (SecTrustedApplicationCreateFromPath(nullptr, &trusted_app) != errSecSuccess ||
      trusted_app == nullptr) {
    return nullptr;
  }
  SecAccessRef access = nullptr;
  NSArray* trusted_list = @[ (__bridge id)trusted_app ];
  const OSStatus status = SecAccessCreate(
      CFSTR("CrossDeck Vault Master Key"), (__bridge CFArrayRef)trusted_list, &access);
  CFRelease(trusted_app);
  if (status != errSecSuccess) {
    if (access) CFRelease(access);
    return nullptr;
  }
  return access;
}
#pragma clang diagnostic pop

OSStatus Read(NSDictionary* query, NSData** data) {
  NSMutableDictionary* search = [query mutableCopy];
  search[(__bridge id)kSecReturnData] = @YES;
  CFTypeRef result = nullptr;
  const OSStatus status = SecItemCopyMatching((__bridge CFDictionaryRef)search, &result);
  *data = CFBridgingRelease(result);
  return status;
}

OSStatus Delete(NSDictionary* query) {
  return SecItemDelete((__bridge CFDictionaryRef)query);
}

bool AbsentOrDeleted(OSStatus status) {
  return status == errSecSuccess || status == errSecItemNotFound;
}

bool Valid(id data) {
  return [data isKindOfClass:[NSData class]] && [data length] > 0 && [data length] <= kMaxEntrySize;
}

bool ValidStringEntry(const std::string& key, const std::string& value) {
  return !key.empty() && key.size() <= kMaxKeySize &&
         !value.empty() && value.size() <= kMaxEntrySize;
}

bool RemoveLegacy(NSDictionary* query) {
  Interaction silent(true);
  return silent.allowed() && AbsentOrDeleted(Delete(query));
}

NSData* SigningRequirement() {
  SecCodeRef code = nullptr;
  SecRequirementRef requirement = nullptr;
  CFDataRef bytes = nullptr;
  if (SecCodeCopySelf(kSecCSDefaultFlags, &code) == errSecSuccess &&
      SecCodeCopyDesignatedRequirement(code, kSecCSDefaultFlags, &requirement) == errSecSuccess)
    SecRequirementCopyData(requirement, kSecCSDefaultFlags, &bytes);
  if (requirement) CFRelease(requirement);
  if (code) CFRelease(code);
  return CFBridgingRelease(bytes);
}

bool DetectAppleDeveloperIdSigned() {
  @autoreleasepool {
    SecCodeRef code = nullptr;
    SecRequirementRef requirement = nullptr;
    CFStringRef requirement_string = nullptr;
    bool is_developer_id = false;
    if (SecCodeCopySelf(kSecCSDefaultFlags, &code) == errSecSuccess &&
        SecCodeCopyDesignatedRequirement(code, kSecCSDefaultFlags, &requirement) == errSecSuccess &&
        SecRequirementCopyString(requirement, kSecCSDefaultFlags, &requirement_string) ==
            errSecSuccess &&
        requirement_string != nullptr) {
      NSString* req = (__bridge NSString*)requirement_string;
      if ([req containsString:@"anchor apple generic"] &&
          ![req containsString:@"cdhash"] &&
          SecCodeCheckValidity(code, kSecCSDefaultFlags, requirement) == errSecSuccess) {
        is_developer_id = true;
      }
    }
    if (requirement_string) CFRelease(requirement_string);
    if (requirement) CFRelease(requirement);
    if (code) CFRelease(code);
    return is_developer_id;
  }
}

// Apple Developer ID builds store entries directly in the native Keychain
// vault. Self-signed release builds (fixed 20-year leaf certificate) store a
// 32-byte CSPRNG master key in macOS Keychain anchored via SecAccessCreate and
// encrypt `vault.v2.enc` with HKDF-derived per-write AES-256-GCM keys.
bool UseKeychainMasterKeyVault() {
  static const bool use_vault = !DetectAppleDeveloperIdSigned();
  return use_vault;
}

// Legacy helper retained ONLY for one-time migration decryption of existing
// `vault.v1.enc` files; never used to encrypt new data.
std::string ReadLegacyHardwarePlatformUuid() {
  CFMutableDictionaryRef matching = IOServiceMatching("IOPlatformExpertDevice");
  if (!matching) return {};
  // IOServiceGetMatchingService consumes one reference to `matching`.
  io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, matching);
  if (service == IO_OBJECT_NULL) return {};
  CFTypeRef property = IORegistryEntryCreateCFProperty(
      service, CFSTR(kIOPlatformUUIDKey), kCFAllocatorDefault, 0);
  IOObjectRelease(service);
  if (!property) return {};
  std::string uuid;
  if (CFGetTypeID(property) == CFStringGetTypeID()) {
    CFStringRef str = static_cast<CFStringRef>(property);
    const CFIndex max_size =
        CFStringGetMaximumSizeForEncoding(CFStringGetLength(str), kCFStringEncodingUTF8) + 1;
    if (max_size > 1) {
      std::string buffer(static_cast<std::size_t>(max_size), '\0');
      if (CFStringGetCString(str, buffer.data(), max_size, kCFStringEncodingUTF8)) {
        uuid = buffer.c_str();
      }
    }
  }
  CFRelease(property);
  return uuid;
}

fs::path ResolveVaultDirectory() {
  NSURL* support = [NSFileManager.defaultManager
      URLForDirectory:NSApplicationSupportDirectory
             inDomain:NSUserDomainMask
    appropriateForURL:nil
               create:YES
                error:nullptr];
  if (support && support.fileSystemRepresentation) {
    return fs::path(support.fileSystemRepresentation) / "io.crossdeck.app";
  }
  const char* home = std::getenv("HOME");
  if (home && home[0]) {
    return fs::path(home) / "Library" / "Application Support" / "io.crossdeck.app";
  }
  return {};
}

bool EnsureVaultDirectory(const fs::path& directory) {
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

std::string RandomHexSuffix() {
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

bool WritePrivateFileAtomic(const fs::path& path, const uint8_t* data, size_t size) {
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

void SecureEraseAndRemoveFile(const fs::path& path) {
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

FileReadStatus ReadPrivateFile(const fs::path& path, std::vector<uint8_t>* out) {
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

bool HkdfSha256Derive(const uint8_t* ikm, size_t ikm_len,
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

bool DeriveV2WriteKey(const uint8_t master_key[kVaultKeySize],
                      const uint8_t salt[kVaultSaltSize],
                      uint8_t out_key[kVaultKeySize]) {
  static constexpr unsigned char kInfoV2[] = "io.crossdeck.app.credential-vault.v2";
  return HkdfSha256Derive(master_key, kVaultKeySize, salt, kInfoV2, sizeof(kInfoV2) - 1, out_key);
}

// Legacy v1 key derivation used strictly for one-time migration out of vault.v1.enc.
bool DeriveLegacyV1Key(const std::string& hardware_uuid,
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

bool SerializeVaultEntries(const std::map<std::string, std::string>& entries,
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

bool DeserializeVaultEntries(const std::vector<uint8_t>& plaintext,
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

bool EncryptV2VaultBlob(const std::map<std::string, std::string>& entries,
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

bool DecryptAesGcmVaultBlob(const std::vector<uint8_t>& blob,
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

bool DecryptV2VaultBlob(const std::vector<uint8_t>& blob,
                        const uint8_t master_key[kVaultKeySize],
                        std::map<std::string, std::string>* entries) {
  if (blob.size() < kVaultHeaderSize + kVaultTagSize) return false;
  const uint8_t* salt = blob.data() + 16;
  CleansedKey key;
  if (!DeriveV2WriteKey(master_key, salt, key.bytes.data())) return false;
  return DecryptAesGcmVaultBlob(blob, kVaultV2Magic, kVaultV2FormatVersion, key.bytes.data(),
                                entries);
}

bool DecryptLegacyV1VaultBlob(const std::vector<uint8_t>& blob,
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

enum class MasterKeyStatus { kOk, kNotFound, kDeferred, kError };

MasterKeyStatus LoadMasterKeyFromKeychain(bool allow_interactive, CleansedKey* out_key) {
  if (!out_key) return MasterKeyStatus::kError;
  NSData* data = nil;
  OSStatus status = errSecItemNotFound;
  {
    Interaction silent(true);
    if (!silent.allowed()) return MasterKeyStatus::kDeferred;
    status = Read(MasterKeyQuery(), &data);
  }
  if (status == errSecInteractionNotAllowed) {
    if (!allow_interactive) return MasterKeyStatus::kDeferred;
    Interaction interactive(false);
    status = Read(MasterKeyQuery(), &data);
  }
  if (status == errSecItemNotFound) return MasterKeyStatus::kNotFound;
  if (status != errSecSuccess) {
    return status == errSecInteractionNotAllowed ? MasterKeyStatus::kDeferred
                                                 : MasterKeyStatus::kError;
  }
  if (![data isKindOfClass:[NSData class]] || data.length != kVaultKeySize) {
    return MasterKeyStatus::kError;
  }
  std::memcpy(out_key->bytes.data(), data.bytes, kVaultKeySize);
  return MasterKeyStatus::kOk;
}

MasterKeyStatus EnsureMasterKeyInKeychain(bool allow_interactive, CleansedKey* out_key) {
  if (!out_key) return MasterKeyStatus::kError;
  const auto existing = LoadMasterKeyFromKeychain(allow_interactive, out_key);
  if (existing != MasterKeyStatus::kNotFound) return existing;

  CleansedKey generated;
  if (RAND_bytes(generated.bytes.data(), static_cast<int>(kVaultKeySize)) != 1) {
    return MasterKeyStatus::kError;
  }

  OSStatus add_status = errSecSuccess;
  @autoreleasepool {
    NSMutableData* key_data =
        [NSMutableData dataWithBytes:generated.bytes.data() length:kVaultKeySize];
    if (!key_data) return MasterKeyStatus::kError;

    SecAccessRef access = CreateSelfAnchoredKeychainAccess();
    NSMutableDictionary* item = [MasterKeyQuery() mutableCopy];
    item[(__bridge id)kSecAttrLabel] = @"CrossDeck Vault Master Key";
    item[(__bridge id)kSecValueData] = key_data;
    item[(__bridge id)kSecAttrAccessible] =
        (__bridge id)kSecAttrAccessibleWhenUnlockedThisDeviceOnly;
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    if (access != nullptr) {
      item[(__bridge id)kSecAttrAccess] = (__bridge id)access;
    }
#pragma clang diagnostic pop

    {
      Interaction interaction(!allow_interactive);
      if (!interaction.allowed()) {
        if (access) CFRelease(access);
        OPENSSL_cleanse(key_data.mutableBytes, key_data.length);
        return MasterKeyStatus::kDeferred;
      }
      add_status = SecItemAdd((__bridge CFDictionaryRef)item, nullptr);
      if (add_status == errSecParam && access != nullptr) {
        // Retry with SecAccessRef alone if the login keychain rejects combining
        // kSecAttrAccess with kSecAttrAccessible on an older macOS version.
        [item removeObjectForKey:(__bridge id)kSecAttrAccessible];
        add_status = SecItemAdd((__bridge CFDictionaryRef)item, nullptr);
      }
    }

    if (access) CFRelease(access);
    OPENSSL_cleanse(key_data.mutableBytes, key_data.length);
  }

  if (add_status == errSecDuplicateItem) {
    return LoadMasterKeyFromKeychain(allow_interactive, out_key);
  }
  if (add_status != errSecSuccess) {
    return add_status == errSecInteractionNotAllowed ? MasterKeyStatus::kDeferred
                                                     : MasterKeyStatus::kError;
  }

  // Verify the stored Keychain master key can be read back identically.
  CleansedKey verified;
  const auto verify_status = LoadMasterKeyFromKeychain(allow_interactive, &verified);
  if (verify_status != MasterKeyStatus::kOk ||
      CRYPTO_memcmp(verified.bytes.data(), generated.bytes.data(), kVaultKeySize) != 0) {
    return MasterKeyStatus::kError;
  }
  std::memcpy(out_key->bytes.data(), generated.bytes.data(), kVaultKeySize);
  return MasterKeyStatus::kOk;
}

enum class FileVaultStatus { kOk, kNotFound, kCorrupt, kIoError };

fs::path LegacyV1VaultFilePath() {
  const auto dir = ResolveVaultDirectory();
  return dir.empty() ? fs::path{} : dir / "vault.v1.enc";
}

fs::path LegacyV1MigratedMarkerPath() {
  const auto dir = ResolveVaultDirectory();
  return dir.empty() ? fs::path{} : dir / "vault.v1.migrated";
}

fs::path VaultV2FilePath() {
  const auto dir = ResolveVaultDirectory();
  return dir.empty() ? fs::path{} : dir / "vault.v2.enc";
}

fs::path VaultV2MigratedMarkerPath() {
  const auto dir = ResolveVaultDirectory();
  return dir.empty() ? fs::path{} : dir / "vault.v2.migrated";
}

bool FileExistsNoFollow(const fs::path& path) {
  if (path.empty()) return false;
  struct stat st{};
  return lstat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode);
}

FileVaultStatus OpenV2Vault(const CleansedKey& master_key, CleansedEntryMap* out) {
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
                          const std::string* verify_value = nullptr) {
  const auto path = VaultV2FilePath();
  if (path.empty()) return false;
  std::vector<uint8_t> blob;
  if (!EncryptV2VaultBlob(entries, master_key.bytes.data(), &blob)) {
    return false;
  }
  if (!WritePrivateFileAtomic(path, blob.data(), blob.size())) return false;
  CleansedEntryMap verified;
  if (OpenV2Vault(master_key, &verified) != FileVaultStatus::kOk) return false;
  if (verify_key && verify_value) {
    const auto it = verified.entries.find(*verify_key);
    return it != verified.entries.end() && it->second == *verify_value;
  }
  return verified.entries.size() == entries.size();
}

void WriteV2MigrationMarker() {
  const auto marker = VaultV2MigratedMarkerPath();
  if (marker.empty()) return;
  static constexpr uint8_t kMarkerContent[] = "v2\n";
  (void)WritePrivateFileAtomic(marker, kMarkerContent, sizeof(kMarkerContent) - 1);
}

enum class MigrationOutcome { kAlreadyDone, kMigratedWithData, kMigratedEmpty, kDeferred, kFailed };

void ImportKeychainDictionary(NSDictionary* dict, std::map<std::string, std::string>& entries) {
  if (![dict isKindOfClass:[NSDictionary class]]) return;
  for (id raw_key in dict) {
    if (![raw_key isKindOfClass:[NSString class]]) continue;
    id raw_val = dict[raw_key];
    if (!Valid(raw_val)) continue;
    const char* utf8_key = [(NSString*)raw_key UTF8String];
    if (!utf8_key || !utf8_key[0]) continue;
    NSData* data = (NSData*)raw_val;
    std::string key(utf8_key);
    std::string value(static_cast<const char*>(data.bytes), data.length);
    if (ValidStringEntry(key, value)) {
      entries[std::move(key)] = std::move(value);
    } else if (!value.empty()) {
      OPENSSL_cleanse(value.data(), value.size());
    }
  }
}

void ImportSilentLegacyTargets(const std::vector<std::string>& targets,
                               std::map<std::string, std::string>& entries) {
  if (targets.empty()) return;
  Interaction silent(true);
  if (!silent.allowed()) return;
  for (const auto& target : targets) {
    NSString* account = [NSString stringWithUTF8String:target.c_str()];
    if (!account) continue;
    const std::string key = EntryKeyUtf8(Purpose::Connection, target);
    if (entries.count(key)) continue;
    NSData* data = nil;
    if (Read(LegacyQuery(Purpose::Connection, account), &data) == errSecSuccess && Valid(data)) {
      std::string value(static_cast<const char*>(data.bytes), data.length);
      if (ValidStringEntry(key, value)) {
        entries[key] = std::move(value);
      } else if (!value.empty()) {
        OPENSSL_cleanse(value.data(), value.size());
      }
    }
  }
}

void CleanupLegacyV1Artifacts() {
  const auto v1_path = LegacyV1VaultFilePath();
  if (FileExistsNoFollow(v1_path)) {
    SecureEraseAndRemoveFile(v1_path);
  }
  const auto v1_marker = LegacyV1MigratedMarkerPath();
  if (FileExistsNoFollow(v1_marker)) {
    SecureEraseAndRemoveFile(v1_marker);
  }
}

// Smoothly migrate any legacy `vault.v1.enc` (hardware-UUID derived) or legacy
// Keychain entries into `vault.v2.enc` protected by a 32-byte CSPRNG master key
// stored in macOS Keychain. Never delete protected Keychain root items.
MigrationOutcome EnsureMigratedToV2Vault(bool allow_interactive,
                                         const std::vector<std::string>& remembered_targets,
                                         CleansedKey* out_master_key = nullptr) {
  const auto v2_path = VaultV2FilePath();
  const auto v2_marker = VaultV2MigratedMarkerPath();
  const auto v1_path = LegacyV1VaultFilePath();
  if (v2_path.empty() || v2_marker.empty()) return MigrationOutcome::kFailed;

  const bool has_v2_file = FileExistsNoFollow(v2_path);
  const bool has_v1_file = FileExistsNoFollow(v1_path);

  if (has_v2_file) {
    CleansedKey key;
    const auto key_status = LoadMasterKeyFromKeychain(allow_interactive, &key);
    if (key_status == MasterKeyStatus::kDeferred) return MigrationOutcome::kDeferred;
    if (key_status != MasterKeyStatus::kOk) return MigrationOutcome::kFailed;
    if (has_v1_file) {
      // Confirm v2 is readable before securely wiping any leftover v1 file.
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
      return MigrationOutcome::kFailed;
    }
    CleansedEntryMap migrated;
    const std::string hardware_uuid = ReadLegacyHardwarePlatformUuid();
    if (!DecryptLegacyV1VaultBlob(legacy_blob, hardware_uuid, static_cast<uint32_t>(getuid()),
                                  &migrated.entries)) {
      return MigrationOutcome::kFailed;
    }

    CleansedKey master_key;
    const auto key_status = EnsureMasterKeyInKeychain(allow_interactive, &master_key);
    if (key_status == MasterKeyStatus::kDeferred) return MigrationOutcome::kDeferred;
    if (key_status != MasterKeyStatus::kOk) return MigrationOutcome::kFailed;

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
      const auto key_status = LoadMasterKeyFromKeychain(allow_interactive, out_master_key);
      if (key_status == MasterKeyStatus::kDeferred) return MigrationOutcome::kDeferred;
      if (key_status == MasterKeyStatus::kError) return MigrationOutcome::kFailed;
    }
    return MigrationOutcome::kAlreadyDone;
  }

  // Neither vault.v2.enc nor vault.v1.enc exists yet: import any accessible
  // legacy Keychain entries without deleting protected Keychain root items.
  NSData* keychain_data = nil;
  OSStatus status = errSecItemNotFound;
  {
    Interaction silent(true);
    if (!silent.allowed()) return MigrationOutcome::kDeferred;
    status = Read(VaultQuery(), &keychain_data);
  }

  bool had_keychain_vault = false;
  if (status == errSecSuccess) {
    had_keychain_vault = true;
  } else if (status == errSecInteractionNotAllowed) {
    if (!allow_interactive) return MigrationOutcome::kDeferred;
    Interaction interactive(false);
    status = Read(VaultQuery(), &keychain_data);
    if (status == errSecSuccess) {
      had_keychain_vault = true;
    } else if (status == errSecInteractionNotAllowed) {
      return MigrationOutcome::kDeferred;
    }
  }

  CleansedEntryMap migrated;
  if (had_keychain_vault && keychain_data) {
    id decoded = [NSPropertyListSerialization propertyListWithData:keychain_data
                                                           options:NSPropertyListImmutable
                                                            format:nil
                                                             error:nil];
    if ([decoded isKindOfClass:[NSDictionary class]]) {
      ImportKeychainDictionary((NSDictionary*)decoded, migrated.entries);
    }
  }
  ImportSilentLegacyTargets(remembered_targets, migrated.entries);

  CleansedKey master_key;
  const auto key_status = EnsureMasterKeyInKeychain(allow_interactive, &master_key);
  if (key_status == MasterKeyStatus::kDeferred) return MigrationOutcome::kDeferred;
  if (key_status != MasterKeyStatus::kOk) return MigrationOutcome::kFailed;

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

// Native macOS Keychain vault (used for Apple Developer ID signed builds).
struct KeychainVault {
  NSMutableDictionary<NSString*, NSData*>* entries;
  bool exists;
  OSStatus status = errSecSuccess;

  bool Open() {
    NSData* data = nil;
    status = Read(VaultQuery(), &data);
    exists = status == errSecSuccess;
    if (status == errSecItemNotFound) {
      entries = [NSMutableDictionary dictionary];
      return true;
    }
    if (!exists) return false;
    id decoded = [NSPropertyListSerialization propertyListWithData:data
        options:NSPropertyListMutableContainers format:nil error:nil];
    if (![decoded isKindOfClass:[NSMutableDictionary class]]) return false;
    entries = decoded;
    return true;
  }

  bool Write() {
    NSData* data = [NSPropertyListSerialization dataWithPropertyList:entries
        format:NSPropertyListBinaryFormat_v1_0 options:0 error:nil];
    if (!data) return false;
    NSDictionary* query = VaultQuery();
    NSDictionary* changes = @{(__bridge id)kSecValueData: data};
    if (exists) {
      status = SecItemUpdate((__bridge CFDictionaryRef)query, (__bridge CFDictionaryRef)changes);
    } else {
      NSMutableDictionary* item = [query mutableCopy];
      [item addEntriesFromDictionary:changes];
      item[(__bridge id)kSecAttrAccessible] = (__bridge id)kSecAttrAccessibleWhenUnlockedThisDeviceOnly;
      status = SecItemAdd((__bridge CFDictionaryRef)item, nullptr);
      exists = status == errSecSuccess;
    }
    return status == errSecSuccess;
  }

  bool StoreVerified(NSString* key, NSData* data) {
    if ([entries[key] isEqual:data]) return true;
    entries[key] = data;
    KeychainVault verified{};
    return Write() && verified.Open() && [verified.entries[key] isEqual:data];
  }
};

// Only touch old items referenced by remembered devices. An old item's own
// access policy can prevent migration until that device is manually selected.
void MigrateAccessibleConnections(KeychainVault& vault, const std::vector<std::string>& targets) {
  Interaction silent(true);
  if (!silent.allowed()) return;
  NSMutableDictionary<NSString*, NSData*>* imported = [NSMutableDictionary dictionary];
  for (const auto& target : targets) {
    NSString* account = [NSString stringWithUTF8String:target.c_str()];
    if (!account) continue;
    NSString* key = EntryKey(Purpose::Connection, account);
    if (vault.entries[key]) continue;
    NSData* data = nil;
    if (Read(LegacyQuery(Purpose::Connection, account), &data) == errSecSuccess && Valid(data)) {
      vault.entries[key] = data;
      imported[account] = data;
    }
  }
  if (!imported.count || !vault.Write()) return;
  KeychainVault verified{};
  if (!verified.Open()) return;
  for (NSString* account in imported) {
    if ([verified.entries[EntryKey(Purpose::Connection, account)] isEqual:imported[account]])
      Delete(LegacyQuery(Purpose::Connection, account));
  }
}
}  // namespace

bool PrepareMacKeychain(const std::string& cache_directory,
                        const std::vector<std::string>& remembered_targets) {
  @autoreleasepool {
    std::lock_guard lock(vault_mutex);
    if (UseKeychainMasterKeyVault()) {
      const auto outcome = EnsureMigratedToV2Vault(true, remembered_targets);
      return outcome == MigrationOutcome::kMigratedWithData;
    }

    NSString* cache_ns = [NSString stringWithUTF8String:cache_directory.c_str()];
    if (!cache_ns) return false;
    NSString* marker = [cache_ns stringByAppendingPathComponent:@"macos-keychain-access-v1"];
    NSData* identity = SigningRequirement();
    if (identity && [identity isEqual:[NSData dataWithContentsOfFile:marker]]) return false;

    KeychainVault vault{};
    const bool ready = vault.Open() && (vault.exists || vault.Write());
    if (ready) MigrateAccessibleConnections(vault, remembered_targets);
    // Remember a completed attempt or an explicit refusal. A temporary vault
    // failure can retry next launch. This marker grants no Keychain access.
    if (identity && (ready || vault.status == errSecUserCanceled || vault.status == errSecAuthFailed))
      [identity writeToFile:marker atomically:YES];
    return ready;
  }
}

bool Available(Purpose) {
  if (UseKeychainMasterKeyVault()) {
    @autoreleasepool {
      return !ResolveVaultDirectory().empty();
    }
  }
  return true;
}

bool Load(Purpose purpose, const std::string& target, Secret& result, bool* missing) {
  if (missing) *missing = false;
  @autoreleasepool {
    std::lock_guard lock(vault_mutex);
    if (UseKeychainMasterKeyVault()) {
      const bool allow_interactive = ScopedAccess::Current() != ScopedAccess::Mode::Background;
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
      if (status != FileVaultStatus::kOk) return false;

      const std::string key = EntryKeyUtf8(purpose, target);
      const auto it = vault.entries.find(key);
      if (it == vault.entries.end()) {
        if (missing) *missing = true;
        return false;
      }
      if (it->second.empty() || it->second.size() > kMaxEntrySize) return false;
      result.text = it->second;
      return true;
    }

    Interaction interaction(ScopedAccess::Current() == ScopedAccess::Mode::Background);
    KeychainVault vault{};
    if (!interaction.allowed() || !vault.Open()) return false;
    NSString* account = [NSString stringWithUTF8String:target.c_str()];
    if (!account) return false;
    NSString* key = EntryKey(purpose, account);
    NSData* data = vault.entries[key];
    if (!data) {
      // The old item's ACL still applies. Keep it if migration cannot finish.
      NSDictionary* legacy = LegacyQuery(purpose, account);
      OSStatus status;
      {
        const bool selected = purpose == Purpose::Connection &&
                              ScopedAccess::Current() == ScopedAccess::Mode::SelectedConnection;
        Interaction legacy_access(!selected);
        if (!legacy_access.allowed()) return false;
        status = Read(legacy, &data);
      }
      if (missing) *missing = status == errSecItemNotFound;
      if (status != errSecSuccess || !Valid(data)) return false;
      // A failed migration must not discard a password the user just authorized.
      Interaction silent(true);
      if (silent.allowed() && vault.StoreVerified(key, data))
        Delete(legacy);
    }
    if (!Valid(data)) return false;
    result.text.assign(static_cast<const char*>(data.bytes), data.length);
    return true;
  }
}

bool Save(Purpose purpose, const std::string& target, const Secret& value) {
  if (value.text.empty() || value.text.size() > kMaxEntrySize) return false;
  @autoreleasepool {
    std::lock_guard lock(vault_mutex);
    if (UseKeychainMasterKeyVault()) {
      const bool allow_interactive = ScopedAccess::Current() != ScopedAccess::Mode::Background;
      CleansedKey master_key;
      const auto migration = EnsureMigratedToV2Vault(allow_interactive, {}, &master_key);
      if (migration == MigrationOutcome::kDeferred) return false;

      if (migration == MigrationOutcome::kFailed) {
        // Only generate a fresh master key if the Keychain item is genuinely
        // absent (never overwrite an existing locked Keychain entry).
        const auto probe = LoadMasterKeyFromKeychain(allow_interactive, &master_key);
        if (probe != MasterKeyStatus::kNotFound) return false;
        if (EnsureMasterKeyInKeychain(allow_interactive, &master_key) != MasterKeyStatus::kOk) {
          return false;
        }
      } else if (!FileExistsNoFollow(VaultV2FilePath())) {
        if (EnsureMasterKeyInKeychain(allow_interactive, &master_key) != MasterKeyStatus::kOk) {
          return false;
        }
      }

      CleansedEntryMap vault;
      const auto status = OpenV2Vault(master_key, &vault);
      if (status == FileVaultStatus::kIoError) return false;
      if (status == FileVaultStatus::kCorrupt) {
        vault.entries.clear();
      }

      const std::string key = EntryKeyUtf8(purpose, target);
      if (!ValidStringEntry(key, value.text)) return false;
      if (status == FileVaultStatus::kOk) {
        const auto it = vault.entries.find(key);
        if (it != vault.entries.end() && it->second == value.text) return true;
      }
      vault.entries[key] = value.text;
      if (!WriteV2VaultVerified(master_key, vault.entries, &key, &value.text)) return false;
      WriteV2MigrationMarker();
      return true;
    }

    Interaction interaction(ScopedAccess::Current() == ScopedAccess::Mode::Background);
    KeychainVault vault{};
    if (!interaction.allowed() || !vault.Open()) return false;
    NSString* account = [NSString stringWithUTF8String:target.c_str()];
    if (!account) return false;
    NSString* key = EntryKey(purpose, account);
    NSData* data = [NSData dataWithBytes:value.text.data() length:value.text.size()];
    if (!vault.StoreVerified(key, data)) return false;
    RemoveLegacy(LegacyQuery(purpose, account));
    return true;
  }
}

bool Remove(Purpose purpose, const std::string& target) {
  @autoreleasepool {
    std::lock_guard lock(vault_mutex);
    if (UseKeychainMasterKeyVault()) {
      const bool allow_interactive = ScopedAccess::Current() != ScopedAccess::Mode::Background;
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

      const std::string key = EntryKeyUtf8(purpose, target);
      if (vault.entries.erase(key) == 0) return true;
      return WriteV2VaultVerified(master_key, vault.entries);
    }

    Interaction interaction(ScopedAccess::Current() == ScopedAccess::Mode::Background);
    if (!interaction.allowed()) return false;
    NSString* account = [NSString stringWithUTF8String:target.c_str()];
    if (!account) return false;
    KeychainVault vault{};
    if (!vault.Open()) return false;
    // Delete the fallback first, so it cannot reappear after a partial failure.
    if (!RemoveLegacy(LegacyQuery(purpose, account))) return false;
    NSString* key = EntryKey(purpose, account);
    if (!vault.entries[key]) return true;
    [vault.entries removeObjectForKey:key];
    return vault.Write();
  }
}
}  // namespace crossdesk::credential_store
