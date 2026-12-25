#include "updater/update_core.h"
#include "updater/update_delta.h"

#include <app_version.h>
#include <bounded_json.h>
#include <nlohmann/json.hpp>
#include <openssl/evp.h>
#include <openssl/rand.h>

#include <array>
#include <fstream>
#include <memory>
#include <stdexcept>
#include <vector>

#ifndef CROSSDESK_UPDATE_PUBLIC_KEY
#define CROSSDESK_UPDATE_PUBLIC_KEY ""
#endif
#ifndef CROSSDESK_VERSION
#define CROSSDESK_VERSION "0.0.0"
#endif

namespace crossdesk::updater {
namespace {
std::string Hex(const unsigned char* data, std::size_t length) {
  constexpr char digits[] = "0123456789abcdef";
  std::string result;
  for (std::size_t i = 0; i < length; ++i) {
    result += digits[data[i] >> 4];
    result += digits[data[i] & 15];
  }
  return result;
}

std::vector<unsigned char> Unhex(const std::string& value, std::size_t size) {
  if (value.size() != size * 2) throw std::runtime_error("Invalid signature/key size");
  std::vector<unsigned char> result(size);
  auto digit = [](char c) -> int {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    throw std::runtime_error("Expected lowercase hexadecimal");
  };
  for (std::size_t i = 0; i < size; ++i)
    result[i] = static_cast<unsigned char>(digit(value[2 * i]) * 16 + digit(value[2 * i + 1]));
  return result;
}

std::string ExpectedFilename(const std::string& platform, const std::string& version) {
  if (version.empty() || version.find_first_not_of("0123456789.-") != std::string::npos)
    throw std::runtime_error("Invalid release filename version");
  if (platform == "windows-x64") return "crossdeck-win-x64-v" + version + ".exe";
  if (platform == "windows-x86") return "crossdeck-win-x86-v" + version + ".exe";
  if (platform == "windows-x64-portable")
    return "crossdeck-win-x64-portable-v" + version + ".zip";
  if (platform == "windows-x86-portable")
    return "crossdeck-win-x86-portable-v" + version + ".zip";
  if (platform == "macos-x64" || platform == "macos-arm64")
    return "crossdeck-" + platform + "-v" + version + ".pkg";
  for (const std::string arch : {"amd64", "arm64"}) {
    if (platform == "linux-" + arch)
      return "crossdeck-linux-" + arch + "-v" + version + ".deb";
    if (platform == "linux-" + arch + "-virtual-desktop-xfce")
      return "crossdeck-virtual-desktop-xfce-linux-" + arch + "-v" + version + ".deb";
  }
  throw std::runtime_error("Unsupported update platform");
}
}  // namespace

std::string PublicKey() { return CROSSDESK_UPDATE_PUBLIC_KEY; }
std::string BuildVersion() { return CROSSDESK_VERSION; }
std::string PathUtf8(const fs::path& path) { return path.u8string(); }

std::string ExpectedDeltaFilename(const std::string& platform,
                                  const std::string& from_version,
                                  const std::string& to_version) {
  auto valid_ver = [](const std::string& v) {
    return !v.empty() && v.find_first_not_of("0123456789.-") == std::string::npos;
  };
  if (!valid_ver(from_version) || !valid_ver(to_version)) {
    throw std::runtime_error("Invalid delta filename version");
  }
  if (platform == "windows-x64" || platform == "windows-x86" ||
      platform == "macos-x64" || platform == "macos-arm64" ||
      platform == "linux-amd64" || platform == "linux-arm64" ||
      platform == "linux-amd64-virtual-desktop-xfce" ||
      platform == "linux-arm64-virtual-desktop-xfce") {
    return "crossdeck-" + platform + "-v" + from_version + "-to-v" + to_version + ".cddelta";
  }
  throw std::runtime_error("Unsupported delta update platform");
}

std::string ExpectedDownloadUrl(const std::string& version, const std::string& filename) {
  if (version.empty() || version.find_first_not_of("0123456789.-") != std::string::npos ||
      filename.empty() || filename.find('/') != std::string::npos ||
      filename.find('\\') != std::string::npos || filename.find("..") != std::string::npos)
    throw std::runtime_error("Invalid release download coordinates");
  return std::string(kDownloadOrigin) + "/v" + version + "/" + filename;
}

Artifact VerifyEnvelope(const std::string& envelope, const std::string& public_key,
                        const std::string& platform, const std::string& current_version) {
  if (envelope.size() > 65536 || !WithinJsonDepth(envelope))
    throw std::runtime_error("Update envelope is too large or deeply nested");
  const auto wrapper = nlohmann::json::parse(envelope);
  const auto payload = wrapper.at("payload").get<std::string>();
  if (payload.size() > 65536 || !WithinJsonDepth(payload))
    throw std::runtime_error("Update payload is too large or deeply nested");
  const auto signature = Unhex(wrapper.at("signature").get<std::string>(), 64);
  const auto key_bytes = Unhex(public_key, 32);
  std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> key(
      EVP_PKEY_new_raw_public_key(EVP_PKEY_ED25519, nullptr, key_bytes.data(), key_bytes.size()),
      EVP_PKEY_free);
  std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> context(EVP_MD_CTX_new(), EVP_MD_CTX_free);
  if (!key || !context || EVP_DigestVerifyInit(context.get(), nullptr, nullptr, nullptr, key.get()) != 1 ||
      EVP_DigestVerify(context.get(), signature.data(), signature.size(),
          reinterpret_cast<const unsigned char*>(payload.data()), payload.size()) != 1)
    throw std::runtime_error("Update signature verification failed");
  const auto value = nlohmann::json::parse(payload);
  if (value.at("schema") != 1) throw std::runtime_error("Unsupported update schema");
  Artifact artifact;
  artifact.platform = value.at("platform").get<std::string>();
  artifact.version = value.at("version").get<std::string>();
  artifact.filename = value.at("filename").get<std::string>();
  artifact.url = value.at("url").get<std::string>();
  artifact.sha256 = value.at("sha256").get<std::string>();
  if (!value.at("size").is_number_unsigned()) throw std::runtime_error("Invalid package size");
  artifact.size = value.at("size").get<std::uint64_t>();
  if (artifact.platform != platform || platform.find("portable") != std::string::npos ||
      !IsValidAppVersion(current_version) || !IsValidAppVersion(artifact.version) ||
      !IsNewerVersion(current_version, artifact.version))
    throw std::runtime_error("Update platform/version does not match this installation");
  if (!artifact.size || artifact.size > kMaxPackageSize ||
      artifact.filename != ExpectedFilename(platform, artifact.version) ||
      artifact.url != ExpectedDownloadUrl(artifact.version, artifact.filename))
    throw std::runtime_error("Invalid update package metadata");
  Unhex(artifact.sha256, 32);

  // Parse optional signed delta metadata (backward-compatible: missing or
  // non-matching delta metadata is safely ignored so full download still works).
  auto try_parse_delta = [&](const nlohmann::json& entry) -> std::optional<DeltaArtifact> {
    if (!entry.is_object()) return std::nullopt;
    try {
      std::string from_ver = entry.at("from_version").get<std::string>();
      if (!from_ver.empty() && (from_ver.front() == 'v' || from_ver.front() == 'V')) {
        from_ver.erase(0, 1);
      }
      std::string cur_ver = current_version;
      if (!cur_ver.empty() && (cur_ver.front() == 'v' || cur_ver.front() == 'V')) {
        cur_ver.erase(0, 1);
      }
      if (!IsValidAppVersion(from_ver) || from_ver != cur_ver) return std::nullopt;
      if (!entry.at("size").is_number_unsigned()) return std::nullopt;
      DeltaArtifact delta;
      delta.from_version = from_ver;
      delta.filename = entry.at("filename").get<std::string>();
      delta.url = entry.at("url").get<std::string>();
      delta.base_sha256 = entry.at("base_sha256").get<std::string>();
      delta.patch_sha256 = entry.at("patch_sha256").get<std::string>();
      delta.patch_size = entry.at("size").get<std::uint64_t>();
      if (delta.patch_size == 0 || delta.patch_size > kMaxPackageSize ||
          delta.patch_size >= artifact.size) {
        return std::nullopt;
      }
      if (delta.filename != ExpectedDeltaFilename(platform, from_ver, artifact.version) ||
          delta.url != ExpectedDownloadUrl(artifact.version, delta.filename)) {
        return std::nullopt;
      }
      Unhex(delta.base_sha256, 32);
      Unhex(delta.patch_sha256, 32);
      return delta;
    } catch (const std::exception&) {
      return std::nullopt;
    }
  };
  if (auto delta_it = value.find("delta"); delta_it != value.end() && delta_it->is_object()) {
    artifact.delta = try_parse_delta(*delta_it);
  }
  if (!artifact.delta) {
    if (auto deltas_it = value.find("deltas"); deltas_it != value.end() && deltas_it->is_array()) {
      for (const auto& entry : *deltas_it) {
        if (auto parsed = try_parse_delta(entry)) {
          artifact.delta = std::move(parsed);
          break;
        }
      }
    }
  }
  return artifact;
}

bool VerifyPortableEnvelope(const std::string& envelope, const std::string& public_key,
                            const std::string& platform, const std::string& expected_version,
                            const std::string& expected_download_url) {
  if (envelope.empty() || envelope.size() > 65536 || !WithinJsonDepth(envelope) ||
      platform.find("portable") == std::string::npos) {
    return false;
  }
  try {
    const auto wrapper = nlohmann::json::parse(envelope);
    if (!wrapper.is_object()) return false;
    const auto payload = wrapper.at("payload").get<std::string>();
    if (payload.empty() || payload.size() > 65536 || !WithinJsonDepth(payload)) {
      return false;
    }
    const auto signature = Unhex(wrapper.at("signature").get<std::string>(), 64);
    const auto key_bytes = Unhex(public_key, 32);
    std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> key(
        EVP_PKEY_new_raw_public_key(EVP_PKEY_ED25519, nullptr, key_bytes.data(), key_bytes.size()),
        EVP_PKEY_free);
    std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> ctx(EVP_MD_CTX_new(), EVP_MD_CTX_free);
    if (!key || !ctx ||
        EVP_DigestVerifyInit(ctx.get(), nullptr, nullptr, nullptr, key.get()) != 1 ||
        EVP_DigestVerify(ctx.get(), signature.data(), signature.size(),
                         reinterpret_cast<const unsigned char*>(payload.data()),
                         payload.size()) != 1) {
      return false;
    }
    const auto value = nlohmann::json::parse(payload);
    if (!value.is_object() || value.at("schema") != 1) return false;
    const auto signed_platform = value.at("platform").get<std::string>();
    const auto signed_version = value.at("version").get<std::string>();
    const auto signed_filename = value.at("filename").get<std::string>();
    const auto signed_url = value.at("url").get<std::string>();
    const auto signed_sha256 = value.at("sha256").get<std::string>();
    if (!value.at("size").is_number_unsigned()) return false;
    const auto signed_size = value.at("size").get<std::uint64_t>();
    if (signed_platform != platform || signed_version != expected_version ||
        signed_url != expected_download_url || signed_size == 0 ||
        signed_size > kMaxPackageSize ||
        signed_filename != ExpectedFilename(platform, signed_version) ||
        signed_url != ExpectedDownloadUrl(signed_version, signed_filename)) {
      return false;
    }
    Unhex(signed_sha256, 32);
    return true;
  } catch (const std::exception&) {
    return false;
  }
}

std::string PlatformKey(const fs::path& executable, bool portable) {
#if defined(_WIN32) && (defined(_M_X64) || defined(__x86_64__))
  (void)executable;
  return portable ? "windows-x64-portable" : "windows-x64";
#elif defined(_WIN32) && (defined(_M_IX86) || defined(__i386__))
  (void)executable;
  return portable ? "windows-x86-portable" : "windows-x86";
#elif defined(__APPLE__)
  (void)executable; (void)portable;
#if defined(__aarch64__) || defined(__arm64__)
  return "macos-arm64";
#else
  return "macos-x64";
#endif
#elif defined(__linux__) && !defined(__OHOS__)
  (void)portable;
#if defined(__aarch64__)
  std::string key = "linux-arm64";
#elif defined(__x86_64__)
  std::string key = "linux-amd64";
#else
  return {};
#endif
  std::ifstream marker(executable.parent_path() / "package-name");
  std::string package;
  if (!std::getline(marker, package)) return {};
  if (package == "crossdeck-virtual-desktop-xfce") key += "-virtual-desktop-xfce";
  else if (package != "crossdeck") return {};
  return key;
#else
  (void)executable; (void)portable;
  return {};
#endif
}

std::string DownloadUrl(const std::string& manifest, const std::string& platform,
                        const std::string& version) {
  try {
    const auto download = nlohmann::json::parse(manifest).at("downloads").at(platform);
    const auto filename = ExpectedFilename(platform, version);
    const auto url = ExpectedDownloadUrl(version, filename);
    if (download.at("version") == version && download.at("filename") == filename &&
        download.at("url") == url) return url;
  } catch (const std::exception&) {}
  return kReleasesPageUrl;
}

std::string SignedDownload(const std::string& manifest, const std::string& platform) {
  try {
    return nlohmann::json::parse(manifest).at("downloads").at(platform).at("update").dump();
  } catch (const std::exception&) { return {}; }
}

std::string Sha256(const std::string& value) {
  unsigned char digest[EVP_MAX_MD_SIZE];
  unsigned int size = 0;
  if (EVP_Digest(value.data(), value.size(), digest, &size, EVP_sha256(), nullptr) != 1)
    throw std::runtime_error("SHA-256 failed");
  return Hex(digest, size);
}

void VerifyPackage(const fs::path& file, const Artifact& artifact) {
  std::ifstream input(file, std::ios::binary);
  std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> context(EVP_MD_CTX_new(), EVP_MD_CTX_free);
  if (!input || !context || EVP_DigestInit_ex(context.get(), EVP_sha256(), nullptr) != 1)
    throw std::runtime_error("Cannot read update package");
  std::array<char, 65536> buffer{};
  std::uint64_t total = 0;
  while (input.read(buffer.data(), buffer.size()) || input.gcount()) {
    const auto size = static_cast<std::size_t>(input.gcount());
    total += size;
    if (total > artifact.size || EVP_DigestUpdate(context.get(), buffer.data(), size) != 1)
      throw std::runtime_error("Update package size/hash failed");
  }
  unsigned char digest[EVP_MAX_MD_SIZE];
  unsigned int size = 0;
  if (!input.eof() || total != artifact.size ||
      EVP_DigestFinal_ex(context.get(), digest, &size) != 1 || Hex(digest, size) != artifact.sha256)
    throw std::runtime_error("Update package verification failed");
}

void CopyPackage(const fs::path& source, const fs::path& destination, const Artifact& artifact) {
  std::ifstream input(source, std::ios::binary);
  std::ofstream output(destination, std::ios::binary | std::ios::trunc);
  if (!input || !output) throw std::runtime_error("Cannot stage installation package");
  std::array<char, 65536> buffer{};
  std::uint64_t copied = 0;
  while (input.read(buffer.data(), buffer.size()) || input.gcount()) {
    const auto length = static_cast<std::uint64_t>(input.gcount());
    if (length > artifact.size - copied) throw std::runtime_error("Installation package is too large");
    output.write(buffer.data(), input.gcount());
    if (!output) throw std::runtime_error("Cannot write installation package");
    copied += length;
  }
  output.close();
  if (!input.eof() || !output || copied != artifact.size)
    throw std::runtime_error("Installation package is incomplete");
  VerifyPackage(destination, artifact);
}

bool TryApplyDeltaPatch(const Artifact& artifact, const fs::path& base_package,
                        const fs::path& patch_file, const fs::path& destination,
                        std::string* failure_reason) {
  auto fail = [&](std::string msg) {
    if (failure_reason) *failure_reason = std::move(msg);
    return false;
  };
  if (!artifact.delta) return fail("no signed delta metadata");
  std::error_code exists_ec;
  if (base_package.empty() || !fs::exists(base_package, exists_ec) || exists_ec) {
    return fail("local base package unavailable");
  }
  delta::DeltaSpec spec;
  spec.base_sha256 = artifact.delta->base_sha256;
  spec.patch_sha256 = artifact.delta->patch_sha256;
  spec.target_sha256 = artifact.sha256;
  spec.patch_size = artifact.delta->patch_size;
  spec.target_size = artifact.size;

  const auto apply_res = delta::ApplyDeltaPatch(base_package, patch_file, destination, spec);
  if (!apply_res.ok) {
    return fail(apply_res.message.empty() ? "delta patch apply failed" : apply_res.message);
  }
  try {
    VerifyPackage(destination, artifact);
  } catch (const std::exception& e) {
    std::error_code rm_ec;
    fs::remove(destination, rm_ec);
    return fail(e.what());
  }
  if (failure_reason) failure_reason->clear();
  return true;
}

bool ResolvePackageWithDeltaFallback(
    const Artifact& artifact, const fs::path& base_package,
    const fs::path& destination,
    const std::function<void(const Artifact&, const fs::path&)>& downloader,
    std::string* fallback_reason) {
  if (!downloader) throw std::runtime_error("Package downloader is unavailable");

  if (artifact.delta && !base_package.empty()) {
    std::error_code ec;
    if (fs::is_regular_file(base_package, ec) && !ec) {
      // Pre-check base SHA-256 before downloading delta patch so a mismatched
      // base falls back directly to full package download without wasted I/O.
      std::string local_base_sha;
      if (delta::Sha256FileHex(base_package, local_base_sha) &&
          local_base_sha == artifact.delta->base_sha256) {
        Artifact patch_artifact{};
        patch_artifact.platform = artifact.platform;
        patch_artifact.version = artifact.version;
        patch_artifact.filename = artifact.delta->filename;
        patch_artifact.url = artifact.delta->url;
        patch_artifact.sha256 = artifact.delta->patch_sha256;
        patch_artifact.size = artifact.delta->patch_size;

        fs::path delta_partial;
        auto cleanup_patch = [&]() {
          if (delta_partial.empty()) return;
          std::error_code rm_ec;
          fs::remove(delta_partial, rm_ec);
        };
        try {
          delta_partial = destination;
          delta_partial += ".cddelta.partial";
          downloader(patch_artifact, delta_partial);
          VerifyPackage(delta_partial, patch_artifact);
          std::string delta_err;
          if (TryApplyDeltaPatch(artifact, base_package, delta_partial, destination, &delta_err)) {
            cleanup_patch();
            if (fallback_reason) fallback_reason->clear();
            return true;
          }
          if (fallback_reason) *fallback_reason = "delta_apply_failed: " + delta_err;
        } catch (const std::exception& e) {
          if (fallback_reason) *fallback_reason = std::string("delta_download_failed: ") + e.what();
        }
        cleanup_patch();
      } else if (fallback_reason) {
        *fallback_reason = "base_sha256_mismatch";
      }
    } else if (fallback_reason) {
      *fallback_reason = "base_package_missing";
    }
  } else if (fallback_reason) {
    *fallback_reason = artifact.delta ? "base_package_empty" : "delta_unavailable";
  }

  // Seamless full-package fallback with strict verification.
  downloader(artifact, destination);
  VerifyPackage(destination, artifact);
  return false;
}

bool DownloadPackageWithDeltaFallback(
    const Artifact& artifact, const fs::path& base_package,
    const fs::path& destination, std::atomic<int>& progress,
    const std::atomic<bool>& cancel, const HttpProxyRoute& proxy,
    UpdateMirror mirror, std::optional<UpdateMirror> preferred_mirror,
    std::string* fallback_reason) {
  return ResolvePackageWithDeltaFallback(
      artifact, base_package, destination,
      [&](const Artifact& target, const fs::path& out) {
        DownloadPackage(target, out, progress, cancel, proxy, mirror, preferred_mirror);
      },
      fallback_reason);
}

std::string ReadText(const fs::path& file, std::size_t maximum) {
  std::ifstream input(file, std::ios::binary);
  if (!input) throw std::runtime_error("Cannot read update metadata");
  std::string value(maximum + 1, '\0');
  input.read(value.data(), static_cast<std::streamsize>(value.size()));
  value.resize(static_cast<std::size_t>(input.gcount()));
  if (value.size() > maximum || input.bad()) throw std::runtime_error("Invalid update metadata size");
  return value;
}

void WriteText(const fs::path& file, const std::string& text) {
  std::ofstream output(file, std::ios::binary | std::ios::trunc);
  output << text;
  output.close();
  if (!output) throw std::runtime_error("Cannot write update state");
}

std::string RandomId() {
  unsigned char bytes[16];
  if (RAND_bytes(bytes, sizeof(bytes)) != 1) throw std::runtime_error("Cannot generate update ID");
  return Hex(bytes, sizeof(bytes));
}

void ExecuteInstall(const InstallActions& actions) {
  actions.verify();
  actions.wait_for_exit();
  actions.install();
}

std::string_view RemoteUpdateStateToString(RemoteUpdateState state) noexcept {
  switch (state) {
    case RemoteUpdateState::Idle:
      return "idle";
    case RemoteUpdateState::Checking:
      return "checking";
    case RemoteUpdateState::UpToDate:
      return "up_to_date";
    case RemoteUpdateState::Available:
      return "available";
    case RemoteUpdateState::Downloading:
      return "downloading";
    case RemoteUpdateState::Verifying:
      return "verifying";
    case RemoteUpdateState::ReadyForAuth:
      return "ready_for_auth";
    case RemoteUpdateState::Installing:
      return "installing";
    case RemoteUpdateState::Restarting:
      return "restarting";
    case RemoteUpdateState::Failed:
      return "failed";
  }
  return "failed";
}

std::string CurrentUpdateVersion() {
  std::string version = BuildVersion();
  if (!version.empty() && (version.front() == 'v' || version.front() == 'V')) {
    version.erase(0, 1);
  }
  return version;
}

OfficialManifestCheck ParseOfficialManifestAndVerify(
    const std::string& manifest_body,
    const std::string& public_key,
    const std::string& platform,
    const std::string& current_version) {
  OfficialManifestCheck result;
  constexpr std::size_t kMaxManifestBytes = 1024 * 1024;
  if (manifest_body.empty() || manifest_body.size() > kMaxManifestBytes ||
      !WithinJsonDepth(manifest_body)) {
    result.error_code = "manifest_invalid";
    result.error_message = "Update manifest is empty, oversized, or deeply nested";
    return result;
  }
  if (platform.empty() || platform.find("portable") != std::string::npos) {
    result.error_code = "unsupported_platform";
    result.error_message = "Remote update is not supported for this platform variant";
    return result;
  }
  if (public_key.size() != 64) {
    result.error_code = "update_key_unavailable";
    result.error_message = "Official update verification key is unavailable";
    return result;
  }
  if (!IsValidAppVersion(current_version)) {
    result.error_code = "invalid_current_version";
    result.error_message = "Current application version is not comparable";
    return result;
  }

  nlohmann::json manifest;
  try {
    manifest = nlohmann::json::parse(manifest_body);
  } catch (const std::exception& e) {
    result.error_code = "manifest_invalid";
    result.error_message = std::string("Invalid update manifest JSON: ") + e.what();
    return result;
  }
  if (!manifest.is_object()) {
    result.error_code = "manifest_invalid";
    result.error_message = "Update manifest root is not an object";
    return result;
  }

  const auto root_info = ParseVersionInfoJSON(manifest_body);
  if (!root_info || !IsValidAppVersion(root_info->version)) {
    result.error_code = "manifest_invalid";
    result.error_message = "Update manifest does not contain a valid version";
    return result;
  }

  const auto normalize_ver = [](std::string v) {
    if (!v.empty() && (v.front() == 'v' || v.front() == 'V')) v.erase(0, 1);
    return v;
  };

  std::string platform_version;
  std::string platform_url;
  bool has_platform_entry = false;
  if (auto downloads = manifest.find("downloads");
      downloads != manifest.end() && downloads->is_object()) {
    if (auto entry = downloads->find(platform);
        entry != downloads->end() && entry->is_object()) {
      has_platform_entry = true;
      if (auto ver_it = entry->find("version");
          ver_it != entry->end() && ver_it->is_string()) {
        platform_version = normalize_ver(ver_it->get<std::string>());
      }
      if (auto url_it = entry->find("url");
          url_it != entry->end() && url_it->is_string()) {
        platform_url = url_it->get<std::string>();
      }
    }
  }

  const std::string effective_latest =
      !platform_version.empty() && IsValidAppVersion(platform_version)
          ? platform_version
          : AvailableAppUpdate("0.0.0", *root_info).value_or(root_info->version);

  // Strict monotonic version check: equal or older versions never trigger an update.
  if (!IsNewerVersion(current_version, effective_latest)) {
    result.status = OfficialManifestCheck::Status::UpToDate;
    result.latest_version = effective_latest;
    return result;
  }

  if (!has_platform_entry) {
    result.error_code = "platform_artifact_missing";
    result.error_message = "Official manifest does not include an artifact for this platform";
    return result;
  }

  // Reject any non-canonical download URL in the manifest metadata early.
  if (!platform_url.empty() && !IsCanonicalGitHubDownloadUrl(platform_url)) {
    result.error_code = "untrusted_url";
    result.error_message = "Manifest download URL is outside the official release origin";
    return result;
  }

  const std::string envelope = SignedDownload(manifest_body, platform);
  if (envelope.empty()) {
    result.error_code = "signature_missing";
    result.error_message = "Official manifest is missing a signed update envelope";
    return result;
  }

  try {
    const Artifact artifact =
        VerifyEnvelope(envelope, public_key, platform, current_version);
    if (DownloadUrl(manifest_body, platform, artifact.version) != artifact.url) {
      result.error_code = "untrusted_url";
      result.error_message = "Manifest download metadata does not match verified artifact";
      return result;
    }
    result.status = OfficialManifestCheck::Status::UpdateAvailable;
    result.latest_version = artifact.version;
    result.envelope = envelope;
    result.artifact = artifact;
    return result;
  } catch (const std::exception& e) {
    const std::string msg = e.what();
    if (msg.find("signature") != std::string::npos ||
        msg.find("hexadecimal") != std::string::npos ||
        msg.find("key size") != std::string::npos) {
      result.error_code = "signature_invalid";
    } else if (msg.find("platform/version") != std::string::npos) {
      result.error_code = "version_not_newer";
    } else if (msg.find("metadata") != std::string::npos ||
               msg.find("coordinates") != std::string::npos) {
      result.error_code = "untrusted_url";
    } else {
      result.error_code = "verification_failed";
    }
    result.error_message = msg;
    return result;
  }
}
}  // namespace crossdesk::updater
