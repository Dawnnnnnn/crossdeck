/*
 * @Author: DI JUNKUN
 * @Date: 2026-09-28
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _APP_VERSION_H_
#define _APP_VERSION_H_

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace crossdesk {

struct VersionInfo {
  std::string version;
  std::string release_name;
  std::string release_notes;
  std::string release_date;
  int patch = -1;
  // Filled by the desktop updater for the installed package variant.
  std::string download_url;
  // Opaque signed desktop artifact envelope; ignored by mobile controllers.
  std::string update_envelope;
};

struct PlatformUpdateArtifact {
  std::string platform;
  std::string version;
  std::string filename;
  std::string url;
  std::string sha256;
  uint64_t size = 0;
};

// Returns the compile-time Ed25519 update public key (64 lowercase hex chars),
// or empty when built without CROSSDESK_UPDATE_PUBLIC_KEY.
std::string_view UpdateVerificationPublicKey() noexcept;

// Pure RFC 8032 Ed25519 signature verification over exact UTF-8/raw message
// bytes using a 64-hex public key and 128-hex signature.
bool VerifyEd25519SignatureHex(std::string_view message,
                               std::string_view signature_hex,
                               std::string_view public_key_hex);

// Verify a signed update envelope ({"payload": "...", "signature": "<128 hex>"})
// matching the update-channel/version.json schema (schema == 1).
// Never reserializes payload before verifying the signature.
std::optional<PlatformUpdateArtifact> VerifyPlatformUpdateEnvelope(
    std::string_view envelope_json,
    std::string_view public_key_hex,
    std::string_view expected_platform);

// Shared release parsing and comparison for desktop and mobile controllers.
std::optional<VersionInfo> ParseVersionInfoJSON(std::string_view json);
bool IsValidAppVersion(const std::string& version);

bool IsNewerVersion(const std::string& current, const std::string& latest);

// Pass latest_patch < 0 when patch metadata is unavailable.
bool IsNewerVersionWithMetadata(const std::string& current,
                                const std::string& latest,
                                const std::string& latest_date,
                                int latest_patch);

// Returns the latest release label when the peer is older. Missing or invalid
// peer versions are treated as legacy; the latest release must still be valid.
std::optional<std::string> AvailableAppUpdate(const std::string& current,
                                             const VersionInfo& latest);

// Local mobile updates use downloads[platform], never the desktop release at
// the root. nullopt means invalid/unavailable/unverified metadata; an empty
// string means up to date, otherwise the result is the newer release's display
// version. When public_key_hex (or compile-time CROSSDESK_UPDATE_PUBLIC_KEY) is
// non-empty, mandatory Ed25519 envelope verification is enforced on
// downloads[platform]["update"] and matched against outer platform metadata.
std::optional<std::string> CheckPlatformAppUpdate(const std::string& current,
                                                 std::string_view json,
                                                 const std::string& platform);

std::optional<std::string> CheckPlatformAppUpdate(
    const std::string& current,
    std::string_view json,
    const std::string& platform,
    std::string_view public_key_hex);

}  // namespace crossdesk

#endif
