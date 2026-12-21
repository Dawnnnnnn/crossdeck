/*
 * @Author: DI JUNKUN
 * @Date: 2026-12-21
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _UPDATE_MIRROR_H_
#define _UPDATE_MIRROR_H_

#include <array>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace crossdesk::updater {

inline constexpr std::string_view kOfficialManifestHost = "raw.githubusercontent.com";
inline constexpr std::string_view kOfficialGitHubHost = "github.com";
inline constexpr std::string_view kOfficialManifestUrl =
    "https://raw.githubusercontent.com/Dawnnnnnn/crossdeck/update-channel/version.json";
inline constexpr std::string_view kOfficialManifestOriginPrefix =
    "https://raw.githubusercontent.com/Dawnnnnnn/crossdeck/";
inline constexpr std::string_view kOfficialDownloadOriginPrefix =
    "https://github.com/Dawnnnnnn/crossdeck/releases/download/";

inline constexpr std::array<std::string_view, 4> kOfficialDownloadHosts = {{
    "github.com",
    "objects.githubusercontent.com",
    "release-assets.githubusercontent.com",
    "raw.githubusercontent.com",
}};

// Only built-in modes and verified built-in mirrors are supported.
// Custom mirror URLs are intentionally disallowed.
enum class UpdateMirror : int {
  Auto = 0,
  Direct = 1,
  GhProxyCom = 2,
  GhProxyOrg = 3,
  HkGhProxyOrg = 4,
  GhProxyIcu = 5,
  WgetLa = 6,
};

inline constexpr std::size_t kUpdateMirrorCount = 7;
inline constexpr std::size_t kAutoMirrorCandidateCount = 6;

struct UpdateMirrorSpec {
  UpdateMirror mirror;
  std::string_view key;
  std::string_view host;
  std::string_view prefix;
};

inline constexpr std::array<UpdateMirrorSpec, kUpdateMirrorCount> kUpdateMirrorSpecs = {{
    {UpdateMirror::Auto, "auto", "", ""},
    {UpdateMirror::Direct, "direct", "", ""},
    {UpdateMirror::GhProxyCom, "gh-proxy.com", "gh-proxy.com", "https://gh-proxy.com/"},
    {UpdateMirror::GhProxyOrg, "gh-proxy.org", "gh-proxy.org", "https://gh-proxy.org/"},
    {UpdateMirror::HkGhProxyOrg, "hk.gh-proxy.org", "hk.gh-proxy.org",
     "https://hk.gh-proxy.org/"},
    {UpdateMirror::GhProxyIcu, "ghproxy.icu", "ghproxy.icu", "https://ghproxy.icu/"},
    {UpdateMirror::WgetLa, "wget.la", "wget.la", "https://wget.la/"},
}};

// Auto mode attempts direct GitHub first, then falls back through the built-in
// mirrors in verified priority order across independent operators.
inline constexpr std::array<UpdateMirror, kAutoMirrorCandidateCount> kAutoMirrorFallbackOrder = {{
    UpdateMirror::Direct,
    UpdateMirror::GhProxyCom,
    UpdateMirror::GhProxyOrg,
    UpdateMirror::HkGhProxyOrg,
    UpdateMirror::GhProxyIcu,
    UpdateMirror::WgetLa,
}};

struct DownloadConcurrencyPolicy {
  std::size_t initial_limit;
  std::size_t max_limit;
  std::size_t probe_step;
  bool allow_probing;
  bool downgrade_to_single_stream_on_429;
};

namespace detail {

constexpr char AsciiLower(char c) noexcept {
  return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
}

constexpr bool EqualsIgnoreCase(std::string_view a, std::string_view b) noexcept {
  if (a.size() != b.size()) return false;
  for (std::size_t i = 0; i < a.size(); ++i) {
    if (AsciiLower(a[i]) != AsciiLower(b[i])) return false;
  }
  return true;
}

constexpr bool StartsWithIgnoreCase(std::string_view text, std::string_view prefix) noexcept {
  return text.size() >= prefix.size() &&
         EqualsIgnoreCase(text.substr(0, prefix.size()), prefix);
}

constexpr bool ContainsUnsafeUrlChars(std::string_view value) noexcept {
  for (const char c : value) {
    const auto uc = static_cast<unsigned char>(c);
    if (uc <= 0x20 || uc == 0x7F || c == '\\') return true;
  }
  return false;
}

constexpr std::string_view TrimAsciiWhitespace(std::string_view value) noexcept {
  while (!value.empty()) {
    const char c = value.front();
    if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
      value.remove_prefix(1);
    } else {
      break;
    }
  }
  while (!value.empty()) {
    const char c = value.back();
    if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
      value.remove_suffix(1);
    } else {
      break;
    }
  }
  return value;
}

constexpr bool IsOfficialManifestHost(std::string_view host) noexcept {
  return EqualsIgnoreCase(host, kOfficialManifestHost);
}

constexpr bool IsOfficialDownloadHost(std::string_view host) noexcept {
  for (const auto allowed : kOfficialDownloadHosts) {
    if (EqualsIgnoreCase(host, allowed)) return true;
  }
  return false;
}

}  // namespace detail

constexpr UpdateMirror NormalizeUpdateMirror(UpdateMirror mirror) noexcept {
  const int raw = static_cast<int>(mirror);
  if (raw < 0 || raw >= static_cast<int>(kUpdateMirrorCount)) {
    return UpdateMirror::Auto;
  }
  return mirror;
}

constexpr bool IsConcreteUpdateMirror(UpdateMirror mirror) noexcept {
  const int raw = static_cast<int>(mirror);
  return raw >= static_cast<int>(UpdateMirror::Direct) &&
         raw < static_cast<int>(kUpdateMirrorCount);
}

constexpr bool IsBuiltinProxyMirror(UpdateMirror mirror) noexcept {
  const int raw = static_cast<int>(mirror);
  return raw >= static_cast<int>(UpdateMirror::GhProxyCom) &&
         raw < static_cast<int>(kUpdateMirrorCount);
}

constexpr const UpdateMirrorSpec& GetUpdateMirrorSpec(UpdateMirror mirror) noexcept {
  return kUpdateMirrorSpecs[static_cast<std::size_t>(NormalizeUpdateMirror(mirror))];
}

constexpr std::string_view UpdateMirrorToKey(UpdateMirror mirror) noexcept {
  return GetUpdateMirrorSpec(mirror).key;
}

constexpr std::string_view UpdateMirrorHost(UpdateMirror mirror) noexcept {
  return GetUpdateMirrorSpec(mirror).host;
}

constexpr std::string_view UpdateMirrorPrefix(UpdateMirror mirror) noexcept {
  return GetUpdateMirrorSpec(mirror).prefix;
}

constexpr int UpdateMirrorToIndex(UpdateMirror mirror) noexcept {
  return static_cast<int>(NormalizeUpdateMirror(mirror));
}

constexpr UpdateMirror UpdateMirrorFromIndex(int index) noexcept {
  if (index < 0 || index >= static_cast<int>(kUpdateMirrorCount)) {
    return UpdateMirror::Auto;
  }
  return static_cast<UpdateMirror>(index);
}

inline std::optional<UpdateMirror> TryParseUpdateMirror(std::string_view value) noexcept {
  const auto trimmed = detail::TrimAsciiWhitespace(value);
  if (trimmed.empty()) return std::nullopt;
  for (const auto& spec : kUpdateMirrorSpecs) {
    if (detail::EqualsIgnoreCase(trimmed, spec.key)) {
      return spec.mirror;
    }
  }
  return std::nullopt;
}

inline UpdateMirror ParseUpdateMirror(std::string_view value) noexcept {
  return TryParseUpdateMirror(value).value_or(UpdateMirror::Auto);
}

constexpr std::string_view ManifestHostForMirror(UpdateMirror mirror) noexcept {
  if (IsBuiltinProxyMirror(mirror)) {
    return UpdateMirrorHost(mirror);
  }
  return kOfficialManifestHost;
}

// Built-in mirrors enforce low concurrency (1-2) and immediately fall back to
// single-stream GET on HTTP 429 or Range failures; direct GitHub keeps 4-8.
constexpr DownloadConcurrencyPolicy DownloadConcurrencyForMirror(UpdateMirror mirror) noexcept {
  if (IsBuiltinProxyMirror(mirror)) {
    return DownloadConcurrencyPolicy{2, 2, 1, false, true};
  }
  return DownloadConcurrencyPolicy{4, 8, 2, true, false};
}

inline std::optional<std::string_view> ExtractStrictHttpsHost(std::string_view url) noexcept {
  constexpr std::string_view scheme = "https://";
  if (url.size() <= scheme.size() || detail::ContainsUnsafeUrlChars(url) ||
      !detail::StartsWithIgnoreCase(url, scheme)) {
    return std::nullopt;
  }
  url.remove_prefix(scheme.size());
  const auto authority_end = url.find_first_of("/?#");
  const auto authority = url.substr(0, authority_end);
  if (authority.empty() || authority.find('@') != authority.npos) {
    return std::nullopt;
  }
  const auto host_end = authority.find(':');
  const auto host = authority.substr(0, host_end);
  if (host.empty()) return std::nullopt;
  if (host_end != authority.npos && authority.substr(host_end) != ":443") {
    return std::nullopt;
  }
  return host;
}

inline std::string ExtractEffectiveHost(std::string_view url) {
  const auto host = ExtractStrictHttpsHost(url);
  if (!host) return {};
  std::string lower;
  lower.reserve(host->size());
  for (const char c : *host) lower.push_back(detail::AsciiLower(c));
  return lower;
}

inline bool IsAllowedRelativeRedirect(std::string_view location) noexcept {
  if (location.empty() || detail::ContainsUnsafeUrlChars(location)) return false;
  return location[0] == '/' && (location.size() == 1 || location[1] != '/');
}

// Single-request scoped manifest URL whitelist:
// - Direct: only raw.githubusercontent.com (never any mirror host)
// - Built-in mirror: only the exact active mirror host (no cross-mirror or third-party host)
// - Auto/invalid: rejected (callers must scope checks to the active concrete mirror)
inline bool IsAllowedManifestUrlForMirror(std::string_view url,
                                          UpdateMirror active_mirror) noexcept {
  if (!IsConcreteUpdateMirror(active_mirror)) return false;
  const auto host = ExtractStrictHttpsHost(url);
  if (!host) return false;
  if (active_mirror == UpdateMirror::Direct) {
    return detail::IsOfficialManifestHost(*host);
  }
  return detail::EqualsIgnoreCase(*host, UpdateMirrorHost(active_mirror));
}

inline bool IsAllowedManifestRedirectForMirror(std::string_view location,
                                               UpdateMirror active_mirror) noexcept {
  if (!IsConcreteUpdateMirror(active_mirror)) return false;
  if (IsAllowedRelativeRedirect(location)) return true;
  return IsAllowedManifestUrlForMirror(location, active_mirror);
}

// Single-request scoped package download URL whitelist:
// - Direct: only official GitHub download hosts (never any mirror host)
// - Built-in mirror: the exact active mirror host, or a 302 fallback to an official
//   GitHub download host (never another mirror or arbitrary third-party host)
// - Auto/invalid: rejected (callers must scope checks to the active concrete mirror)
inline bool IsAllowedDownloadUrlForMirror(std::string_view url,
                                          UpdateMirror active_mirror) noexcept {
  if (!IsConcreteUpdateMirror(active_mirror)) return false;
  const auto host = ExtractStrictHttpsHost(url);
  if (!host) return false;
  if (active_mirror == UpdateMirror::Direct) {
    return detail::IsOfficialDownloadHost(*host);
  }
  return detail::EqualsIgnoreCase(*host, UpdateMirrorHost(active_mirror)) ||
         detail::IsOfficialDownloadHost(*host);
}

inline bool IsAllowedDownloadRedirectForMirror(std::string_view location,
                                               UpdateMirror active_mirror) noexcept {
  if (!IsConcreteUpdateMirror(active_mirror)) return false;
  if (IsAllowedRelativeRedirect(location)) return true;
  return IsAllowedDownloadUrlForMirror(location, active_mirror);
}

inline bool IsCanonicalManifestUrl(std::string_view url) noexcept {
  if (!IsAllowedManifestUrlForMirror(url, UpdateMirror::Direct)) return false;
  if (url.find('?') != url.npos || url.find('#') != url.npos ||
      url.find("..") != url.npos) {
    return false;
  }
  return url.size() > kOfficialManifestOriginPrefix.size() &&
         url.substr(0, kOfficialManifestOriginPrefix.size()) == kOfficialManifestOriginPrefix;
}

inline bool IsCanonicalGitHubDownloadUrl(std::string_view url) noexcept {
  const auto host = ExtractStrictHttpsHost(url);
  if (!host || !detail::EqualsIgnoreCase(*host, kOfficialGitHubHost)) return false;
  if (url.find('?') != url.npos || url.find('#') != url.npos ||
      url.find("..") != url.npos) {
    return false;
  }
  return url.size() > kOfficialDownloadOriginPrefix.size() &&
         url.substr(0, kOfficialDownloadOriginPrefix.size()) == kOfficialDownloadOriginPrefix;
}

inline std::string RewriteManifestUrl(std::string_view canonical_url,
                                      UpdateMirror active_mirror) {
  if (!IsConcreteUpdateMirror(active_mirror) || !IsCanonicalManifestUrl(canonical_url)) {
    return {};
  }
  if (active_mirror == UpdateMirror::Direct) {
    return std::string(canonical_url);
  }
  std::string rewritten;
  const auto prefix = UpdateMirrorPrefix(active_mirror);
  rewritten.reserve(prefix.size() + canonical_url.size());
  rewritten.append(prefix);
  rewritten.append(canonical_url);
  return rewritten;
}

inline std::string RewriteDownloadUrl(std::string_view canonical_url,
                                      UpdateMirror active_mirror) {
  if (!IsConcreteUpdateMirror(active_mirror) ||
      !IsCanonicalGitHubDownloadUrl(canonical_url)) {
    return {};
  }
  if (active_mirror == UpdateMirror::Direct) {
    return std::string(canonical_url);
  }
  std::string rewritten;
  const auto prefix = UpdateMirrorPrefix(active_mirror);
  rewritten.reserve(prefix.size() + canonical_url.size());
  rewritten.append(prefix);
  rewritten.append(canonical_url);
  return rewritten;
}

// Rewrites a browser/manual download URL according to the configured mirror and
// (for Auto mode) the last successful concrete mirror. Non-asset URLs such as
// the GitHub releases page are returned unchanged.
inline std::string RewriteManualDownloadUrl(
    std::string_view url, UpdateMirror configured_mirror,
    std::optional<UpdateMirror> effective_mirror = std::nullopt) {
  if (!IsCanonicalGitHubDownloadUrl(url)) {
    return std::string(url);
  }
  const auto normalized = NormalizeUpdateMirror(configured_mirror);
  UpdateMirror chosen = UpdateMirror::Direct;
  if (IsConcreteUpdateMirror(normalized)) {
    chosen = normalized;
  } else if (effective_mirror && IsConcreteUpdateMirror(*effective_mirror)) {
    chosen = *effective_mirror;
  }
  return RewriteDownloadUrl(url, chosen);
}

// Manual selection strictly returns a single concrete mirror with no silent
// fallback. Auto mode returns Direct followed by the built-in mirrors, moving
// an optional valid preferred mirror to the front without duplicates.
inline std::vector<UpdateMirror> BuildMirrorAttemptOrder(
    UpdateMirror configured_mirror,
    std::optional<UpdateMirror> preferred_mirror = std::nullopt) {
  const auto normalized = NormalizeUpdateMirror(configured_mirror);
  if (IsConcreteUpdateMirror(normalized)) {
    return {normalized};
  }
  std::vector<UpdateMirror> order;
  order.reserve(kAutoMirrorCandidateCount);
  if (preferred_mirror && IsConcreteUpdateMirror(*preferred_mirror)) {
    order.push_back(*preferred_mirror);
  }
  for (const auto candidate : kAutoMirrorFallbackOrder) {
    bool seen = false;
    for (const auto existing : order) {
      if (existing == candidate) {
        seen = true;
        break;
      }
    }
    if (!seen) order.push_back(candidate);
  }
  return order;
}

}  // namespace crossdesk::updater

namespace crossdesk {
using updater::UpdateMirror;
}  // namespace crossdesk

#endif
