/*
 * @Author: DI JUNKUN
 * @Date: 2025-11-11
 * Copyright (c) 2025 by DI JUNKUN, All Rights Reserved.
 */

#include "version_checker.h"

#include <bounded_json.h>
#include <nlohmann/json.hpp>

#include "linux_update_download.h"
#include "network/https_request.h"
#include "rd_log.h"
#ifndef __OHOS__
#include <openssl/evp.h>

#include "updater/update_core.h"
#include "updater/update_platform.h"
#endif

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace crossdesk {

namespace {

using namespace std::chrono_literals;

struct ManifestTransfer {
  CURL* handle = nullptr;
  updater::UpdateMirror active_mirror = updater::UpdateMirror::Direct;
  std::string body;
};

bool AllowedEffectiveManifestUrl(CURL* handle, updater::UpdateMirror active_mirror) {
  char* raw = nullptr;
  if (!handle || curl_easy_getinfo(handle, CURLINFO_EFFECTIVE_URL, &raw) != CURLE_OK || !raw) {
    return false;
  }
  return updater::IsAllowedManifestUrlForMirror(raw, active_mirror);
}

std::string ResolveActiveHost(CURL* handle, updater::UpdateMirror active_mirror) {
  char* raw = nullptr;
  if (handle && curl_easy_getinfo(handle, CURLINFO_EFFECTIVE_URL, &raw) == CURLE_OK && raw) {
    auto extracted = updater::ExtractEffectiveHost(raw);
    if (!extracted.empty()) return extracted;
  }
  return std::string(updater::ManifestHostForMirror(active_mirror));
}

size_t CheckManifestHeader(char* data, size_t size, size_t count, void* context) {
  auto& transfer = *static_cast<ManifestTransfer*>(context);
  const size_t length = size * count;
  constexpr std::string_view location_name = "Location:";
  if (length >= location_name.size() &&
      curl_strnequal(data, location_name.data(), location_name.size())) {
    long status = 0;
    curl_easy_getinfo(transfer.handle, CURLINFO_RESPONSE_CODE, &status);
    if (status >= 300 && status < 400) {
      std::string_view value(data + location_name.size(), length - location_name.size());
      const auto start = value.find_first_not_of(" \t");
      const auto end = value.find_last_not_of(" \t\r\n");
      if (start == value.npos || end == value.npos ||
          !updater::IsAllowedManifestRedirectForMirror(value.substr(start, end - start + 1),
                                                       transfer.active_mirror)) {
        return 0;
      }
    }
  }
  return length;
}

size_t AppendManifest(char* data, size_t size, size_t count, void* context) {
  auto& transfer = *static_cast<ManifestTransfer*>(context);
  constexpr size_t kMaxManifestBytes = 1024 * 1024;
  if (size != 1 || count > kMaxManifestBytes - transfer.body.size() ||
      !AllowedEffectiveManifestUrl(transfer.handle, transfer.active_mirror))
    return 0;
  try {
    transfer.body.append(data, count);
    return count;
  } catch (...) {
    return 0;
  }
}

bool CanRetryVersionRequest(CURLcode code, long status) {
  if (code == CURLE_HTTP_RETURNED_ERROR) {
    return status == 408 || status == 500 || status == 502 ||
           status == 503 || status == 504;
  }
  return code == CURLE_COULDNT_RESOLVE_HOST || code == CURLE_COULDNT_RESOLVE_PROXY ||
         code == CURLE_COULDNT_CONNECT || code == CURLE_OPERATION_TIMEDOUT ||
         code == CURLE_SSL_CONNECT_ERROR || code == CURLE_SEND_ERROR ||
         code == CURLE_RECV_ERROR || code == CURLE_GOT_NOTHING ||
         code == CURLE_PARTIAL_FILE || code == CURLE_HTTP2 ||
         code == CURLE_HTTP2_STREAM;
}

void LogRequestFailure(CURL* request, updater::UpdateMirror mirror, int attempt, CURLcode code,
                       long status, size_t received) {
  long connect_status = 0;
  curl_easy_getinfo(request, CURLINFO_HTTP_CONNECTCODE, &connect_status);
  // Elapsed times from the start of the request. A stalled TLS handshake
  // and a stalled body both return CURLE_OPERATION_TIMEDOUT.
  auto elapsed_ms = [request](CURLINFO milestone) {
    curl_off_t us = 0;
    curl_easy_getinfo(request, milestone, &us);
    return us / 1000;
  };
  LOG_WARN("Failed to fetch version.json: mirror={}, attempt={}, curl={} ({}), CONNECT={}, "
           "HTTP={}, bytes={}, tcp_ms={}, tls_ms={}, total_ms={}",
           updater::UpdateMirrorToKey(mirror), attempt, static_cast<int>(code),
           curl_easy_strerror(code), connect_status, status, received,
           elapsed_ms(CURLINFO_CONNECT_TIME_T), elapsed_ms(CURLINFO_APPCONNECT_TIME_T),
           elapsed_ms(CURLINFO_TOTAL_TIME_T));
}

#if defined(__linux__) && !defined(__OHOS__)
bool PathExists(const std::string& path) {
  if (path.empty()) {
    return false;
  }

  std::error_code ec;
  return std::filesystem::exists(path, ec);
}

std::string GetEnvPathIfExists(const char* key) {
  const char* value = std::getenv(key);
  if (!value) {
    return "";
  }

  const std::string path = value;
  return PathExists(path) ? path : "";
}

std::string FindFirstExistingPath(
    const std::vector<std::string>& candidates) {
  for (const auto& candidate : candidates) {
    if (PathExists(candidate)) {
      return candidate;
    }
  }
  return "";
}

bool ConfigureLinuxCaCerts(CURL* request) {
  const std::string ca_file = [&]() {
    const std::string env_path = GetEnvPathIfExists("SSL_CERT_FILE");
    if (!env_path.empty()) {
      return env_path;
    }

    return FindFirstExistingPath({
        "/etc/ssl/certs/ca-certificates.crt",
        "/etc/pki/tls/certs/ca-bundle.crt",
        "/etc/ssl/cert.pem",
        "/etc/pki/ca-trust/extracted/pem/tls-ca-bundle.pem",
    });
  }();

  const std::string ca_dir = [&]() {
    const std::string env_path = GetEnvPathIfExists("SSL_CERT_DIR");
    if (!env_path.empty()) {
      return env_path;
    }

    return FindFirstExistingPath({
        "/etc/ssl/certs",
        "/etc/pki/tls/certs",
        "/etc/openssl/certs",
    });
  }();

  return (ca_file.empty() ||
          curl_easy_setopt(request, CURLOPT_CAINFO, ca_file.c_str()) == CURLE_OK) &&
         (ca_dir.empty() ||
          curl_easy_setopt(request, CURLOPT_CAPATH, ca_dir.c_str()) == CURLE_OK);
}
#endif

#if !defined(__OHOS__) && defined(CROSSDESK_PORTABLE) && CROSSDESK_PORTABLE
bool DecodeLowerHex(const std::string& value, std::vector<unsigned char>& out,
                    std::size_t expected_bytes) {
  if (value.size() != expected_bytes * 2) return false;
  out.resize(expected_bytes);
  auto hex_nibble = [](char c) -> int {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
  };
  for (std::size_t i = 0; i < expected_bytes; ++i) {
    const int hi = hex_nibble(value[2 * i]);
    const int lo = hex_nibble(value[2 * i + 1]);
    if (hi < 0 || lo < 0) return false;
    out[i] = static_cast<unsigned char>((hi << 4) | lo);
  }
  return true;
}

bool VerifyPortableSignedEnvelope(const std::string& envelope,
                                  const std::string& public_key,
                                  const std::string& platform,
                                  const std::string& expected_version,
                                  const std::string& expected_download_url) {
  if (envelope.empty() || envelope.size() > 65536 || !WithinJsonDepth(envelope)) {
    return false;
  }
  try {
    const auto wrapper = nlohmann::json::parse(envelope);
    if (!wrapper.is_object()) return false;
    const auto payload = wrapper.at("payload").get<std::string>();
    if (payload.empty() || payload.size() > 65536 || !WithinJsonDepth(payload)) {
      return false;
    }
    std::vector<unsigned char> signature;
    std::vector<unsigned char> key_bytes;
    if (!DecodeLowerHex(wrapper.at("signature").get<std::string>(), signature, 64) ||
        !DecodeLowerHex(public_key, key_bytes, 32)) {
      return false;
    }
    std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> key(
        EVP_PKEY_new_raw_public_key(EVP_PKEY_ED25519, nullptr, key_bytes.data(),
                                    key_bytes.size()),
        EVP_PKEY_free);
    std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> ctx(
        EVP_MD_CTX_new(), EVP_MD_CTX_free);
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
    std::vector<unsigned char> sha256_bytes;
    if (signed_platform != platform || signed_version != expected_version ||
        signed_url != expected_download_url || signed_size == 0 ||
        signed_size > updater::kMaxPackageSize ||
        signed_url != updater::ExpectedDownloadUrl(signed_version, signed_filename) ||
        !DecodeLowerHex(signed_sha256, sha256_bytes, 32)) {
      return false;
    }
    return true;
  } catch (const std::exception&) {
    return false;
  }
}
#endif

UpdateCheckResult ParseManifest(const std::string& body,
                                updater::UpdateMirror active_mirror) {
  (void)active_mirror;
  try {
    if (!WithinJsonDepth(body)) {
      LOG_WARN("version.json exceeds maximum JSON nesting depth");
      return UpdateCheckError::Failed;
    }
    const auto manifest = nlohmann::json::parse(body);
    auto info = ParseVersionInfo(manifest);
    if (info) {
#if defined(__OHOS__)
      // A Linux package cannot be installed by Harmony's package manager.
      // Until the manifest has a Harmony artifact, use the release website.
      info->download_url = kUpdateReleasesPageUrl;
#elif defined(__linux__)
      std::string architecture;
#if defined(__x86_64__)
      architecture = "amd64";
#elif defined(__aarch64__)
      architecture = "arm64";
#endif
      std::error_code error;
      const auto executable = std::filesystem::read_symlink("/proc/self/exe", error);
      info->download_url = LinuxUpdateDownloadUrl(
          manifest, *info, architecture,
          error ? std::filesystem::path{} : executable.parent_path());
#endif
#ifndef __OHOS__
      const auto platform = updater::PlatformKey(updater::ExecutablePath(),
#if defined(CROSSDESK_PORTABLE) && CROSSDESK_PORTABLE
                                                 true
#else
                                                 false
#endif
      );
      const std::string manifest_json = manifest.dump();
      const std::string resolved_download_url =
          updater::DownloadUrl(manifest_json, platform, info->version);
#if !defined(__linux__)
      info->download_url = resolved_download_url;
#endif
      if (resolved_download_url != updater::kReleasesPageUrl) {
        info->update_envelope = updater::SignedDownload(manifest_json, platform);
      }
#if defined(CROSSDESK_PORTABLE) && CROSSDESK_PORTABLE
      const std::string public_key = updater::PublicKey();
      if (!public_key.empty()) {
        if (resolved_download_url == updater::kReleasesPageUrl ||
            !VerifyPortableSignedEnvelope(info->update_envelope, public_key,
                                          platform, info->version,
                                          resolved_download_url)) {
          LOG_WARN("Portable update manifest failed Ed25519 signature verification "
                   "(mirror={}, platform={})",
                   updater::UpdateMirrorToKey(active_mirror), platform);
          return UpdateCheckError::Failed;
        }
      } else if (active_mirror != updater::UpdateMirror::Direct) {
        LOG_WARN("Rejecting unsigned portable manifest from mirror={} without embedded public key",
                 updater::UpdateMirrorToKey(active_mirror));
        return UpdateCheckError::Failed;
      }
#endif
#endif
      LOG_INFO("Fetched version.json: latest_version={}, releaseDate={}, patch={}",
               info->version, info->release_date, info->patch);
      return std::move(*info);
    }
    LOG_WARN("version.json does not contain a valid version");
  } catch (const std::exception& e) {
    LOG_WARN("Failed to parse version.json: {}", e.what());
  }
  return UpdateCheckError::Failed;
}

}  // namespace

bool IsAllowedManifestUrl(std::string_view url) {
  return updater::IsAllowedManifestUrlForMirror(url, updater::UpdateMirror::Direct);
}

bool IsAllowedManifestRedirectLocation(std::string_view location) {
  return updater::IsAllowedManifestRedirectForMirror(location, updater::UpdateMirror::Direct);
}

UpdateCheckOutcome CheckUpdateWithDetails(const HttpProxyRoute& proxy,
                                          updater::UpdateMirror mirror) {
  const auto configured_mirror = updater::NormalizeUpdateMirror(mirror);
  UpdateCheckOutcome outcome;
  outcome.failed_host = std::string(updater::ManifestHostForMirror(configured_mirror));
  if (!proxy.valid || !InitializeCurl()) return outcome;

  using Clock = std::chrono::steady_clock;
  const bool auto_mode = (configured_mirror == updater::UpdateMirror::Auto);
  const auto candidates = updater::BuildMirrorAttemptOrder(configured_mirror);
  bool saw_certificate_error = false;
  std::string certificate_failed_host;
  std::string last_failed_host;

  for (const auto candidate : candidates) {
    const std::string url = updater::RewriteManifestUrl(kUpdateManifestUrl, candidate);
    if (url.empty()) continue;
    const std::string candidate_host(updater::ManifestHostForMirror(candidate));
    const int max_attempts = auto_mode ? 1 : 2;
    const auto deadline = Clock::now() + (auto_mode ? 5s : 15s);

    for (int attempt = 1; attempt <= max_attempts; ++attempt) {
      const auto remaining =
          attempt == 1
              ? (auto_mode ? 5s : 8s)
              : std::chrono::duration_cast<std::chrono::seconds>(deadline - Clock::now());
      if (remaining < 1s) break;
      const auto timeout = auto_mode ? 5s : (attempt == 1 ? 8s : remaining);
      const long timeout_s = static_cast<long>(timeout.count());
      // Discard any incomplete body before retrying on a new connection.
      auto request = MakeHttpsRequest(proxy, url, true, timeout_s);
      auto* c = request.get();
      ManifestTransfer transfer{c, candidate, {}};
      if (!c || curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, std::min(timeout_s, 10L)) != CURLE_OK ||
          curl_easy_setopt(c, CURLOPT_HEADERFUNCTION, CheckManifestHeader) != CURLE_OK ||
          curl_easy_setopt(c, CURLOPT_HEADERDATA, &transfer) != CURLE_OK ||
          curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, AppendManifest) != CURLE_OK ||
          curl_easy_setopt(c, CURLOPT_WRITEDATA, &transfer) != CURLE_OK) {
        LOG_WARN("Cannot configure version.json request for mirror={}",
                 updater::UpdateMirrorToKey(candidate));
        last_failed_host = candidate_host;
        break;
      }
#if defined(__linux__) && !defined(__OHOS__)
      if (!ConfigureLinuxCaCerts(c)) {
        outcome.result = UpdateCheckError::CertificateVerification;
        outcome.failed_host = candidate_host;
        return outcome;
      }
#endif

      const auto code = curl_easy_perform(c);
      long status = 0;
      curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &status);
      const std::string active_host = ResolveActiveHost(c, candidate);
      if (code == CURLE_OK && status == 200 && AllowedEffectiveManifestUrl(c, candidate)) {
        auto parsed = ParseManifest(transfer.body, candidate);
        if (std::holds_alternative<VersionInfo>(parsed)) {
          outcome.result = std::move(parsed);
          outcome.effective_mirror = candidate;
          outcome.failed_host.clear();
          return outcome;
        }
        last_failed_host = active_host;
        break;
      }

      LogRequestFailure(c, candidate, attempt, code, status, transfer.body.size());
      last_failed_host = active_host;
      if (code == CURLE_PEER_FAILED_VERIFICATION || code == CURLE_SSL_CACERT_BADFILE) {
        saw_certificate_error = true;
        if (certificate_failed_host.empty()) certificate_failed_host = active_host;
        if (!auto_mode) {
          outcome.result = UpdateCheckError::CertificateVerification;
          outcome.failed_host = active_host;
          return outcome;
        }
        break;
      }
      if (auto_mode) break;
      curl_off_t retry_after = 0;
      curl_easy_getinfo(c, CURLINFO_RETRY_AFTER, &retry_after);
      if (attempt == max_attempts || retry_after > 0 || !CanRetryVersionRequest(code, status)) {
        break;
      }
      std::this_thread::sleep_for(250ms);
    }
  }

  if (saw_certificate_error) {
    outcome.result = UpdateCheckError::CertificateVerification;
    outcome.failed_host =
        certificate_failed_host.empty() ? last_failed_host : certificate_failed_host;
  } else {
    outcome.result = UpdateCheckError::Failed;
    outcome.failed_host =
        last_failed_host.empty() ? std::string(updater::ManifestHostForMirror(configured_mirror))
                                 : last_failed_host;
  }
  return outcome;
}

UpdateCheckResult CheckUpdateViaProxy(const HttpProxyRoute& proxy, updater::UpdateMirror mirror,
                                      UpdateCheckDiagnostics* diagnostics) {
  auto outcome = CheckUpdateWithDetails(proxy, mirror);
  if (diagnostics) {
    diagnostics->requested_mirror = updater::NormalizeUpdateMirror(mirror);
    diagnostics->effective_mirror = outcome.effective_mirror;
    diagnostics->failed_host = outcome.failed_host;
  }
  return std::move(outcome.result);
}

UpdateCheckResult CheckUpdate() {
  return CheckUpdateViaProxy({}, updater::UpdateMirror::Auto, nullptr);
}

}  // namespace crossdesk
