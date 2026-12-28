#include <Windows.h>
#include <Aclapi.h>
#include <sddl.h>

#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <system_error>

#include "credential_cache.h"
#include "credential_cache_codec.h"
#include "private_file.h"
#include "rd_log.h"
#include "shared_identity.h"
#include "unattended_config.h"

namespace {
bool Check(bool condition, const char* message) {
  if (!condition) std::cerr << message << ", Win32=" << GetLastError() << '\n';
  return condition;
}

crossdesk::credential_cache::CacheV3 MakeTestCacheV3(const char* client_id,
                                                     unsigned char key_seed,
                                                     unsigned char iv_seed) {
  using namespace crossdesk::credential_cache;
  CacheV3 cache{};
  cache.magic = kMagic;
  cache.version = kVersion;
  const size_t id_len = std::strlen(client_id);
  const size_t copy_len =
      id_len < (sizeof(cache.base.client_id_with_password) - 1)
          ? id_len
          : (sizeof(cache.base.client_id_with_password) - 1);
  std::memcpy(cache.base.client_id_with_password, client_id, copy_len);
  // Match SettingsManager::SaveLocked migrated self_hosted_id sentinel.
  static constexpr char kMigrated[17] = "\0server-table-v1";
  std::memcpy(cache.base.self_hosted_id, kMigrated, sizeof(kMigrated));
  for (size_t i = 0; i < sizeof(cache.base.key); ++i) {
    cache.base.key[i] = static_cast<unsigned char>(key_seed + i);
    cache.base.iv[i] = static_cast<unsigned char>(iv_seed + i);
  }
  cache.checksum = Checksum(&cache, offsetof(CacheV3, checksum));
  return cache;
}

bool TestSharedIdentityDpapiEndToEnd(const std::filesystem::path& root) {
  using namespace crossdesk;
  using namespace crossdesk::credential_cache;

  // 1. Direct real Win32 DPAPI codec checks (always runs even if a developer
  //    machine already has a live ProgramData\CrossDeckUnattended profile).
  const CacheV3 initial = MakeTestCacheV3("123456789@pass01", 0x11u, 0x71u);
  std::string dpapi_v3;
  bool used_dpapi = false;
  if (!Check(EncodeWindowsPayloadWithFallback(&initial, sizeof(initial),
                                              dpapi_v3, &used_dpapi) &&
                 used_dpapi && HasDpapiMagicPrefix(dpapi_v3),
             "Win32 CryptProtectData must protect CacheV3 with CDDPAPI1")) {
    return false;
  }
  CacheV3 decoded{};
  bool was_dpapi = false;
  const char* decode_error = nullptr;
  if (!Check(DecodeWindowsPayloadExact(dpapi_v3, &decoded, sizeof(decoded),
                                       &was_dpapi, &decode_error) &&
                 was_dpapi && decode_error == nullptr && Valid(decoded) &&
                 std::memcmp(&decoded, &initial, sizeof(initial)) == 0,
             "Win32 CryptUnprotectData must recover CacheV3")) {
    return false;
  }

  // 2. End-to-end SharedHostIdentity DPAPI workflow on UnattendedDataPath().
  const auto unattended_root = UnattendedDataPath();
  std::error_code ec;
  if (unattended_root.empty() || std::filesystem::exists(unattended_root, ec)) {
    std::cout << "Skipping live UnattendedDataPath SharedHostIdentity E2E "
                 "(existing machine profile preserved)\n";
    return true;
  }

  struct UnattendedCleanup {
    std::filesystem::path path;
    ~UnattendedCleanup() {
      if (!path.empty()) {
        unattended_detail::RemovePrivateDirectory(path);
      }
    }
  } unattended_cleanup{unattended_root};

  const auto cache_dir = root / L"gui-cache";
  const auto trusted_dir = root / L"gui-trusted";
  private_file::EnsureDirectory(cache_dir, true);
  private_file::EnsureDirectory(trusted_dir, true);

  private_file::Write(cache_dir / "secure_cache_v3.enc", dpapi_v3);
  private_file::Write(cache_dir / "server_identities.json",
                      R"({"version":1,"servers":[],"unassigned":""})");
  private_file::Write(
      trusted_dir / "identity.json",
      R"({"version":1,"trust_private_key":"00112233445566778899aabbccddeeff00112233445566778899aabbccddeeff"})");
  private_file::Write(trusted_dir / "devices.json",
                      R"({"version":2,"devices":[]})");

  // 2a. Corrupt DPAPI v3 cache must fail PrepareInitialSnapshot clearly.
  {
    const auto corrupt_cache = root / L"corrupt-cache";
    private_file::EnsureDirectory(corrupt_cache, true);
    std::string tampered = dpapi_v3;
    tampered.back() ^= 0xFF;
    private_file::Write(corrupt_cache / "secure_cache_v3.enc", tampered);
    private_file::Write(corrupt_cache / "server_identities.json",
                        R"({"version":1,"servers":[],"unassigned":""})");
    std::string snapshot, error;
    if (!Check(!SharedHostIdentity::PrepareInitialSnapshot(
                   corrupt_cache, trusted_dir, "[Settings]\nlanguage=0\n",
                   false, snapshot, error) &&
                   !error.empty(),
               "PrepareInitialSnapshot must reject tampered DPAPI v3 cache")) {
      return false;
    }
  }

  // 2b. DPAPI-written secure_cache_v3.enc -> PrepareInitialSnapshot ->
  //     SerializeSnapshot -> CommitInitialSnapshot -> ReadStoredStatus.
  const std::string initial_config = "[Settings]\nlanguage=0\n";
  std::string snapshot, error;
  if (!Check(SharedHostIdentity::PrepareInitialSnapshot(
                 cache_dir, trusted_dir, initial_config, false, snapshot, error),
             "PrepareInitialSnapshot must accept DPAPI-protected v3 cache")) {
    std::cerr << "PrepareInitialSnapshot error: " << error << '\n';
    return false;
  }
  if (!Check(!snapshot.empty() &&
                 SharedHostIdentity::CommitInitialSnapshot(snapshot, error),
             "CommitInitialSnapshot must persist machine snapshot")) {
    std::cerr << "CommitInitialSnapshot error: " << error << '\n';
    return false;
  }
  const auto stored = SharedHostIdentity::ReadStoredStatus();
  if (!Check(stored.config == initial_config &&
                 stored.device_ids.count("") == 1 &&
                 stored.device_ids.at("") == "123456789",
             "ReadStoredStatus must match published DPAPI v3 identity")) {
    return false;
  }

  // 2c. AttachGui (Import + PreserveLocalCipher) -> Publish -> no v2/v1 revival.
  DWORD session_id = 0;
  const bool interactive =
      ProcessIdToSessionId(GetCurrentProcessId(), &session_id) != FALSE &&
      session_id != 0;
  if (!interactive) {
    bool retryable = false;
    auto non_interactive = SharedHostIdentity::AttachGui(
        cache_dir, trusted_dir, true, error, retryable);
    if (!Check(non_interactive == nullptr && !error.empty(),
               "AttachGui must reject non-interactive session 0")) {
      return false;
    }
    std::cout << "Session 0 runner detected; verified PrepareInitialSnapshot/"
                 "CommitInitialSnapshot/ReadStoredStatus with real DPAPI\n";
    return true;
  }

  // Seed legacy plaintext v2/v1 files alongside DPAPI-wrapped v3 to confirm
  // Import cleans them up and never revives plaintext copies.
  private_file::Write(
      cache_dir / "secure_cache_v2.enc",
      std::string(reinterpret_cast<const char*>(&initial.base),
                  sizeof(initial.base)));
  private_file::Write(cache_dir / "secure_cache.enc", "legacy-v1-placeholder");

  bool retryable = false;
  auto attached = SharedHostIdentity::AttachGui(cache_dir, trusted_dir, true,
                                                error, retryable);
  if (!Check(attached != nullptr,
             "AttachGui(import_existing=true) must succeed on DPAPI v3 cache")) {
    std::cerr << "AttachGui error: " << error << '\n';
    return false;
  }

  // Verify secure_cache_v3.enc remains DPAPI-protected, preserves local key/iv,
  // and obsolete plaintext v2/v1 files were removed.
  const std::string imported_raw =
      private_file::Read(cache_dir / "secure_cache_v3.enc");
  CacheV3 imported_cache{};
  bool imported_dpapi = false;
  if (!Check(HasDpapiMagicPrefix(imported_raw) &&
                 DecodeWindowsPayloadExact(imported_raw, &imported_cache,
                                           sizeof(imported_cache),
                                           &imported_dpapi, &decode_error) &&
                 imported_dpapi && Valid(imported_cache) &&
                 std::memcmp(imported_cache.base.key, initial.base.key,
                             sizeof(initial.base.key)) == 0 &&
                 std::memcmp(imported_cache.base.iv, initial.base.iv,
                             sizeof(initial.base.iv)) == 0 &&
                 !std::filesystem::exists(cache_dir / "secure_cache_v2.enc", ec) &&
                 !std::filesystem::exists(cache_dir / "secure_cache.enc", ec),
             "Import must keep DPAPI v3, preserve local key/iv, and remove v2/v1")) {
    return false;
  }

  // Verify Publish() succeeds when re-reading the DPAPI v3 written by Import().
  if (attached->OwnsRegistration()) {
    const std::string updated_config = "[Settings]\nlanguage=1\n";
    if (!Check(attached->Publish(updated_config, error),
               "Publish must succeed on DPAPI-protected v3 cache after Import")) {
      std::cerr << "Publish error: " << error << '\n';
      return false;
    }
    const auto after_publish = SharedHostIdentity::ReadStoredStatus();
    if (!Check(after_publish.config == updated_config &&
                   after_publish.device_ids.count("") == 1 &&
                   after_publish.device_ids.at("") == "123456789",
               "ReadStoredStatus must reflect updated config after Publish")) {
      return false;
    }
  }
  attached.reset();

  // Verify AttachGui refuses to overwrite an existing unreadable DPAPI v3 cache.
  const auto broken_gui_cache = root / L"broken-gui-cache";
  const auto broken_gui_trusted = root / L"broken-gui-trusted";
  private_file::EnsureDirectory(broken_gui_cache, true);
  private_file::EnsureDirectory(broken_gui_trusted, true);
  std::string broken_blob = dpapi_v3;
  broken_blob.back() ^= 0xFF;
  private_file::Write(broken_gui_cache / "secure_cache_v3.enc", broken_blob);
  auto failed_attach = SharedHostIdentity::AttachGui(
      broken_gui_cache, broken_gui_trusted, true, error, retryable);
  const std::string preserved_blob =
      private_file::Read(broken_gui_cache / "secure_cache_v3.enc");
  if (!Check(failed_attach == nullptr &&
                 error == "Cannot preserve this user's saved-connection encryption keys" &&
                 preserved_blob == broken_blob,
             "AttachGui must reject unreadable DPAPI v3 without overwriting it")) {
    std::cerr << "Unexpected AttachGui failure error: " << error << '\n';
    return false;
  }

  std::cout << "SharedHostIdentity Win32 DPAPI end-to-end checks passed\n";
  return true;
}
}  // namespace

int main() {
  using crossdesk::unattended_detail::PreparePrivateDirectory;
  using crossdesk::unattended_detail::RepairPrivateDirectory;
  if (!Check(crossdesk::IsAdministratorProcess(), "Run this test elevated"))
    return 1;
  const auto root =
      std::filesystem::temp_directory_path() /
      (L"crossdeck-unattended-test-" + std::to_wstring(GetCurrentProcessId()));
  struct Cleanup {
    std::filesystem::path path;
    ~Cleanup() {
      std::error_code error;
      std::filesystem::remove_all(path, error);
    }
  } cleanup{root};
  // Never reuse/remove a directory we did not create for this test.
  if (std::filesystem::exists(root)) {
    cleanup.path.clear();
    return 1;
  }
  if (!Check(PreparePrivateDirectory(root, true), "create private profile") ||
      !Check(PreparePrivateDirectory(root, true),
             "idempotent profile validation"))
    return 1;
  const auto secret = root / L"credential.txt";
  {
    std::ofstream output(secret);
    output << "test credential";
  }

  HANDLE token = nullptr, restricted = nullptr;
  BYTE admin_sid[SECURITY_MAX_SID_SIZE];
  DWORD sid_size = sizeof(admin_sid);
  if (!CreateWellKnownSid(WinBuiltinAdministratorsSid, nullptr, admin_sid,
                          &sid_size) ||
      !OpenProcessToken(GetCurrentProcess(),
                        TOKEN_DUPLICATE | TOKEN_QUERY | TOKEN_ASSIGN_PRIMARY |
                            TOKEN_IMPERSONATE,
                        &token))
    return 1;
  SID_AND_ATTRIBUTES disabled{admin_sid, 0};
  const bool restricted_ok =
      CreateRestrictedToken(token, DISABLE_MAX_PRIVILEGE, 1, &disabled, 0,
                            nullptr, 0, nullptr, &restricted) != FALSE;
  CloseHandle(token);
  if (!Check(restricted_ok, "create unprivileged token")) return 1;
  const bool impersonated = ImpersonateLoggedOnUser(restricted) != FALSE;
  bool denied = false;
  if (impersonated) {
    HANDLE file = CreateFileW(secret.c_str(), GENERIC_READ, FILE_SHARE_READ,
                              nullptr, OPEN_EXISTING, 0, nullptr);
    denied =
        file == INVALID_HANDLE_VALUE && GetLastError() == ERROR_ACCESS_DENIED;
    if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
    if (!RevertToSelf()) std::terminate();
  }
  CloseHandle(restricted);
  if (!Check(impersonated && denied,
             "ordinary token must not read credentials"))
    return 1;

  const auto link = root / L"link";
  if (!Check(CreateSymbolicLinkW(link.c_str(), root.c_str(),
                                 SYMBOLIC_LINK_FLAG_DIRECTORY) != FALSE,
             "create directory link") ||
      !Check(!PreparePrivateDirectory(link, false),
             "reject directory reparse points") ||
      !Check(!RepairPrivateDirectory(link, false),
             "never repair directory reparse points"))
    return 1;
  std::filesystem::remove(link);

  PSECURITY_DESCRIPTOR descriptor = nullptr;
  if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
          L"D:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)(A;OICI;GR;;;WD)",
          SDDL_REVISION_1, &descriptor, nullptr))
    return 1;
  BOOL present = FALSE, defaulted = FALSE;
  PACL dacl = nullptr;
  GetSecurityDescriptorDacl(descriptor, &present, &dacl, &defaulted);
  const auto result = SetNamedSecurityInfoW(
      const_cast<wchar_t*>(root.c_str()), SE_FILE_OBJECT,
      DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION, nullptr,
      nullptr, dacl, nullptr);
  LocalFree(descriptor);
  bool repaired = false;
  std::string diagnostic;
  if (!Check(result == ERROR_SUCCESS, "make profile permissive") ||
      !Check(!PreparePrivateDirectory(root, false),
             "reject exposed credentials") ||
      !Check(!PreparePrivateDirectory(root, true),
             "never silently adopt an unsafe profile") ||
      !Check(RepairPrivateDirectory(root, false, &diagnostic, &repaired) &&
                 repaired,
             "repair trusted-owner directory DACL") ||
      !Check(PreparePrivateDirectory(root, false),
             "validate repaired directory") ||
      !Check(std::filesystem::exists(secret),
             "preserve existing files across DACL repair"))
    return 1;

  crossdesk::InitLogger(root / L"logs", "unattended-security-test");
  const bool dpapi_ok = TestSharedIdentityDpapiEndToEnd(root);
  spdlog::shutdown();
  if (!dpapi_ok) return 1;
  std::cout << "Unattended profile ACL, reparse-point, and DPAPI identity checks passed\n";
}
