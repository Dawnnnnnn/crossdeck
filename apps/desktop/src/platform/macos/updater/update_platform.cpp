#include "updater/update_platform.h"

#include <CoreFoundation/CoreFoundation.h>
#include <Security/Authorization.h>
#include <Security/AuthorizationTags.h>
#include <Security/Security.h>
#include <copyfile.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <libproc.h>
#include <mach-o/dyld.h>
#include <nlohmann/json.hpp>
#include <stdio.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace crossdesk::updater {
namespace {
constexpr const char* kExpectedBundleId = "io.crossdeck.app";
constexpr const char* kInstalledMicrophoneDriver =
    "/Library/Audio/Plug-Ins/HAL/CrossDeckMicrophone.driver";

template <typename T>
class ScopedCfRef {
 public:
  ScopedCfRef() = default;
  explicit ScopedCfRef(T ref) : ref_(ref) {}
  ~ScopedCfRef() { Reset(); }
  ScopedCfRef(const ScopedCfRef&) = delete;
  ScopedCfRef& operator=(const ScopedCfRef&) = delete;
  ScopedCfRef(ScopedCfRef&& other) noexcept : ref_(std::exchange(other.ref_, nullptr)) {}
  ScopedCfRef& operator=(ScopedCfRef&& other) noexcept {
    if (this != &other) {
      Reset();
      ref_ = std::exchange(other.ref_, nullptr);
    }
    return *this;
  }
  T get() const { return ref_; }
  explicit operator bool() const { return ref_ != nullptr; }
  void Reset(T ref = nullptr) {
    if (ref_) CFRelease(ref_);
    ref_ = ref;
  }

 private:
  T ref_ = nullptr;
};

class ScopedAuthorization {
 public:
  ScopedAuthorization() = default;
  explicit ScopedAuthorization(AuthorizationRef ref) : ref_(ref) {}
  ~ScopedAuthorization() {
    if (ref_) AuthorizationFree(ref_, kAuthorizationFlagDefaults);
  }
  ScopedAuthorization(const ScopedAuthorization&) = delete;
  ScopedAuthorization& operator=(const ScopedAuthorization&) = delete;
  AuthorizationRef* put() { return &ref_; }
  AuthorizationRef get() const { return ref_; }

 private:
  AuthorizationRef ref_ = nullptr;
};

class ScopedFd {
 public:
  explicit ScopedFd(int fd = -1) : fd_(fd) {}
  ~ScopedFd() {
    if (fd_ >= 0) close(fd_);
  }
  ScopedFd(const ScopedFd&) = delete;
  ScopedFd& operator=(const ScopedFd&) = delete;
  int get() const { return fd_; }

 private:
  int fd_ = -1;
};

class ScopedPathCleanup {
 public:
  explicit ScopedPathCleanup(fs::path path = {}) : path_(std::move(path)) {}
  ~ScopedPathCleanup() { Clean(); }
  ScopedPathCleanup(const ScopedPathCleanup&) = delete;
  ScopedPathCleanup& operator=(const ScopedPathCleanup&) = delete;
  void Set(fs::path path) { path_ = std::move(path); }
  void Dismiss() { path_.clear(); }
  void Clean() {
    if (path_.empty()) return;
    std::error_code ignored;
    fs::remove_all(path_, ignored);
    path_.clear();
  }

 private:
  fs::path path_;
};

std::string AppleScriptString(const std::string& value) {
  std::string result = "\"";
  for (char c : value) {
    if (c == '\\' || c == '"') result += '\\';
    result += c;
  }
  return result + "\"";
}

std::string NormalizedBuildVersion() {
  auto version = BuildVersion();
  if (!version.empty() && version.front() == 'v') version.erase(0, 1);
  return version;
}

std::string CfStringToStdString(CFStringRef cf_string) {
  if (!cf_string) return {};
  const CFIndex max_size =
      CFStringGetMaximumSizeForEncoding(CFStringGetLength(cf_string), kCFStringEncodingUTF8) + 1;
  if (max_size <= 1) return {};
  std::string buffer(static_cast<std::size_t>(max_size), '\0');
  if (!CFStringGetCString(cf_string, buffer.data(), max_size, kCFStringEncodingUTF8)) return {};
  return std::string(buffer.c_str());
}

bool IsValidInstallOutcome(int code) {
  for (auto outcome : {InstallResult::kInstalled, InstallResult::kNotStarted,
                       InstallResult::kVerifiedAfterFailure, InstallResult::kRepairRequired}) {
    if (code == static_cast<int>(outcome)) return true;
  }
  return false;
}

bool ReadPlistRawString(const fs::path& plist, const std::string& key, std::string* value) {
  if (!value || key.empty()) return false;
  value->clear();
  const int fd = open(plist.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
  if (fd < 0) return false;
  ScopedFd file_fd(fd);
  struct stat st{};
  constexpr std::uint64_t kMaxPlistBytes = 256 * 1024;
  if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0 ||
      static_cast<std::uint64_t>(st.st_size) > kMaxPlistBytes) {
    return false;
  }
  std::vector<UInt8> raw(static_cast<std::size_t>(st.st_size));
  std::size_t offset = 0;
  while (offset < raw.size()) {
    const ssize_t n = read(fd, raw.data() + offset, raw.size() - offset);
    if (n < 0) {
      if (errno == EINTR) continue;
      return false;
    }
    if (n == 0) break;
    offset += static_cast<std::size_t>(n);
  }
  if (offset != raw.size()) return false;

  ScopedCfRef<CFDataRef> cf_data(
      CFDataCreate(kCFAllocatorDefault, raw.data(), static_cast<CFIndex>(raw.size())));
  if (!cf_data) return false;
  ScopedCfRef<CFPropertyListRef> prop(
      CFPropertyListCreateWithData(kCFAllocatorDefault, cf_data.get(), kCFPropertyListImmutable,
                                   nullptr, nullptr));
  if (!prop || CFGetTypeID(prop.get()) != CFDictionaryGetTypeID()) return false;
  ScopedCfRef<CFStringRef> cf_key(
      CFStringCreateWithCString(kCFAllocatorDefault, key.c_str(), kCFStringEncodingUTF8));
  if (!cf_key) return false;
  const void* raw_val =
      CFDictionaryGetValue(static_cast<CFDictionaryRef>(prop.get()), cf_key.get());
  if (!raw_val || CFGetTypeID(raw_val) != CFStringGetTypeID()) return false;
  std::string decoded = CfStringToStdString(static_cast<CFStringRef>(raw_val));
  if (decoded.empty()) return false;
  *value = std::move(decoded);
  return true;
}

ScopedCfRef<SecStaticCodeRef> CreateStaticCodeForBundle(const fs::path& bundle) {
  const std::string path = bundle.string();
  if (path.empty()) return {};
  ScopedCfRef<CFURLRef> url(CFURLCreateFromFileSystemRepresentation(
      kCFAllocatorDefault, reinterpret_cast<const UInt8*>(path.data()),
      static_cast<CFIndex>(path.size()), true));
  if (!url) return {};
  SecStaticCodeRef raw_code = nullptr;
  if (SecStaticCodeCreateWithPath(url.get(), kSecCSDefaultFlags, &raw_code) != errSecSuccess ||
      !raw_code) {
    return {};
  }
  return ScopedCfRef<SecStaticCodeRef>(raw_code);
}

// Extract the installed bundle's Designated Requirement only when it is stably
// anchored to a persistent certificate leaf or Apple Developer ID (never ad-hoc
// or cdhash-pinned). Ad-hoc / unsigned bundles must fall back to the full .pkg
// installer so tcc_migration_preinstall.sh runs.
ScopedCfRef<SecRequirementRef> CopyStableBundleRequirement(const fs::path& bundle) {
  auto code = CreateStaticCodeForBundle(bundle);
  if (!code) return {};
  SecRequirementRef raw_req = nullptr;
  if (SecCodeCopyDesignatedRequirement(code.get(), kSecCSDefaultFlags, &raw_req) != errSecSuccess ||
      !raw_req) {
    return {};
  }
  ScopedCfRef<SecRequirementRef> requirement(raw_req);
  CFStringRef raw_text = nullptr;
  if (SecRequirementCopyString(requirement.get(), kSecCSDefaultFlags, &raw_text) != errSecSuccess ||
      !raw_text) {
    return {};
  }
  ScopedCfRef<CFStringRef> req_cf_text(raw_text);
  const std::string req_text = CfStringToStdString(req_cf_text.get());
  const bool has_identifier =
      req_text.find("identifier \"io.crossdeck.app\"") != std::string::npos;
  const bool has_stable_anchor =
      req_text.find("certificate leaf = H\"") != std::string::npos ||
      req_text.find("anchor apple generic") != std::string::npos;
  const bool uses_cdhash = req_text.find("cdhash") != std::string::npos;
  if (!has_identifier || !has_stable_anchor || uses_cdhash) return {};
  if (SecStaticCodeCheckValidity(code.get(), kSecCSDefaultFlags, requirement.get()) !=
      errSecSuccess) {
    return {};
  }
  return requirement;
}

bool BundleMatchesRequirement(const fs::path& bundle, SecRequirementRef requirement) {
  if (!requirement) return false;
  auto code = CreateStaticCodeForBundle(bundle);
  if (!code) return false;
  return SecStaticCodeCheckValidity(code.get(), kSecCSDefaultFlags, requirement) == errSecSuccess;
}

bool VerifiedBundle(const fs::path& bundle, const std::string& version) {
  try {
    const auto contents = bundle / "Contents";
    if (!fs::is_directory(fs::symlink_status(bundle))) return false;
    if (!InstalledExecutable(contents / "MacOS" / "CrossDeck") ||
        !InstalledExecutable(contents / "MacOS" / "crossdeck_updater")) return false;
    std::string bundle_id;
    if (!ReadPlistRawString(contents / "Info.plist", "CFBundleIdentifier", &bundle_id) ||
        bundle_id != kExpectedBundleId) return false;
    std::string installed;
    if (!ReadPlistRawString(contents / "Info.plist", "CFBundleVersion", &installed) ||
        (installed != version && installed != "v" + version)) return false;
    return Run("/usr/bin/codesign", {"--verify", "--deep", "--strict",
                "-R=identifier \"io.crossdeck.app\"", bundle.string()}) == 0;
  } catch (const std::exception&) {
    return false;
  }
}

bool CanRemoveDirectoryTree(const fs::path& bundle) {
  std::error_code ec;
  const auto status = fs::symlink_status(bundle, ec);
  if (ec || !fs::is_directory(status) || fs::is_symlink(status)) return false;
  const auto parent = bundle.parent_path();
  const auto parent_status = fs::symlink_status(parent, ec);
  if (ec || !fs::is_directory(parent_status) || fs::is_symlink(parent_status)) return false;
  if (access(parent.c_str(), W_OK | X_OK) != 0) return false;
  if (access(bundle.c_str(), R_OK | W_OK | X_OK) != 0) return false;
  for (fs::recursive_directory_iterator it(bundle, fs::directory_options::none, ec), end;
       !ec && it != end; it.increment(ec)) {
    const auto entry_status = it->symlink_status(ec);
    if (ec) return false;
    if (fs::is_directory(entry_status) && !fs::is_symlink(entry_status)) {
      if (access(it->path().c_str(), R_OK | W_OK | X_OK) != 0) return false;
    }
  }
  return !ec;
}

bool InstalledMicrophoneDriverVersion(std::string* version) {
  if (!version) return false;
  std::error_code ec;
  const fs::path driver(kInstalledMicrophoneDriver);
  const auto driver_status = fs::symlink_status(driver, ec);
  if (ec || !fs::is_directory(driver_status) || fs::is_symlink(driver_status)) return false;
  const auto binary = driver / "Contents" / "MacOS" / "CrossDeckMicrophone";
  const auto binary_status = fs::symlink_status(binary, ec);
  if (ec || !fs::is_regular_file(binary_status) || fs::is_symlink(binary_status)) return false;
  return ReadPlistRawString(driver / "Contents" / "Info.plist", "CFBundleVersion", version);
}

bool CanAttemptUnprivilegedUpdate(const fs::path& bundle) {
  std::string driver_version;
  return CanRemoveDirectoryTree(bundle) &&
         static_cast<bool>(CopyStableBundleRequirement(bundle)) &&
         InstalledMicrophoneDriverVersion(&driver_version);
}

struct ParsedJobRequest {
  fs::path application;
  fs::path bundle;
  Artifact artifact;
};

ParsedJobRequest ParseJobRequest(const fs::path& job) {
  const auto request = nlohmann::json::parse(ReadText(job / "request.json"));
  const auto application = fs::u8path(request.at("application").get<std::string>());
  if (!SupportedInstallation(application)) {
    throw std::runtime_error("Invalid installation destination");
  }
  const auto artifact = VerifyEnvelope(request.at("envelope").get<std::string>(), PublicKey(),
                                       PlatformKey(application), BuildVersion());
  const auto bundle = application.parent_path().parent_path().parent_path();
  return {application, bundle, artifact};
}

bool WaitForCoordinatorReady(const fs::path& job) {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(120);
  while (true) {
    if (fs::exists(job / "cancel")) return false;
    if (fs::exists(job / "coordinator-ready")) return fs::exists(job / "commit");
    if (std::chrono::steady_clock::now() >= deadline) return false;
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
  }
}

fs::path LocateExpandedAppBundle(const fs::path& expand_dir) {
  const fs::path candidates[] = {
      expand_dir / "crossdeck-component.pkg" / "Payload" / "CrossDeck.app",
      expand_dir / "crossdeck-component.pkg" / "Payload" / "Applications" / "CrossDeck.app",
  };
  for (const auto& candidate : candidates) {
    std::error_code ec;
    const auto status = fs::symlink_status(candidate, ec);
    if (!ec && fs::is_directory(status) && !fs::is_symlink(status)) {
      return candidate;
    }
  }
  return {};
}

bool StageBundleToApplications(const fs::path& source_bundle, const fs::path& staged_destination) {
  std::error_code ec;
  if (fs::exists(fs::symlink_status(staged_destination, ec))) return false;
  if (rename(source_bundle.c_str(), staged_destination.c_str()) == 0) return true;
  if (errno != EXDEV) return false;
  return copyfile(source_bundle.c_str(), staged_destination.c_str(), nullptr,
                  COPYFILE_ALL | COPYFILE_RECURSIVE | COPYFILE_CLONE | COPYFILE_NOFOLLOW) == 0;
}

void RunBestEffortAutostartMigrate(const fs::path& bundle) {
  const char* home = std::getenv("HOME");
  if (!home || !home[0]) return;
  const fs::path home_dir(home);
  std::error_code ec;
  const bool has_config = fs::is_regular_file(home_dir / ".cache" / "CrossDeck" / "config.ini", ec);
  ec.clear();
  const bool has_agent =
      fs::is_regular_file(home_dir / "Library" / "LaunchAgents" / "CrossDeck.plist", ec);
  if (!has_config && !has_agent) return;
  try {
    (void)Run(bundle / "Contents" / "MacOS" / "CrossDeck", {"--autostart-migrate"});
  } catch (const std::exception&) {}
}

// Perform a zero-elevation, zero-prompt atomic app swap when:
//  1. The installed CrossDeckMicrophone.driver already matches the .pkg version.
//  2. The installed bundle has a stable non-ad-hoc signature for io.crossdeck.app
//     (so tcc_migration_preinstall.sh is not required).
//  3. /Applications and /Applications/CrossDeck.app are writable by this user.
// Returns true if this path handled the update (setting *out_code), or false to
// cleanly fall back to privileged .pkg installation before publishing `ready`.
bool TryUnprivilegedAtomicUpdate(const fs::path& job, int* out_code) {
  if (!out_code) return false;
  try {
    const auto parsed = ParseJobRequest(job);
    const auto previous = NormalizedBuildVersion();

    if (MaintenanceActive(parsed.application)) {
      *out_code = static_cast<int>(InstallResult::kNotStarted);
      return true;
    }

    auto current_req = CopyStableBundleRequirement(parsed.bundle);
    if (!current_req) return false;
    if (!CanRemoveDirectoryTree(parsed.bundle)) return false;

    std::string installed_driver_version;
    if (!InstalledMicrophoneDriverVersion(&installed_driver_version)) return false;
    if (!VerifiedBundle(parsed.bundle, previous)) return false;

    // Prevent concurrent unprivileged updates for the same installation.
    const std::string lock_path =
        "/tmp/crossdeck-user-update-" +
        Sha256(fs::weakly_canonical(parsed.application).string()) + ".lock";
    ScopedFd lock_fd(open(lock_path.c_str(),
                          O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK, 0600));
    struct stat lock_info{};
    if (lock_fd.get() < 0 || fstat(lock_fd.get(), &lock_info) != 0 ||
        !S_ISREG(lock_info.st_mode) || lock_info.st_uid != geteuid() ||
        (lock_info.st_mode & 0077) != 0) {
      return false;
    }
    if (flock(lock_fd.get(), LOCK_EX | LOCK_NB) != 0) {
      if (errno == EWOULDBLOCK) {
        *out_code = static_cast<int>(InstallResult::kNotStarted);
        return true;
      }
      return false;
    }

    // Stage and verify the package privately, then expand and validate before
    // signaling `ready` to the running GUI.
    const fs::path stage = PrivateDirectory();
    ScopedPathCleanup stage_guard(stage);
    const fs::path staged_pkg = stage / parsed.artifact.filename;
    CopyPackage(job / parsed.artifact.filename, staged_pkg, parsed.artifact);

    const fs::path expand_dir = stage / "expanded";
    if (Run("/usr/sbin/pkgutil", {"--expand-full", staged_pkg.string(), expand_dir.string()}) !=
        0) {
      return false;
    }

    // Require the packaged virtual microphone driver to match what is already
    // installed in /Library/Audio/Plug-Ins/HAL; any version change falls back
    // to privileged .pkg installation.
    std::string packaged_driver_version;
    const fs::path driver_plists[] = {
        expand_dir / "CrossDeckMicrophone.pkg" / "Payload" / "CrossDeckMicrophone.driver" /
            "Contents" / "Info.plist",
        expand_dir / "CrossDeckMicrophone.pkg" / "Payload" / "Library" / "Audio" / "Plug-Ins" /
            "HAL" / "CrossDeckMicrophone.driver" / "Contents" / "Info.plist",
    };
    bool found_packaged_driver = false;
    for (const auto& candidate : driver_plists) {
      if (ReadPlistRawString(candidate, "CFBundleVersion", &packaged_driver_version)) {
        found_packaged_driver = true;
        break;
      }
    }
    if (!found_packaged_driver || packaged_driver_version != installed_driver_version) {
      return false;
    }

    const fs::path extracted_app = LocateExpandedAppBundle(expand_dir);
    if (extracted_app.empty() || !VerifiedBundle(extracted_app, parsed.artifact.version) ||
        !BundleMatchesRequirement(extracted_app, current_req.get())) {
      return false;
    }

    // Preconditions and package verification all succeeded: take ownership of
    // the coordinator handshake from this point onward.
    if (fs::exists(job / "cancel") || !fs::create_directory(job / "ready")) {
      *out_code = static_cast<int>(InstallResult::kNotStarted);
      return true;
    }
    if (!WaitForCoordinatorReady(job)) {
      *out_code = static_cast<int>(InstallResult::kNotStarted);
      return true;
    }

    try {
      WaitForApplicationExit(parsed.application);
    } catch (const std::exception&) {
      *out_code = static_cast<int>(InstallResult::kNotStarted);
      return true;
    }

    if (!VerifiedBundle(parsed.bundle, previous)) {
      *out_code = static_cast<int>(InstallResult::kRepairRequired);
      return true;
    }

    const fs::path staged_new =
        parsed.bundle.parent_path() /
        (".CrossDeck.app.new." + std::to_string(getpid()) + "." + RandomId());
    ScopedPathCleanup staged_new_guard(staged_new);

    if (!StageBundleToApplications(extracted_app, staged_new)) {
      *out_code = static_cast<int>(InstallResult::kVerifiedAfterFailure);
      return true;
    }

    // Keep admin-group write access on the new bundle so any admin user on this
    // Mac can continue zero-prompt updates. Only grant group write after admin
    // group ownership succeeds, then re-verify signature afterward.
    try {
      if (Run("/usr/bin/chgrp", {"-Rh", "admin", staged_new.string()}) == 0) {
        (void)Run("/bin/chmod", {"-R", "g+w", staged_new.string()});
      }
    } catch (const std::exception&) {}

    if (!VerifiedBundle(staged_new, parsed.artifact.version) ||
        !BundleMatchesRequirement(staged_new, current_req.get())) {
      *out_code = static_cast<int>(InstallResult::kVerifiedAfterFailure);
      return true;
    }

    if (renamex_np(staged_new.c_str(), parsed.bundle.c_str(), RENAME_SWAP) != 0) {
      *out_code = static_cast<int>(InstallResult::kVerifiedAfterFailure);
      return true;
    }

    // `parsed.bundle` is now the new app and `staged_new` holds the previous app.
    if (!VerifiedBundle(parsed.bundle, parsed.artifact.version)) {
      if (renamex_np(staged_new.c_str(), parsed.bundle.c_str(), RENAME_SWAP) == 0 &&
          VerifiedBundle(parsed.bundle, previous)) {
        *out_code = static_cast<int>(InstallResult::kVerifiedAfterFailure);
      } else {
        staged_new_guard.Dismiss();
        *out_code = static_cast<int>(InstallResult::kRepairRequired);
      }
      return true;
    }

    staged_new_guard.Clean();
    stage_guard.Clean();
    RunBestEffortAutostartMigrate(parsed.bundle);
    *out_code = static_cast<int>(InstallResult::kInstalled);
    return true;
  } catch (const std::exception&) {
    // Only fall back to privileged installation if we have not yet published `ready`.
    std::error_code ec;
    if (fs::exists(job / "ready", ec)) {
      *out_code = static_cast<int>(InstallResult::kNotStarted);
      return true;
    }
    return false;
  }
}

using AuthExecuteWithPrivilegesFn = OSStatus (*)(AuthorizationRef, const char*,
                                                 AuthorizationFlags, char* const*, FILE**);

AuthExecuteWithPrivilegesFn ResolveAuthExecuteWithPrivileges() {
  if (void* sym = dlsym(RTLD_DEFAULT, "AuthorizationExecuteWithPrivileges")) {
    return reinterpret_cast<AuthExecuteWithPrivilegesFn>(sym);
  }
  if (void* lib = dlopen("/System/Library/Frameworks/Security.framework/Security",
                         RTLD_LAZY | RTLD_LOCAL)) {
    if (void* sym = dlsym(lib, "AuthorizationExecuteWithPrivileges")) {
      return reinterpret_cast<AuthExecuteWithPrivilegesFn>(sym);
    }
  }
  return nullptr;
}

int RunWithSystemInstallerFallback(const fs::path& job) {
  try {
    const auto parsed = ParseJobRequest(job);
    const auto previous = NormalizedBuildVersion();
    if (!VerifiedBundle(parsed.bundle, previous)) {
      return static_cast<int>(InstallResult::kRepairRequired);
    }

    const fs::path stage = PrivateDirectory();
    ScopedPathCleanup stage_guard(stage);
    const fs::path staged_pkg = stage / parsed.artifact.filename;
    CopyPackage(job / parsed.artifact.filename, staged_pkg, parsed.artifact);

    if (fs::exists(job / "cancel") || !fs::create_directory(job / "ready")) {
      return static_cast<int>(InstallResult::kNotStarted);
    }
    if (!WaitForCoordinatorReady(job)) {
      return static_cast<int>(InstallResult::kNotStarted);
    }
    try {
      WaitForApplicationExit(parsed.application);
    } catch (const std::exception&) {
      return static_cast<int>(InstallResult::kNotStarted);
    }

    const int open_status = Run("/usr/bin/open", {"-W", "-a", "Installer", staged_pkg.string()});
    if (open_status == 0 && VerifiedBundle(parsed.bundle, parsed.artifact.version)) {
      return static_cast<int>(InstallResult::kInstalled);
    }
    if (VerifiedBundle(parsed.bundle, previous)) {
      return static_cast<int>(InstallResult::kVerifiedAfterFailure);
    }
    return static_cast<int>(InstallResult::kRepairRequired);
  } catch (const std::exception&) {
    return 1;
  }
}

int RunWithNativeAuthorization(const fs::path& executable, const fs::path& job) {
  const auto exec_with_privs = ResolveAuthExecuteWithPrivileges();
  if (!exec_with_privs) {
    return RunWithSystemInstallerFallback(job);
  }

  ScopedAuthorization auth;
  if (AuthorizationCreate(nullptr, kAuthorizationEmptyEnvironment, kAuthorizationFlagDefaults,
                          auth.put()) != errAuthorizationSuccess) {
    return 1;
  }

  std::string tool_path = executable.string();
  AuthorizationItem right{kAuthorizationRightExecute, tool_path.size(), tool_path.data(), 0};
  AuthorizationRights rights{1, &right};
  const AuthorizationFlags flags = kAuthorizationFlagDefaults |
                                   kAuthorizationFlagInteractionAllowed |
                                   kAuthorizationFlagPreAuthorize |
                                   kAuthorizationFlagExtendRights;

  OSStatus status =
      AuthorizationCopyRights(auth.get(), &rights, kAuthorizationEmptyEnvironment, flags, nullptr);
  if (status != errAuthorizationSuccess) {
    return 1;
  }

  std::string arg_install = "--install";
  std::string arg_job = job.string();
  char* argv[] = {arg_install.data(), arg_job.data(), nullptr};
  FILE* pipe = nullptr;
  status = exec_with_privs(auth.get(), tool_path.c_str(), kAuthorizationFlagDefaults, argv, &pipe);
  if (status != errAuthorizationSuccess) {
    if (status == errAuthorizationCanceled || status == errAuthorizationDenied) {
      return 1;
    }
    return RunWithSystemInstallerFallback(job);
  }

  if (pipe) {
    char discard[1024];
    while (std::fread(discard, 1, sizeof(discard), pipe) > 0) {}
    std::fclose(pipe);
  }

  int wstatus = 0;
  pid_t waited = -1;
  do {
    waited = waitpid(-1, &wstatus, 0);
  } while (waited < 0 && errno == EINTR);

  if (waited > 0 && WIFEXITED(wstatus)) {
    const int code = WEXITSTATUS(wstatus);
    return IsValidInstallOutcome(code) ? code : 1;
  }

  // Fallback verification only if the child was already reaped after commit.
  std::error_code ec;
  if (waited < 0 && errno == ECHILD && fs::exists(job / "coordinator-ready", ec)) {
    try {
      const auto parsed = ParseJobRequest(job);
      if (VerifiedBundle(parsed.bundle, parsed.artifact.version)) {
        return static_cast<int>(InstallResult::kInstalled);
      }
      if (VerifiedBundle(parsed.bundle, NormalizedBuildVersion())) {
        return static_cast<int>(InstallResult::kVerifiedAfterFailure);
      }
      return static_cast<int>(InstallResult::kRepairRequired);
    } catch (const std::exception&) {}
  }
  return 1;
}
}  // namespace

fs::path ExecutablePath() {
  uint32_t size = 0;
  _NSGetExecutablePath(nullptr, &size);
  std::vector<char> buffer(size);
  if (_NSGetExecutablePath(buffer.data(), &size)) throw std::runtime_error("Cannot locate executable");
  return fs::canonical(buffer.data());
}

bool SupportedInstallation(const fs::path& application) {
  return application == fs::path("/Applications/CrossDeck.app/Contents/MacOS/CrossDeck") &&
         fs::is_regular_file(HelperPath(application));
}

int RunElevated(const fs::path& executable, const fs::path& job) {
  int unprivileged_code = 1;
  if (TryUnprivilegedAtomicUpdate(job, &unprivileged_code)) {
    return unprivileged_code;
  }
  return RunWithNativeAuthorization(executable, job);
}

void WaitForApplicationExit(const fs::path& application) {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(45);
  do {
    const int count = proc_listallpids(nullptr, 0);
    if (count <= 0) throw std::runtime_error("Cannot enumerate CrossDeck processes");
    std::vector<pid_t> pids(static_cast<std::size_t>(count) + 256);
    const int length = proc_listallpids(pids.data(), static_cast<int>(pids.size() * sizeof(pid_t)));
    if (length <= 0 || length >= static_cast<int>(pids.size()))
      throw std::runtime_error("Cannot inspect all CrossDeck processes");
    bool running = false;
    for (int i = 0; i < length; ++i) {
      char path[PROC_PIDPATHINFO_MAXSIZE]{};
      if (proc_pidpath(pids[i], path, sizeof(path)) > 0) {
        if (fs::path(path) == application) running = true;
      } else {
        char name[1024]{};
        if (proc_name(pids[i], name, sizeof(name)) > 0 && std::string(name) == "CrossDeck")
          running = true;
      }
    }
    if (!running) return;
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
  } while (std::chrono::steady_clock::now() < deadline);
  throw std::runtime_error("CrossDeck is still running in another session");
}

InstallResult InstallPackage(const fs::path& package, const fs::path& application,
                             const Artifact& artifact) {
  // When launched via AuthorizationExecuteWithPrivileges, euid is 0 while ruid
  // may still be the desktop user. Align ruid/rgid to 0 before invoking
  // /usr/sbin/installer so bash preinstall/postinstall scripts do not drop euid.
  if (geteuid() == 0) {
    if (getegid() == 0 && getgid() != 0) (void)setgid(0);
    if (getuid() != 0) (void)setuid(0);
  }

  const auto bundle = application.parent_path().parent_path().parent_path();
  const auto previous = NormalizedBuildVersion();
  if (!VerifiedBundle(bundle, previous)) return InstallResult::kRepairRequired;

  // Keep a private, same-volume copy outside the disposable package stage.
  // copyfile clones individual files when possible and copies them otherwise.
  auto work = (bundle.parent_path() / ".crossdeck-update-XXXXXX").string();
  if (!mkdtemp(work.data())) return InstallResult::kNotStarted;
  const auto backup = fs::path(work) / bundle.filename();
  std::error_code ignored;
  if (copyfile(bundle.c_str(), backup.c_str(), nullptr,
               COPYFILE_ALL | COPYFILE_RECURSIVE | COPYFILE_CLONE | COPYFILE_NOFOLLOW) != 0 ||
      !VerifiedBundle(backup, previous)) {
    fs::remove_all(work, ignored);
    return InstallResult::kNotStarted;
  }

  const int code = Run("/usr/sbin/installer", {"-pkg", package.string(), "-target", "/"});
  if (code == 0 && VerifiedBundle(bundle, artifact.version)) {
    fs::remove_all(work, ignored);
    return InstallResult::kInstalled;
  }
  if (!VerifiedBundle(bundle, previous)) {
    // Never remove a live bundle to make room for the backup. If the installer
    // removed it, restore only into the still-vacant destination.
    const auto target = fs::symlink_status(bundle);
    const auto flags = fs::exists(target) ? RENAME_SWAP : RENAME_EXCL;
    if ((fs::exists(target) && !fs::is_directory(target)) ||
        !VerifiedBundle(backup, previous) ||
        renamex_np(backup.c_str(), bundle.c_str(), flags) != 0 ||
        !VerifiedBundle(bundle, previous)) return InstallResult::kRepairRequired;
  }
  fs::remove_all(work, ignored);
  return InstallResult::kVerifiedAfterFailure;
}

void NotifyRepairRequired(const std::string& message) {
  Launch("/usr/bin/osascript", {"-e", "display alert \"CrossDeck\" message " +
                                AppleScriptString(message) + " as critical"});
}

std::vector<std::string> RestartArguments() { return {}; }

void Restart(const fs::path&, const std::vector<std::string>&) {
  Launch("/usr/bin/open", {"/Applications/CrossDeck.app"});
}

RemoteUpdateCapability QueryRemoteUpdateCapabilityForBuild(bool portable_build) {
  RemoteUpdateCapability cap;
  if (portable_build) {
    cap.reason = "portable_build";
    return cap;
  }
  if (PublicKey().size() != 64) {
    cap.reason = "update_key_unavailable";
    return cap;
  }
  try {
    const auto application = ExecutablePath();
    if (!SupportedInstallation(application)) {
      cap.reason = "unsupported_installation";
      return cap;
    }
    const auto bundle = application.parent_path().parent_path().parent_path();
    cap.supported = true;
    if (CanAttemptUnprivilegedUpdate(bundle)) {
      cap.silent_capable = true;
      cap.requires_local_auth = false;
      cap.reason = "macos_user_atomic_replace";
    } else {
      cap.silent_capable = false;
      cap.requires_local_auth = true;
      cap.reason = "macos_admin_auth_required";
    }
    return cap;
  } catch (const std::exception&) {
    cap.reason = "unsupported_installation";
    return cap;
  }
}
}  // namespace crossdesk::updater
