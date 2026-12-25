/*
 * @Author: DI JUNKUN
 * @Date: 2026-10-20
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _UPDATE_CORE_H_
#define _UPDATE_CORE_H_

#include "network/https_proxy.h"
#include "updater/update_mirror.h"
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>

namespace crossdesk::updater {
namespace fs = std::filesystem;

inline constexpr std::uint64_t kMaxPackageSize = 2ULL * 1024 * 1024 * 1024;
inline constexpr char kDownloadOrigin[] =
    "https://github.com/Dawnnnnnn/crossdeck/releases/download";
inline constexpr char kReleasesPageUrl[] =
    "https://github.com/Dawnnnnnn/crossdeck/releases";

std::string ExpectedDownloadUrl(const std::string& version, const std::string& filename);
std::string ExpectedDeltaFilename(const std::string& platform,
                                  const std::string& from_version,
                                  const std::string& to_version);
bool IsAllowedDownloadUrl(std::string_view url);

struct DeltaArtifact {
  std::string from_version;
  std::string filename;
  std::string url;
  std::string base_sha256;
  std::string patch_sha256;
  std::uint64_t patch_size = 0;
};

struct Artifact {
  std::string platform;
  std::string version;
  std::string filename;
  std::string url;
  std::string sha256;
  std::uint64_t size = 0;
  std::optional<DeltaArtifact> delta;
};

// Only temporary transfer failures may restart a background download.
class TransientDownloadError : public std::runtime_error {
 public:
  explicit TransientDownloadError(const std::string& message, std::chrono::seconds delay = {})
      : std::runtime_error(message), retry_after(delay) {}
  std::chrono::seconds retry_after;
};

// The envelope contains the exact signed UTF-8 payload and a hex Ed25519 signature.
// Never reserialize the payload before verifying it.
Artifact VerifyEnvelope(const std::string& envelope, const std::string& public_key,
                        const std::string& platform,
                        const std::string& current_version);
// Verify a signed manifest envelope for a portable build (metadata integrity
// only; portable builds never invoke the in-place installer).
bool VerifyPortableEnvelope(const std::string& envelope, const std::string& public_key,
                            const std::string& platform, const std::string& expected_version,
                            const std::string& expected_download_url);
std::string PublicKey();
std::string BuildVersion();
std::string PlatformKey(const fs::path& executable, bool portable = false);
std::string DownloadUrl(const std::string& manifest, const std::string& platform,
                        const std::string& version);
std::string SignedDownload(const std::string& manifest, const std::string& platform);
std::string Sha256(const std::string& value);
void VerifyPackage(const fs::path& file, const Artifact& artifact);
void CopyPackage(const fs::path& source, const fs::path& destination, const Artifact& artifact);
void DownloadPackage(const Artifact& artifact, const fs::path& destination,
                     std::atomic<int>& progress, const std::atomic<bool>& cancel,
                     const HttpProxyRoute& proxy = {},
                     UpdateMirror mirror = UpdateMirror::Auto,
                     std::optional<UpdateMirror> preferred_mirror = std::nullopt);
// Applies a signed delta patch to base_package and verifies target SHA-256.
// Returns true on verified reconstruction; returns false without throwing so
// callers can fall back seamlessly to a full-package download.
bool TryApplyDeltaPatch(const Artifact& artifact, const fs::path& base_package,
                        const fs::path& patch_file, const fs::path& destination,
                        std::string* failure_reason = nullptr);
// Injectable delta-first package resolver: prefers signed delta when available
// and valid for base_package; falls back transparently to full package download
// on any mismatch, corruption, or verification failure. Returns true if delta
// succeeded, false if full fallback was used.
bool ResolvePackageWithDeltaFallback(
    const Artifact& artifact, const fs::path& base_package,
    const fs::path& destination,
    const std::function<void(const Artifact&, const fs::path&)>& downloader,
    std::string* fallback_reason = nullptr);
// Production convenience wrapper around ResolvePackageWithDeltaFallback using
// DownloadPackage.
bool DownloadPackageWithDeltaFallback(
    const Artifact& artifact, const fs::path& base_package,
    const fs::path& destination, std::atomic<int>& progress,
    const std::atomic<bool>& cancel, const HttpProxyRoute& proxy = {},
    UpdateMirror mirror = UpdateMirror::Auto,
    std::optional<UpdateMirror> preferred_mirror = std::nullopt,
    std::string* fallback_reason = nullptr);
std::string ReadText(const fs::path& file, std::size_t maximum = 65536);
void WriteText(const fs::path& file, const std::string& text);
fs::path PrivateDirectory();
std::string RandomId();
// ABI boundary between the C++17 core and C++20 GUI (char8_t).
std::string PathUtf8(const fs::path& path);

// Files and installation operations are injectable so failure ordering is tested
// without invoking an actual installer.
struct InstallActions {
  std::function<void()> verify;
  std::function<void()> wait_for_exit;
  std::function<void()> install;
};
void ExecuteInstall(const InstallActions& actions);

struct RemoteUpdateCapability {
  bool supported = false;
  bool silent_capable = false;
  bool requires_local_auth = false;
  std::string reason;
};

enum class RemoteUpdateState {
  Idle = 0,
  Checking,
  UpToDate,
  Available,
  Downloading,
  Verifying,
  ReadyForAuth,
  Installing,
  Restarting,
  Failed,
};

struct RemoteUpdateSnapshot {
  RemoteUpdateState state = RemoteUpdateState::Idle;
  int progress = 0;
  std::string current_version;
  std::string target_version;
  int estimated_restart_seconds = 0;
  bool silent_capable = false;
  bool requires_local_auth = false;
  bool should_exit_for_update = false;
  std::string error_code;
  std::string reason;
};

struct RemoteUpdateRequest {
  bool check_only = false;
  UpdateMirror mirror = UpdateMirror::Auto;
  std::optional<UpdateMirror> preferred_mirror = std::nullopt;
  HttpProxyRoute proxy = {};
  bool auto_launch_auth_install = true;
};

using RemoteUpdateCallback = std::function<void(const RemoteUpdateSnapshot&)>;

struct OfficialManifestCheck {
  enum class Status { UpToDate, UpdateAvailable, Failed, CertificateError };
  Status status = Status::Failed;
  std::string latest_version;
  std::string envelope;
  std::optional<Artifact> artifact;
  std::optional<UpdateMirror> effective_mirror;
  std::string error_code;
  std::string error_message;
};

std::string_view RemoteUpdateStateToString(RemoteUpdateState state) noexcept;
std::string CurrentUpdateVersion();
RemoteUpdateCapability QueryRemoteUpdateCapabilityForBuild(bool portable_build);

inline RemoteUpdateCapability QueryRemoteUpdateCapability() {
#if defined(CROSSDESK_PORTABLE) && CROSSDESK_PORTABLE
  return QueryRemoteUpdateCapabilityForBuild(true);
#else
  return QueryRemoteUpdateCapabilityForBuild(false);
#endif
}

OfficialManifestCheck ParseOfficialManifestAndVerify(
    const std::string& manifest_body,
    const std::string& public_key,
    const std::string& platform,
    const std::string& current_version);

OfficialManifestCheck FetchOfficialSignedUpdate(
    const std::string& platform,
    const std::string& current_version,
    const HttpProxyRoute& proxy = {},
    UpdateMirror mirror = UpdateMirror::Auto,
    std::optional<UpdateMirror> preferred_mirror = std::nullopt,
    const std::atomic<bool>* cancel = nullptr);
}  // namespace crossdesk::updater

#endif
