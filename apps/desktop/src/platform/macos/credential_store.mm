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

// Hardware-bound encrypted vault format (v1):
//   [0..7]   magic ("CDVLT01\0")
//   [8..11]  version (uint32 LE = 1)
//   [12..15] flags (uint32 LE = 0)
//   [16..47] salt (32 random bytes, rotated on every write)
//   [48..59] iv (12 random bytes for AES-256-GCM, rotated on every write)
//   [60..63] plaintext_len (uint32 LE)
//   [64..]   ciphertext (plaintext_len bytes) + GCM tag (16 bytes)
// The full 64-byte header is authenticated as AES-256-GCM AAD.
constexpr std::array<uint8_t, 8> kVaultMagic = {'C', 'D', 'V', 'L', 'T', '0', '1', '\0'};
constexpr uint32_t kVaultFormatVersion = 1;
constexpr size_t kVaultSaltSize = 32;
constexpr size_t kVaultIvSize = 12;
constexpr size_t kVaultKeySize = 32;
constexpr size_t kVaultTagSize = 16;
constexpr size_t kVaultHeaderSize = 8 + 4 + 4 + kVaultSaltSize + kVaultIvSize + 4;
constexpr size_t kMaxVaultFileSize = kVaultHeaderSize + kMaxVaultPlaintextSize + kVaultTagSize;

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

// Developer ID builds keep the native macOS Keychain backend (trusted across
// updates). Self-signed / ad-hoc builds use the hardware-bound encrypted vault
// to avoid repeated login keychain authorization prompts after every update.
bool UseHardwareBoundVault() {
  static const bool use_vault = !DetectAppleDeveloperIdSigned();
  return use_vault;
}

std::string ReadHardwarePlatformUuid() {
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

const std::string& HardwarePlatformUuid() {
  static const std::string uuid = ReadHardwarePlatformUuid();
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
  const fs::path temp = dir / (".vault.v1.tmp." + suffix);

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

bool DeriveHardwareVaultKey(const std::string& hardware_uuid,
                            uint32_t uid,
                            const uint8_t salt[kVaultSaltSize],
                            uint8_t out_key[kVaultKeySize]) {
  if (hardware_uuid.empty()) return false;
  std::string ikm = hardware_uuid + ":" + std::to_string(uid);
  static constexpr unsigned char kInfo[] = "io.crossdeck.app.credential-vault.v1";

  std::unique_ptr<EVP_KDF, decltype(&EVP_KDF_free)> kdf(
      EVP_KDF_fetch(nullptr, "HKDF", nullptr), EVP_KDF_free);
  if (!kdf) {
    OPENSSL_cleanse(ikm.data(), ikm.size());
    return false;
  }
  std::unique_ptr<EVP_KDF_CTX, decltype(&EVP_KDF_CTX_free)> kctx(
      EVP_KDF_CTX_new(kdf.get()), EVP_KDF_CTX_free);
  if (!kctx) {
    OPENSSL_cleanse(ikm.data(), ikm.size());
    return false;
  }

  char digest_name[] = "SHA256";
  OSSL_PARAM params[5];
  params[0] = OSSL_PARAM_construct_utf8_string(OSSL_KDF_PARAM_DIGEST, digest_name, 0);
  params[1] = OSSL_PARAM_construct_octet_string(
      OSSL_KDF_PARAM_KEY, const_cast<char*>(ikm.data()), ikm.size());
  params[2] = OSSL_PARAM_construct_octet_string(
      OSSL_KDF_PARAM_SALT, const_cast<uint8_t*>(salt), kVaultSaltSize);
  params[3] = OSSL_PARAM_construct_octet_string(
      OSSL_KDF_PARAM_INFO, const_cast<unsigned char*>(kInfo), sizeof(kInfo) - 1);
  params[4] = OSSL_PARAM_construct_end();

  const bool ok = EVP_KDF_derive(kctx.get(), out_key, kVaultKeySize, params) == 1;
  OPENSSL_cleanse(ikm.data(), ikm.size());
  if (!ok) OPENSSL_cleanse(out_key, kVaultKeySize);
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

bool EncryptVaultBlob(const std::map<std::string, std::string>& entries,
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

  uint8_t key[kVaultKeySize];
  if (!DeriveHardwareVaultKey(hardware_uuid, uid, salt, key)) return false;

  uint8_t header[kVaultHeaderSize];
  std::memcpy(header, kVaultMagic.data(), kVaultMagic.size());
  WriteU32LE(header + 8, kVaultFormatVersion);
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
         EVP_EncryptInit_ex(ctx.get(), nullptr, nullptr, key, iv) == 1 &&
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
  OPENSSL_cleanse(key, sizeof(key));
  if (!ok) blob->clear();
  return ok;
}

bool DecryptVaultBlob(const std::vector<uint8_t>& blob,
                      const std::string& hardware_uuid,
                      uint32_t uid,
                      std::map<std::string, std::string>* entries) {
  if (!entries || blob.size() < kVaultHeaderSize + kVaultTagSize || blob.size() > kMaxVaultFileSize) {
    return false;
  }
  if (std::memcmp(blob.data(), kVaultMagic.data(), kVaultMagic.size()) != 0) return false;
  if (ReadU32LE(blob.data() + 8) != kVaultFormatVersion) return false;
  if (ReadU32LE(blob.data() + 12) != 0u) return false;

  const uint8_t* salt = blob.data() + 16;
  const uint8_t* iv = blob.data() + 48;
  const uint32_t plaintext_len = ReadU32LE(blob.data() + 60);
  if (plaintext_len > kMaxVaultPlaintextSize ||
      blob.size() != kVaultHeaderSize + static_cast<size_t>(plaintext_len) + kVaultTagSize) {
    return false;
  }

  uint8_t key[kVaultKeySize];
  if (!DeriveHardwareVaultKey(hardware_uuid, uid, salt, key)) return false;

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
  OPENSSL_cleanse(key, sizeof(key));
  if (!ok) return false;
  return DeserializeVaultEntries(plaintext.data, entries);
}

enum class FileVaultStatus { kOk, kNotFound, kCorrupt, kIoError };

fs::path VaultFilePath() {
  const auto dir = ResolveVaultDirectory();
  return dir.empty() ? fs::path{} : dir / "vault.v1.enc";
}

fs::path VaultMigratedMarkerPath() {
  const auto dir = ResolveVaultDirectory();
  return dir.empty() ? fs::path{} : dir / "vault.v1.migrated";
}

FileVaultStatus OpenHardwareVault(CleansedEntryMap* out) {
  if (!out) return FileVaultStatus::kIoError;
  const auto path = VaultFilePath();
  if (path.empty()) return FileVaultStatus::kIoError;
  std::vector<uint8_t> blob;
  const auto read_status = ReadPrivateFile(path, &blob);
  if (read_status == FileReadStatus::kNotFound) return FileVaultStatus::kNotFound;
  if (read_status != FileReadStatus::kOk) return FileVaultStatus::kIoError;
  if (!DecryptVaultBlob(blob, HardwarePlatformUuid(), static_cast<uint32_t>(getuid()),
                        &out->entries)) {
    return FileVaultStatus::kCorrupt;
  }
  return FileVaultStatus::kOk;
}

bool WriteHardwareVaultVerified(const std::map<std::string, std::string>& entries,
                                const std::string* verify_key = nullptr,
                                const std::string* verify_value = nullptr) {
  const auto path = VaultFilePath();
  if (path.empty()) return false;
  std::vector<uint8_t> blob;
  if (!EncryptVaultBlob(entries, HardwarePlatformUuid(), static_cast<uint32_t>(getuid()), &blob)) {
    return false;
  }
  if (!WritePrivateFileAtomic(path, blob.data(), blob.size())) return false;
  CleansedEntryMap verified;
  if (OpenHardwareVault(&verified) != FileVaultStatus::kOk) return false;
  if (verify_key && verify_value) {
    const auto it = verified.entries.find(*verify_key);
    return it != verified.entries.end() && it->second == *verify_value;
  }
  return verified.entries.size() == entries.size();
}

void WriteMigrationMarker() {
  const auto marker = VaultMigratedMarkerPath();
  if (marker.empty()) return;
  static constexpr uint8_t kMarkerContent[] = "v1\n";
  (void)WritePrivateFileAtomic(marker, kMarkerContent, sizeof(kMarkerContent) - 1);
}

bool FileExistsNoFollow(const fs::path& path) {
  if (path.empty()) return false;
  struct stat st{};
  return lstat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode);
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
                               std::map<std::string, std::string>& entries,
                               NSMutableArray<NSString*>* imported_accounts) {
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
        [imported_accounts addObject:account];
      } else if (!value.empty()) {
        OPENSSL_cleanse(value.data(), value.size());
      }
    }
  }
}

// One-time migration from the legacy macOS login Keychain item into the
// hardware-bound AES-256-GCM vault. Once `vault.v1.enc` or `vault.v1.migrated`
// exists, Keychain is never touched again across all subsequent updates.
MigrationOutcome EnsureMigratedToHardwareVault(bool allow_interactive,
                                               const std::vector<std::string>& remembered_targets) {
  const auto vault_path = VaultFilePath();
  const auto marker_path = VaultMigratedMarkerPath();
  if (vault_path.empty() || marker_path.empty()) return MigrationOutcome::kFailed;

  if (FileExistsNoFollow(vault_path) || FileExistsNoFollow(marker_path)) {
    return MigrationOutcome::kAlreadyDone;
  }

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
    if (!allow_interactive) {
      return MigrationOutcome::kDeferred;
    }
    Interaction interactive(false);
    status = Read(VaultQuery(), &keychain_data);
    if (status == errSecSuccess) {
      had_keychain_vault = true;
    } else {
      // User declined or Keychain is locked/unavailable: initialize an empty
      // vault and record completion so we never re-prompt or hang.
      CleansedEntryMap empty;
      (void)WriteHardwareVaultVerified(empty.entries);
      WriteMigrationMarker();
      return MigrationOutcome::kMigratedEmpty;
    }
  } else if (status != errSecItemNotFound) {
    CleansedEntryMap empty;
    (void)WriteHardwareVaultVerified(empty.entries);
    WriteMigrationMarker();
    return MigrationOutcome::kMigratedEmpty;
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

  NSMutableArray<NSString*>* imported_legacy_accounts = [NSMutableArray array];
  ImportSilentLegacyTargets(remembered_targets, migrated.entries, imported_legacy_accounts);

  if (!WriteHardwareVaultVerified(migrated.entries)) {
    return MigrationOutcome::kFailed;
  }

  // Safely clean up legacy Keychain items without triggering another prompt.
  {
    Interaction silent(true);
    if (silent.allowed()) {
      if (had_keychain_vault) (void)Delete(VaultQuery());
      for (NSString* account in imported_legacy_accounts) {
        (void)Delete(LegacyQuery(Purpose::Connection, account));
      }
    }
  }

  WriteMigrationMarker();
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
    if (UseHardwareBoundVault()) {
      const auto outcome = EnsureMigratedToHardwareVault(true, remembered_targets);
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
  if (UseHardwareBoundVault()) {
    @autoreleasepool {
      return !HardwarePlatformUuid().empty() && !ResolveVaultDirectory().empty();
    }
  }
  return true;
}

bool Load(Purpose purpose, const std::string& target, Secret& result, bool* missing) {
  if (missing) *missing = false;
  @autoreleasepool {
    std::lock_guard lock(vault_mutex);
    if (UseHardwareBoundVault()) {
      const bool allow_interactive = ScopedAccess::Current() != ScopedAccess::Mode::Background;
      const auto migration = EnsureMigratedToHardwareVault(allow_interactive, {});
      if (migration == MigrationOutcome::kDeferred || migration == MigrationOutcome::kFailed) {
        return false;
      }

      CleansedEntryMap vault;
      const auto status = OpenHardwareVault(&vault);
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
    if (UseHardwareBoundVault()) {
      const bool allow_interactive = ScopedAccess::Current() != ScopedAccess::Mode::Background;
      const auto migration = EnsureMigratedToHardwareVault(allow_interactive, {});
      if (migration == MigrationOutcome::kDeferred || migration == MigrationOutcome::kFailed) {
        return false;
      }

      CleansedEntryMap vault;
      const auto status = OpenHardwareVault(&vault);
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
      if (!WriteHardwareVaultVerified(vault.entries, &key, &value.text)) return false;
      WriteMigrationMarker();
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
    if (UseHardwareBoundVault()) {
      const bool allow_interactive = ScopedAccess::Current() != ScopedAccess::Mode::Background;
      const auto migration = EnsureMigratedToHardwareVault(allow_interactive, {});
      if (migration == MigrationOutcome::kDeferred || migration == MigrationOutcome::kFailed) {
        return false;
      }

      CleansedEntryMap vault;
      const auto status = OpenHardwareVault(&vault);
      if (status == FileVaultStatus::kNotFound) return true;
      if (status == FileVaultStatus::kCorrupt) {
        vault.entries.clear();
        return WriteHardwareVaultVerified(vault.entries);
      }
      if (status != FileVaultStatus::kOk) return false;

      const std::string key = EntryKeyUtf8(purpose, target);
      if (vault.entries.erase(key) == 0) return true;
      return WriteHardwareVaultVerified(vault.entries);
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
