#include "updater/update_platform.h"

#include <CoreFoundation/CoreFoundation.h>
#include <Security/Security.h>
#include <copyfile.h>
#include <fcntl.h>
#include <libproc.h>
#include <mach-o/dyld.h>
#include <nlohmann/json.hpp>
#include <stdio.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace crossdesk::updater {
namespace {
constexpr const char* kExpectedBundleId = "io.crossdeck.app";
// Official 20-year CrossDeck release leaf certificate SHA-1 fingerprint.
constexpr const char* kPinnedReleaseLeafSha1 =
    "68761fb286214c82b8ae38dd786f91ab69010133";
// Pinned designated requirement accepting either the official 20-year release
// leaf certificate SHA-1 or a future Apple Developer ID Application certificate.
constexpr const char* kPinnedReleaseRequirement =
    "identifier \"io.crossdeck.app\" and ("
    "certificate leaf = H\"68761fb286214c82b8ae38dd786f91ab69010133\" or "
    "(anchor apple generic and "
    "certificate 1[field.1.2.840.113635.100.6.2.6] and "
    "certificate leaf[field.1.2.840.113635.100.6.1.13]))";
constexpr const char* kInstalledMicrophoneDriver =
    "/Library/Audio/Plug-Ins/HAL/CrossDeckMicrophone.driver";
constexpr SecCSFlags kStrictValidationFlags = static_cast<SecCSFlags>(
    kSecCSCheckAllArchitectures | kSecCSCheckNestedCode | kSecCSStrictValidate);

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

std::string ToLowerAscii(std::string_view input) {
  std::string out(input.size(), '\0');
  std::transform(input.begin(), input.end(), out.begin(), [](unsigned char c) {
    return static_cast<char>(std::tolower(c));
  });
  return out;
}

bool IsLowercaseSha256Hex(std::string_view value) {
  if (value.size() != 64) return false;
  return std::all_of(value.begin(), value.end(), [](unsigned char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
  });
}

bool IsSafeAbsolutePackagePath(const fs::path& path) {
  if (!path.is_absolute()) return false;
  const std::string raw = path.string();
  if (raw.empty() || raw.size() > 1024) return false;
  for (unsigned char c : raw) {
    if (c < 0x20 || c == 0x7f) return false;
  }
  for (const auto& part : path) {
    if (part == "..") return false;
  }
  struct stat st{};
  return lstat(raw.c_str(), &st) == 0 && S_ISREG(st.st_mode) &&
         st.st_uid == geteuid() && (st.st_mode & 0077) == 0;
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

bool EnsurePrivateOwnedDirectory(const fs::path& dir) {
  if (dir.empty() || !dir.is_absolute()) return false;
  std::error_code ec;
  const auto parent = dir.parent_path();
  if (!parent.empty()) {
    fs::create_directories(parent, ec);
    if (ec) return false;
  }
  if (mkdir(dir.c_str(), 0700) != 0 && errno != EEXIST) return false;
  struct stat st{};
  if (lstat(dir.c_str(), &st) != 0 || !S_ISDIR(st.st_mode) || st.st_uid != geteuid()) {
    return false;
  }
  return chmod(dir.c_str(), 0700) == 0;
}

fs::path ResolvePrivateUserTempDir() {
  // Prefer per-user Darwin temporary directory (owned by current user, 0700).
  const std::size_t required = confstr(_CS_DARWIN_USER_TEMP_DIR, nullptr, 0);
  if (required > 1 && required <= 4096) {
    std::string buf(required, '\0');
    const std::size_t written = confstr(_CS_DARWIN_USER_TEMP_DIR, buf.data(), buf.size());
    if (written > 1 && written <= buf.size()) {
      buf.resize(written - 1);
      const fs::path base(buf);
      struct stat base_st{};
      if (base.is_absolute() && lstat(base.c_str(), &base_st) == 0 &&
          S_ISDIR(base_st.st_mode) && base_st.st_uid == geteuid()) {
        const fs::path candidate = base / kExpectedBundleId;
        if (EnsurePrivateOwnedDirectory(candidate)) return candidate;
      }
    }
  }

  // Fallback to ~/Library/Caches/io.crossdeck.app (0700), never world-writable /tmp.
  const char* home = std::getenv("HOME");
  if (home && home[0] == '/') {
    const fs::path caches = fs::path(home) / "Library" / "Caches";
    struct stat caches_st{};
    if (lstat(caches.c_str(), &caches_st) == 0 && S_ISDIR(caches_st.st_mode) &&
        caches_st.st_uid == geteuid()) {
      const fs::path candidate = caches / kExpectedBundleId;
      if (EnsurePrivateOwnedDirectory(candidate)) return candidate;
    }
  }
  return {};
}

fs::path CreatePrivateUserStageDirectory() {
  const fs::path root = ResolvePrivateUserTempDir();
  if (!root.empty()) {
    std::string pattern = (root / "stage-XXXXXX").string();
    if (mkdtemp(pattern.data())) {
      struct stat st{};
      if (lstat(pattern.c_str(), &st) == 0 && S_ISDIR(st.st_mode) &&
          st.st_uid == geteuid() && chmod(pattern.c_str(), 0700) == 0) {
        return fs::path(pattern);
      }
      std::error_code ignored;
      fs::remove_all(pattern, ignored);
    }
  }
  return PrivateDirectory();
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

ScopedCfRef<SecRequirementRef> CopyPinnedReleaseRequirement() {
  ScopedCfRef<CFStringRef> text(CFStringCreateWithCString(
      kCFAllocatorDefault, kPinnedReleaseRequirement, kCFStringEncodingUTF8));
  if (!text) return {};
  SecRequirementRef raw_req = nullptr;
  if (SecRequirementCreateWithString(text.get(), kSecCSDefaultFlags, &raw_req) != errSecSuccess ||
      !raw_req) {
    return {};
  }
  return ScopedCfRef<SecRequirementRef>(raw_req);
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

// Extract the installed bundle's Designated Requirement only when it passes the
// pinned official release certificate leaf SHA-1 (or Apple Developer ID)
// requirement and is never ad-hoc or cdhash-pinned.
ScopedCfRef<SecRequirementRef> CopyStableBundleRequirement(const fs::path& bundle) {
  auto pinned = CopyPinnedReleaseRequirement();
  auto code = CreateStaticCodeForBundle(bundle);
  if (!pinned || !code) return {};
  if (SecStaticCodeCheckValidity(code.get(), kStrictValidationFlags, pinned.get()) !=
      errSecSuccess) {
    return {};
  }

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
  const std::string req_lower = ToLowerAscii(req_text);
  const bool has_identifier =
      req_text.find("identifier \"io.crossdeck.app\"") != std::string::npos;
  const bool has_pinned_leaf =
      req_lower.find(std::string("certificate leaf = h\"") + kPinnedReleaseLeafSha1 + "\"") !=
      std::string::npos;
  const bool has_apple_anchor =
      req_text.find("anchor apple generic") != std::string::npos;
  const bool uses_cdhash = req_lower.find("cdhash") != std::string::npos;
  if (!has_identifier || (!has_pinned_leaf && !has_apple_anchor) || uses_cdhash) return {};
  if (SecStaticCodeCheckValidity(code.get(), kStrictValidationFlags, requirement.get()) !=
      errSecSuccess) {
    return {};
  }
  return requirement;
}

bool BundleMatchesRequirement(const fs::path& bundle, SecRequirementRef requirement) {
  if (!requirement) return false;
  auto pinned = CopyPinnedReleaseRequirement();
  auto code = CreateStaticCodeForBundle(bundle);
  if (!pinned || !code) return false;
  return SecStaticCodeCheckValidity(code.get(), kStrictValidationFlags, pinned.get()) ==
             errSecSuccess &&
         SecStaticCodeCheckValidity(code.get(), kStrictValidationFlags, requirement) ==
             errSecSuccess;
}

bool VerifiedBundle(const fs::path& bundle, const std::string& version) {
  try {
    const auto contents = bundle / "Contents";
    const auto bundle_status = fs::symlink_status(bundle);
    if (!fs::is_directory(bundle_status) || fs::is_symlink(bundle_status)) return false;
    if (!InstalledExecutable(contents / "MacOS" / "CrossDeck") ||
        !InstalledExecutable(contents / "MacOS" / "crossdeck_updater")) return false;
    std::string bundle_id;
    if (!ReadPlistRawString(contents / "Info.plist", "CFBundleIdentifier", &bundle_id) ||
        bundle_id != kExpectedBundleId) return false;
    std::string installed;
    if (!ReadPlistRawString(contents / "Info.plist", "CFBundleVersion", &installed) ||
        (installed != version && installed != "v" + version)) return false;
    auto pinned = CopyPinnedReleaseRequirement();
    auto code = CreateStaticCodeForBundle(bundle);
    if (!pinned || !code) return false;
    if (SecStaticCodeCheckValidity(code.get(), kStrictValidationFlags, pinned.get()) !=
        errSecSuccess) {
      return false;
    }
    return Run("/usr/bin/codesign",
               {"--verify", "--deep", "--strict",
                std::string("-R=") + kPinnedReleaseRequirement, bundle.string()}) == 0;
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

void TightenBundlePermissions(const fs::path& bundle, bool enforce_root_owner) {
  try {
    if (enforce_root_owner && geteuid() == 0) {
      (void)Run("/usr/sbin/chown", {"-Rh", "root:wheel", bundle.string()});
    }
    (void)Run("/bin/chmod", {"-R", "go-w", bundle.string()});
  } catch (const std::exception&) {}
}

// Perform a zero-elevation, zero-prompt atomic app swap ONLY when the current
// user already owns write permissions on the bundle (never via admin group write),
// the microphone driver version is unchanged, and the bundle passes pinned
// signature verification before and after swap.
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

    // Acquire a per-user lock inside a private 0700 directory (never /tmp).
    const fs::path lock_dir = ResolvePrivateUserTempDir();
    if (lock_dir.empty()) return false;
    const fs::path lock_path =
        lock_dir / ("crossdeck-user-update-" +
                    Sha256(fs::weakly_canonical(parsed.application).string()) + ".lock");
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
    const fs::path stage = CreatePrivateUserStageDirectory();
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

    // Never grant group or other write access. Strip any write bits for
    // group/others and re-verify pinned signatures immediately before swap.
    TightenBundlePermissions(staged_new, /*enforce_root_owner=*/false);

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
    // Re-verify pinned signature AND matching requirement after swap.
    if (!VerifiedBundle(parsed.bundle, parsed.artifact.version) ||
        !BundleMatchesRequirement(parsed.bundle, current_req.get())) {
      if (VerifiedBundle(staged_new, previous) &&
          renamex_np(staged_new.c_str(), parsed.bundle.c_str(), RENAME_SWAP) == 0 &&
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

// Install a verified .pkg via macOS native administrator authorization without
// legacy privilege execution APIs and without ever executing an application-
// bundle binary as root. Only SIP-protected system binaries run under elevated
// privileges, and root re-verifies the package SHA-256 inside a root-owned
// 0700 directory before invoking /usr/sbin/installer.
int RunWithPrivilegedInstaller(const fs::path& job) {
  try {
    const auto parsed = ParseJobRequest(job);
    const auto previous = NormalizedBuildVersion();
    if (!IsLowercaseSha256Hex(parsed.artifact.sha256)) {
      return static_cast<int>(InstallResult::kNotStarted);
    }
    if (MaintenanceActive(parsed.application)) {
      return static_cast<int>(InstallResult::kNotStarted);
    }
    if (!VerifiedBundle(parsed.bundle, previous)) {
      return static_cast<int>(InstallResult::kRepairRequired);
    }

    const fs::path stage = CreatePrivateUserStageDirectory();
    ScopedPathCleanup stage_guard(stage);
    const fs::path staged_pkg = stage / parsed.artifact.filename;
    CopyPackage(job / parsed.artifact.filename, staged_pkg, parsed.artifact);
    if (chmod(staged_pkg.c_str(), 0600) != 0 || !IsSafeAbsolutePackagePath(staged_pkg)) {
      return static_cast<int>(InstallResult::kNotStarted);
    }

    // Expand and verify the packaged app bundle against the pinned official
    // leaf certificate SHA-1 before prompting for administrator privileges.
    const fs::path expand_dir = stage / "expanded";
    ScopedPathCleanup expand_guard(expand_dir);
    if (Run("/usr/sbin/pkgutil", {"--expand-full", staged_pkg.string(), expand_dir.string()}) !=
        0) {
      return static_cast<int>(InstallResult::kNotStarted);
    }
    const fs::path extracted_app = LocateExpandedAppBundle(expand_dir);
    if (extracted_app.empty() || !VerifiedBundle(extracted_app, parsed.artifact.version)) {
      return static_cast<int>(InstallResult::kNotStarted);
    }
    expand_guard.Clean();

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

    // Re-verify the staged package right before handing it to root.
    if (!IsSafeAbsolutePackagePath(staged_pkg)) {
      return static_cast<int>(InstallResult::kNotStarted);
    }
    VerifyPackage(staged_pkg, parsed.artifact);

    // Pass pkgPath and expectedHash as out-of-band AppleScript argv items and
    // escape them with `quoted form of`, eliminating shell/AppleScript injection.
    static constexpr const char* kElevatedInstallScript =
        "on run argv\n"
        "  set pkgPath to item 1 of argv\n"
        "  set expectedHash to item 2 of argv\n"
        "  set cmd to \"umask 077; \" & "
        "\"[ -f \" & quoted form of pkgPath & \" ] && [ ! -L \" & quoted form of pkgPath & \" ] || exit 11; \" & "
        "\"d=$(/usr/bin/mktemp -d /private/tmp/crossdeck-install.XXXXXX) || exit 12; \" & "
        "\"trap '/bin/rm -rf \\\"$d\\\"' EXIT; \" & "
        "\"/bin/chmod 700 \\\"$d\\\" || exit 13; \" & "
        "\"/bin/cp -f -- \" & quoted form of pkgPath & \" \\\"$d/update.pkg\\\" || exit 14; \" & "
        "\"actual=$(/usr/bin/shasum -a 256 \\\"$d/update.pkg\\\" | /usr/bin/awk '{print $1}'); \" & "
        "\"[ \\\"$actual\\\" = \" & quoted form of expectedHash & \" ] || exit 15; \" & "
        "\"/usr/sbin/installer -pkg \\\"$d/update.pkg\\\" -target / || exit 16; \" & "
        "\"if [ -d /Applications/CrossDeck.app ] && [ ! -L /Applications/CrossDeck.app ]; then \" & "
        "\"/usr/sbin/chown -Rh root:wheel /Applications/CrossDeck.app; \" & "
        "\"/bin/chmod -R go-w /Applications/CrossDeck.app; fi\"\n"
        "  do shell script cmd with prompt \"CrossDeck needs administrator privileges to install the verified update.\" with administrator privileges\n"
        "end run";

    const int status = Run("/usr/bin/osascript",
                           {"-e", kElevatedInstallScript, "--",
                            staged_pkg.string(), parsed.artifact.sha256});
    if (status == 0 && VerifiedBundle(parsed.bundle, parsed.artifact.version)) {
      return static_cast<int>(InstallResult::kInstalled);
    }
    if (VerifiedBundle(parsed.bundle, previous)) {
      return static_cast<int>(InstallResult::kVerifiedAfterFailure);
    }
    return static_cast<int>(InstallResult::kRepairRequired);
  } catch (const std::exception&) {
    std::error_code ec;
    if (fs::exists(job / "ready", ec)) {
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

int RunElevated(const fs::path&, const fs::path& job) {
  int unprivileged_code = 1;
  if (TryUnprivilegedAtomicUpdate(job, &unprivileged_code)) {
    return unprivileged_code;
  }
  return RunWithPrivilegedInstaller(job);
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
  if (geteuid() != 0) return InstallResult::kNotStarted;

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
  if (code == 0) {
    TightenBundlePermissions(bundle, /*enforce_root_owner=*/true);
  }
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
    TightenBundlePermissions(bundle, /*enforce_root_owner=*/true);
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
