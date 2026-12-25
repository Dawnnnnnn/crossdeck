#include "credential_store.h"
#include "macos_vault_core.h"

#import <Foundation/Foundation.h>
#import <Security/Security.h>
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <openssl/crypto.h>
#include <unistd.h>

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <map>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace crossdesk::credential_store {
namespace {
namespace fs = std::filesystem;
using macos_vault::CleansedKey;
using macos_vault::KeychainReadStatus;
using macos_vault::MigrationOutcome;
using macos_vault::VaultBackendHooks;
using macos_vault::VaultEngine;
using macos_vault::kMaxEntrySize;
using macos_vault::kVaultKeySize;

// The desktop client holds its per-user single-instance lease. Serialize its
// UI and worker threads across each read/modify/write of the shared store.
std::mutex vault_mutex;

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
// vault. Self-signed / ad-hoc builds use a 32-byte CSPRNG master key backed by
// a per-user 0600 machine-bound wrapped keyfile (`vault.v2.key`) with
// best-effort login Keychain sync, encrypting `vault.v2.enc` with HKDF-derived
// per-write AES-256-GCM keys. This avoids self-signed update ACL lockouts
// (e.g., OSStatus -25293 errSecAuthFailed) without regressing to static keys.
bool UseKeychainMasterKeyVault() {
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

const std::string& CachedHardwarePlatformUuid() {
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

KeychainReadStatus LoadMasterKeyFromKeychain(bool allow_interactive,
                                             CleansedKey* out_key,
                                             int* out_os_status) {
  if (out_os_status) *out_os_status = static_cast<int>(errSecParam);
  if (!out_key) return KeychainReadStatus::kUnavailable;
  NSData* data = nil;
  OSStatus status = errSecItemNotFound;
  {
    Interaction silent(true);
    if (!silent.allowed()) {
      if (out_os_status) *out_os_status = static_cast<int>(errSecInteractionNotAllowed);
      return KeychainReadStatus::kDeferred;
    }
    status = Read(MasterKeyQuery(), &data);
  }
  if (status == errSecInteractionNotAllowed) {
    if (!allow_interactive) {
      if (out_os_status) *out_os_status = static_cast<int>(status);
      return KeychainReadStatus::kDeferred;
    }
    Interaction interactive(false);
    status = Read(MasterKeyQuery(), &data);
  }
  if (out_os_status) *out_os_status = static_cast<int>(status);
  if (status == errSecItemNotFound) return KeychainReadStatus::kNotFound;
  if (status != errSecSuccess) {
    // Only defer when background mode prevented interactive access; if even
    // foreground access returned errSecInteractionNotAllowed (e.g. headless
    // session) or errSecAuthFailed (-25293 after self-signed update), treat
    // Keychain as unavailable so callers can cleanly use vault.v2.key.
    return (!allow_interactive && status == errSecInteractionNotAllowed)
               ? KeychainReadStatus::kDeferred
               : KeychainReadStatus::kUnavailable;
  }
  if (![data isKindOfClass:[NSData class]] || data.length != kVaultKeySize) {
    return KeychainReadStatus::kUnavailable;
  }
  std::memcpy(out_key->bytes.data(), data.bytes, kVaultKeySize);
  return KeychainReadStatus::kOk;
}

bool StoreMasterKeyInKeychain(const CleansedKey& key,
                              bool allow_interactive,
                              int* out_os_status) {
  if (out_os_status) *out_os_status = static_cast<int>(errSecParam);
  OSStatus store_status = errSecSuccess;
  @autoreleasepool {
    NSMutableData* key_data = [NSMutableData dataWithBytes:key.bytes.data() length:kVaultKeySize];
    if (!key_data) return false;

    // Use standard file-based login Keychain attributes without mixing
    // mutually-exclusive kSecAttrAccess / kSecAttrAccessible or deprecated
    // SecAccessCreate ACLs, and without kSecUseDataProtectionKeychain (which
    // fails with -34018 errSecMissingEntitlement on self-signed builds).
    NSMutableDictionary* item = [MasterKeyQuery() mutableCopy];
    item[(__bridge id)kSecAttrLabel] = @"CrossDeck Vault Master Key";
    item[(__bridge id)kSecValueData] = key_data;

    {
      Interaction interaction(!allow_interactive);
      if (!interaction.allowed()) {
        if (out_os_status) *out_os_status = static_cast<int>(errSecInteractionNotAllowed);
        OPENSSL_cleanse(key_data.mutableBytes, key_data.length);
        return false;
      }
      store_status = SecItemAdd((__bridge CFDictionaryRef)item, nullptr);
      if (store_status == errSecDuplicateItem) {
        // Update in place if this binary has access; never delete an existing
        // locked/inaccessible Keychain item.
        NSDictionary* changes = @{(__bridge id)kSecValueData: key_data};
        store_status = SecItemUpdate((__bridge CFDictionaryRef)MasterKeyQuery(),
                                     (__bridge CFDictionaryRef)changes);
      }
    }

    OPENSSL_cleanse(key_data.mutableBytes, key_data.length);
  }

  if (out_os_status) *out_os_status = static_cast<int>(store_status);
  if (store_status != errSecSuccess) return false;

  CleansedKey verified;
  int verify_os_status = 0;
  const auto verify_status = LoadMasterKeyFromKeychain(false, &verified, &verify_os_status);
  if (verify_status != KeychainReadStatus::kOk ||
      CRYPTO_memcmp(verified.bytes.data(), key.bytes.data(), kVaultKeySize) != 0) {
    if (out_os_status && verify_os_status != 0) *out_os_status = verify_os_status;
    return false;
  }
  return true;
}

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
    if (macos_vault::ValidStringEntry(key, value)) {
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
      if (macos_vault::ValidStringEntry(key, value)) {
        entries[key] = std::move(value);
      } else if (!value.empty()) {
        OPENSSL_cleanse(value.data(), value.size());
      }
    }
  }
}

KeychainReadStatus ReadLegacyKeychainForMigration(
    bool allow_interactive,
    const std::vector<std::string>& remembered_targets,
    std::map<std::string, std::string>* out_entries) {
  if (!out_entries) return KeychainReadStatus::kUnavailable;
  NSData* keychain_data = nil;
  OSStatus status = errSecItemNotFound;
  {
    Interaction silent(true);
    if (!silent.allowed()) return KeychainReadStatus::kDeferred;
    status = Read(VaultQuery(), &keychain_data);
  }

  bool had_keychain_vault = false;
  if (status == errSecSuccess) {
    had_keychain_vault = true;
  } else if (status == errSecInteractionNotAllowed) {
    if (!allow_interactive) return KeychainReadStatus::kDeferred;
    Interaction interactive(false);
    status = Read(VaultQuery(), &keychain_data);
    if (status == errSecSuccess) {
      had_keychain_vault = true;
    } else if (status == errSecInteractionNotAllowed) {
      // Foreground interactive attempt still disallowed (headless/locked):
      // do not block initializing the local v2 vault.
      return KeychainReadStatus::kUnavailable;
    }
  }

  if (had_keychain_vault && keychain_data) {
    id decoded = [NSPropertyListSerialization propertyListWithData:keychain_data
                                                           options:NSPropertyListImmutable
                                                            format:nil
                                                             error:nil];
    if ([decoded isKindOfClass:[NSDictionary class]]) {
      ImportKeychainDictionary((NSDictionary*)decoded, *out_entries);
    }
  }
  ImportSilentLegacyTargets(remembered_targets, *out_entries);
  return had_keychain_vault ? KeychainReadStatus::kOk : KeychainReadStatus::kNotFound;
}

VaultEngine MakeVaultEngine() {
  VaultBackendHooks hooks;
  hooks.vault_dir = ResolveVaultDirectory();
  hooks.hardware_uuid = CachedHardwarePlatformUuid();
  hooks.uid = static_cast<uint32_t>(getuid());
  hooks.load_keychain_master_key = [](bool allow_interactive, CleansedKey* out_key,
                                      int* out_os_status) {
    return LoadMasterKeyFromKeychain(allow_interactive, out_key, out_os_status);
  };
  hooks.store_keychain_master_key = [](const CleansedKey& key, bool allow_interactive,
                                       int* out_os_status) {
    return StoreMasterKeyInKeychain(key, allow_interactive, out_os_status);
  };
  hooks.read_legacy_keychain = [](bool allow_interactive,
                                  const std::vector<std::string>& targets,
                                  std::map<std::string, std::string>* out_entries) {
    return ReadLegacyKeychainForMigration(allow_interactive, targets, out_entries);
  };
  hooks.set_last_error = [](const std::string& detail) { Diagnostics::Set(detail); };
  return VaultEngine(std::move(hooks));
}

// Native macOS Keychain vault (used for Apple Developer ID signed builds).
struct KeychainVault {
  NSMutableDictionary<NSString*, NSData*>* entries = nil;
  bool exists = false;
  OSStatus status = errSecSuccess;

  bool Open() {
    NSData* data = nil;
    status = Read(VaultQuery(), &data);
    exists = status == errSecSuccess;
    if (status == errSecItemNotFound) {
      entries = [NSMutableDictionary dictionary];
      return true;
    }
    if (!exists) {
      Diagnostics::Set("KeychainVault open OSStatus=" + std::to_string(static_cast<int>(status)));
      return false;
    }
    id decoded = [NSPropertyListSerialization propertyListWithData:data
        options:NSPropertyListMutableContainers format:nil error:nil];
    if (![decoded isKindOfClass:[NSMutableDictionary class]]) {
      Diagnostics::Set("KeychainVault plist decode failed");
      return false;
    }
    entries = decoded;
    return true;
  }

  bool Write() {
    NSData* data = [NSPropertyListSerialization dataWithPropertyList:entries
        format:NSPropertyListBinaryFormat_v1_0 options:0 error:nil];
    if (!data) {
      Diagnostics::Set("KeychainVault plist encode failed");
      return false;
    }
    NSDictionary* query = VaultQuery();
    NSDictionary* changes = @{(__bridge id)kSecValueData: data};
    if (exists) {
      status = SecItemUpdate((__bridge CFDictionaryRef)query, (__bridge CFDictionaryRef)changes);
      if (status == errSecItemNotFound) {
        exists = false;
      }
    }
    if (!exists) {
      NSMutableDictionary* item = [query mutableCopy];
      [item addEntriesFromDictionary:changes];
      item[(__bridge id)kSecAttrAccessible] =
          (__bridge id)kSecAttrAccessibleWhenUnlockedThisDeviceOnly;
      status = SecItemAdd((__bridge CFDictionaryRef)item, nullptr);
      if (status == errSecParam) {
        [item removeObjectForKey:(__bridge id)kSecAttrAccessible];
        status = SecItemAdd((__bridge CFDictionaryRef)item, nullptr);
      }
      if (status == errSecDuplicateItem) {
        status = SecItemUpdate((__bridge CFDictionaryRef)query, (__bridge CFDictionaryRef)changes);
      }
      exists = status == errSecSuccess;
    }
    if (status != errSecSuccess) {
      Diagnostics::Set("KeychainVault write OSStatus=" + std::to_string(static_cast<int>(status)));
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
  Diagnostics::Clear();
  @autoreleasepool {
    std::lock_guard lock(vault_mutex);
    if (UseKeychainMasterKeyVault()) {
      const auto outcome =
          MakeVaultEngine().EnsureMigratedToV2Vault(true, remembered_targets);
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
  Diagnostics::Clear();
  if (missing) *missing = false;
  @autoreleasepool {
    std::lock_guard lock(vault_mutex);
    if (UseKeychainMasterKeyVault()) {
      const bool allow_interactive = ScopedAccess::Current() != ScopedAccess::Mode::Background;
      const bool ok = MakeVaultEngine().LoadEntry(EntryKeyUtf8(purpose, target), allow_interactive,
                                                  &result.text, missing);
      if (ok) Diagnostics::Clear();
      return ok;
    }

    Interaction interaction(ScopedAccess::Current() == ScopedAccess::Mode::Background);
    if (!interaction.allowed()) {
      Diagnostics::Set("KeychainVault interaction disallowed");
      return false;
    }
    KeychainVault vault{};
    if (!vault.Open()) return false;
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
  Diagnostics::Clear();
  if (value.text.empty() || value.text.size() > kMaxEntrySize) {
    Diagnostics::Set("invalid credential entry size");
    return false;
  }
  @autoreleasepool {
    std::lock_guard lock(vault_mutex);
    if (UseKeychainMasterKeyVault()) {
      const bool allow_interactive = ScopedAccess::Current() != ScopedAccess::Mode::Background;
      const bool ok = MakeVaultEngine().SaveEntry(EntryKeyUtf8(purpose, target), value.text,
                                                  allow_interactive);
      if (ok) Diagnostics::Clear();
      return ok;
    }

    Interaction interaction(ScopedAccess::Current() == ScopedAccess::Mode::Background);
    if (!interaction.allowed()) {
      Diagnostics::Set("KeychainVault interaction disallowed");
      return false;
    }
    KeychainVault vault{};
    if (!vault.Open()) return false;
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
  Diagnostics::Clear();
  @autoreleasepool {
    std::lock_guard lock(vault_mutex);
    if (UseKeychainMasterKeyVault()) {
      const bool allow_interactive = ScopedAccess::Current() != ScopedAccess::Mode::Background;
      const bool ok = MakeVaultEngine().RemoveEntry(EntryKeyUtf8(purpose, target), allow_interactive);
      if (ok) Diagnostics::Clear();
      return ok;
    }

    Interaction interaction(ScopedAccess::Current() == ScopedAccess::Mode::Background);
    if (!interaction.allowed()) {
      Diagnostics::Set("KeychainVault interaction disallowed");
      return false;
    }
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
