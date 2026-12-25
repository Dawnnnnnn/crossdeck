#include "mac_permission_migration.h"

#import <Foundation/Foundation.h>
#include <ApplicationServices/ApplicationServices.h>
#include <CoreGraphics/CoreGraphics.h>
#include <Security/Security.h>
#include <fcntl.h>
#include <nlohmann/json.hpp>
#include <sys/stat.h>
#include <signal.h>
#include <unistd.h>

#include <chrono>
#include <cerrno>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <thread>

#include "private_file.h"
#include "platform/single_instance.h"

namespace crossdesk {
namespace {
using nlohmann::json;
constexpr const char* kMigrationFile =
    "/Library/Application Support/CrossDeck/permission-migration.json";
// Official 20-year CrossDeck release leaf certificate SHA-1 fingerprint.
constexpr const char* kPinnedReleaseRequirement =
    "identifier \"io.crossdeck.app\" and ("
    "certificate leaf = H\"68761fb286214c82b8ae38dd786f91ab69010133\" or "
    "(anchor apple generic and "
    "certificate 1[field.1.2.840.113635.100.6.2.6] and "
    "certificate leaf[field.1.2.840.113635.100.6.1.13]))";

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

bool HasStableCodeSignature() {
  SecCodeRef code = nullptr;
  SecStaticCodeRef static_code = nullptr;
  SecRequirementRef requirement = nullptr;
  SecRequirementRef pinned = nullptr;
  CFStringRef requirement_string = nullptr;
  bool valid = false;
  CFStringRef pinned_str = CFStringCreateWithCString(
      kCFAllocatorDefault, kPinnedReleaseRequirement, kCFStringEncodingUTF8);
  if (pinned_str != nullptr &&
      SecRequirementCreateWithString(pinned_str, kSecCSDefaultFlags, &pinned) ==
          errSecSuccess &&
      pinned != nullptr &&
      SecCodeCopySelf(kSecCSDefaultFlags, &code) == errSecSuccess &&
      code != nullptr &&
      SecCodeCheckValidityWithErrors(code, kSecCSDefaultFlags, pinned,
                                     nullptr) == errSecSuccess &&
      SecCodeCopyStaticCode(code, kSecCSDefaultFlags, &static_code) ==
          errSecSuccess &&
      static_code != nullptr &&
      SecStaticCodeCheckValidityWithErrors(
          static_code, static_cast<SecCSFlags>(kSecCSStrictValidate), pinned,
          nullptr) == errSecSuccess &&
      SecCodeCopyDesignatedRequirement(code, kSecCSDefaultFlags, &requirement) ==
          errSecSuccess &&
      requirement != nullptr &&
      SecCodeCheckValidityWithErrors(code, kSecCSDefaultFlags, requirement,
                                     nullptr) == errSecSuccess &&
      SecRequirementCopyString(requirement, kSecCSDefaultFlags,
                               &requirement_string) == errSecSuccess &&
      requirement_string != nullptr) {
    NSString* req = (__bridge NSString*)requirement_string;
    const bool has_identifier =
        [req containsString:@"identifier \"io.crossdeck.app\""];
    const bool has_pinned_leaf =
        [req rangeOfString:@"68761fb286214c82b8ae38dd786f91ab69010133"
                   options:NSCaseInsensitiveSearch].location != NSNotFound;
    const bool has_apple_anchor =
        [req containsString:@"anchor apple generic"];
    const bool uses_cdhash = [req containsString:@"cdhash"];
    valid = has_identifier && (has_pinned_leaf || has_apple_anchor) && !uses_cdhash;
  }
  if (pinned_str) CFRelease(pinned_str);
  if (pinned) CFRelease(pinned);
  if (requirement_string) CFRelease(requirement_string);
  if (requirement) CFRelease(requirement);
  if (static_code) CFRelease(static_code);
  if (code) CFRelease(code);
  return valid;
}

bool KnownBundleId(const std::string& value) {
  return value == "io.crossdeck.app" ||
         value == "cn.crossdesk.app" || value == "cn.crossdesk.CrossDesk" ||
         value == "com.crossdesk.app" || value == "com.crossdesk.CrossDesk" ||
         value == "com.kunkundi.crossdesk" || value == "com.kunkundi.CrossDesk";
}

bool PermissionGranted(const std::string& service) {
  if (service == "Accessibility") return AXIsProcessTrusted();
  return CGPreflightScreenCaptureAccess();
}

bool ResetPermission(const std::string& service, const std::string& bundle_id) {
  NSTask* task = [[NSTask alloc] init];
  task.executableURL = [NSURL fileURLWithPath:@"/usr/bin/tccutil"];
  task.arguments = @[@"reset", @(service.c_str()), @(bundle_id.c_str())];
  task.standardOutput = [NSFileHandle fileHandleWithNullDevice];
  task.standardError = [NSFileHandle fileHandleWithNullDevice];
  NSError* error = nil;
  if (![task launchAndReturnError:&error]) return false;
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (task.running && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
  if (task.running) {
    kill(task.processIdentifier, SIGKILL);
    [task waitUntilExit];
    return false;
  }
  [task waitUntilExit];
  return task.terminationReason == NSTaskTerminationReasonExit &&
         task.terminationStatus == 0;
}

MacPermissionMigrationResult Migrate(bool retry) {
  if (!HasStableCodeSignature()) return {};
  const int raw_fd = open(kMigrationFile, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
  if (raw_fd < 0) {
    if (errno == ENOENT) return {};
    throw std::runtime_error("Cannot read the permission migration marker");
  }
  ScopedFd fd(raw_fd);
  struct stat info {};
  if (fstat(fd.get(), &info) != 0 || !S_ISREG(info.st_mode) || info.st_uid != 0 ||
      (info.st_mode & 0022) != 0 || info.st_size <= 0 || info.st_size > 16384) {
    throw std::runtime_error("Invalid permission migration marker ownership or size");
  }
  std::string content(static_cast<std::size_t>(info.st_size), '\0');
  std::size_t offset = 0;
  while (offset < content.size()) {
    const ssize_t n = read(fd.get(), content.data() + offset, content.size() - offset);
    if (n < 0) {
      if (errno == EINTR) continue;
      throw std::runtime_error("Cannot read the permission migration marker");
    }
    if (n == 0) break;
    offset += static_cast<std::size_t>(n);
  }
  if (offset != content.size()) {
    throw std::runtime_error("Incomplete permission migration marker");
  }
  const json migration = json::parse(content);
  const std::string generation = migration.at("migration_id");
  const std::string bundle_id = migration.at("legacy_bundle_id");
  const std::string app_path = migration.at("app_path");
  NSUUID* uuid = [[NSUUID alloc] initWithUUIDString:@(generation.c_str())];
  if (migration.at("schema") != 1 || !uuid || !KnownBundleId(bundle_id)) {
    throw std::runtime_error("Invalid permission migration marker contents");
  }
  if (![NSBundle.mainBundle.bundlePath isEqualToString:@(app_path.c_str())]) return {};
  if (geteuid() == 0) {
    throw std::runtime_error("Run CrossDeck as the logged-in user to migrate permissions");
  }

  platform::SingleInstanceGuard guard("CrossDeckPermissionMigration");
  std::string lock_error;
  if (guard.TryAcquire(platform::InstanceRole::kClient, lock_error) !=
      platform::InstanceResult::kAcquired) {
    throw std::runtime_error("Permission migration is already running or its lock is unavailable");
  }
  NSURL* support = [NSFileManager.defaultManager
      URLForDirectory:NSApplicationSupportDirectory inDomain:NSUserDomainMask
      appropriateForURL:nil create:YES error:nullptr];
  if (!support) throw std::runtime_error("Cannot find the user's application support directory");
  const std::filesystem::path support_directory(support.fileSystemRepresentation);
  // Older installers could leave the CrossDeck directory owned by root.
  const auto directory = support_directory / "io.crossdeck.app" / "PermissionMigration";
  private_file::EnsureDirectory(directory, true);
  const auto state_file = directory / "progress.json";
  auto previous_file = state_file;
  if (!std::filesystem::exists(state_file)) {
    previous_file = support_directory / "CrossDeck" / "PermissionMigration" / "progress.json";
  }
  json state = {{"schema", 1}, {"migration_id", generation}, {"services", json::object()}};
  if (std::filesystem::exists(previous_file)) {
    state = json::parse(private_file::Read(previous_file));
    if (state.at("schema") != 1 || !state.at("services").is_object()) {
      throw std::runtime_error("Invalid per-user permission migration progress");
    }
    if (state.at("migration_id") != generation) {
      state = {{"schema", 1}, {"migration_id", generation}, {"services", json::object()}};
    }
    if (previous_file != state_file) private_file::Write(state_file, state.dump());
  }

  MacPermissionMigrationResult result;
  for (const std::string service : {"Accessibility", "ScreenCapture"}) {
    const std::string progress = state["services"].value(service, "pending");
    if (progress == "done") continue;
    if (PermissionGranted(service)) {
      // The user may have fixed this manually after a failed/interrupted reset.
      state["services"][service] = "done";
      private_file::Write(state_file, state.dump());
      continue;
    }
    if (!retry && progress != "pending") {
      result.needs_repair = true;
      result.detail += service + " needs a manual retry. ";
      continue;
    }
    // Persist intent before the external operation. An interrupted attempt is
    // offered for explicit retry, never silently repeated at the next launch.
    state["services"][service] = "attempted";
    private_file::Write(state_file, state.dump());
    if (ResetPermission(service, bundle_id)) {
      state["services"][service] = "done";
    } else {
      state["services"][service] = "failed";
      result.needs_repair = true;
      result.detail += service + " reset failed. ";
    }
    private_file::Write(state_file, state.dump());
  }
  return result;
}
}  // namespace

MacPermissionMigrationResult MigrateMacPermissions(bool retry) {
  @autoreleasepool {
    @try {
      try {
        return Migrate(retry);
      } catch (const std::exception& error) {
        return {true, error.what()};
      }
    } @catch (NSException* error) {
      return {true, error.reason.UTF8String ?: "Permission migration failed"};
    }
  }
}
}  // namespace crossdesk
