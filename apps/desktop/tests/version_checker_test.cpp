#include "version_checker.h"
#include "linux_update_download.h"
#include "updater/update_core.h"
#include "updater/update_mirror.h"
#include "updater/update_platform.h"

#include <nlohmann/json.hpp>
#include <openssl/evp.h>

#include <array>
#include <atomic>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <memory>
#include <string>
#include <vector>

namespace {

bool ExpectEqual(const std::string& name, bool actual, bool expected) {
  if (actual == expected) {
    return true;
  }

  std::cerr << name << " mismatch\n"
            << "  expected: " << expected << "\n"
            << "  actual:   " << actual << "\n";
  return false;
}

std::string HexBytes(const unsigned char* data, std::size_t size) {
  constexpr char kDigits[] = "0123456789abcdef";
  std::string out;
  out.reserve(size * 2);
  for (std::size_t i = 0; i < size; ++i) {
    out.push_back(kDigits[data[i] >> 4]);
    out.push_back(kDigits[data[i] & 0x0F]);
  }
  return out;
}

std::string SignPayload(EVP_PKEY* key, const std::string& payload) {
  std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> ctx(EVP_MD_CTX_new(), EVP_MD_CTX_free);
  unsigned char sig[64]{};
  std::size_t sig_len = sizeof(sig);
  if (!ctx || EVP_DigestSignInit(ctx.get(), nullptr, nullptr, nullptr, key) != 1 ||
      EVP_DigestSign(ctx.get(), sig, &sig_len,
                     reinterpret_cast<const unsigned char*>(payload.data()),
                     payload.size()) != 1 ||
      sig_len != sizeof(sig)) {
    throw std::runtime_error("Ed25519 sign failed");
  }
  return HexBytes(sig, sig_len);
}

bool TestUpdateMirrorCore() {
  using crossdesk::updater::BuildMirrorAttemptOrder;
  using crossdesk::updater::DownloadConcurrencyForMirror;
  using crossdesk::updater::ExtractEffectiveHost;
  using crossdesk::updater::IsAllowedDownloadRedirectForMirror;
  using crossdesk::updater::IsAllowedDownloadUrlForMirror;
  using crossdesk::updater::IsAllowedManifestRedirectForMirror;
  using crossdesk::updater::IsAllowedManifestUrlForMirror;
  using crossdesk::updater::IsBuiltinProxyMirror;
  using crossdesk::updater::IsConcreteUpdateMirror;
  using crossdesk::updater::kUpdateMirrorCount;
  using crossdesk::updater::kUpdateMirrorSpecs;
  using crossdesk::updater::ManifestHostForMirror;
  using crossdesk::updater::ParseUpdateMirror;
  using crossdesk::updater::RewriteDownloadUrl;
  using crossdesk::updater::RewriteManifestUrl;
  using crossdesk::updater::RewriteManualDownloadUrl;
  using crossdesk::updater::TryParseUpdateMirror;
  using crossdesk::updater::UpdateMirror;
  using crossdesk::updater::UpdateMirrorFromIndex;
  using crossdesk::updater::UpdateMirrorHost;
  using crossdesk::updater::UpdateMirrorToIndex;
  using crossdesk::updater::UpdateMirrorToKey;

  bool ok = true;

  // 1. Built-in configuration keys, index mapping, and invalid fallback to Auto.
  const std::array<std::pair<UpdateMirror, std::string>, kUpdateMirrorCount> expected_keys = {{
      {UpdateMirror::Auto, "auto"},
      {UpdateMirror::Direct, "direct"},
      {UpdateMirror::GhProxyCom, "gh-proxy.com"},
      {UpdateMirror::GhProxyOrg, "gh-proxy.org"},
      {UpdateMirror::HkGhProxyOrg, "hk.gh-proxy.org"},
      {UpdateMirror::GhProxyIcu, "ghproxy.icu"},
      {UpdateMirror::WgetLa, "wget.la"},
  }};
  for (std::size_t i = 0; i < expected_keys.size(); ++i) {
    const auto [mirror, key] = expected_keys[i];
    ok &= ExpectEqual("mirror key matches spec: " + key,
                      UpdateMirrorToKey(mirror) == key &&
                          kUpdateMirrorSpecs[i].mirror == mirror &&
                          kUpdateMirrorSpecs[i].key == key,
                      true);
    ok &= ExpectEqual("mirror index roundtrip: " + key,
                      UpdateMirrorToIndex(mirror) == static_cast<int>(i) &&
                          UpdateMirrorFromIndex(static_cast<int>(i)) == mirror,
                      true);
    ok &= ExpectEqual("mirror parses from canonical key: " + key,
                      TryParseUpdateMirror(key) == mirror && ParseUpdateMirror(key) == mirror,
                      true);
  }
  ok &= ExpectEqual("mirror parse trims whitespace and ignores ASCII case",
                    ParseUpdateMirror("  GH-PROXY.COM \r\n") == UpdateMirror::GhProxyCom &&
                        ParseUpdateMirror("\tDirect ") == UpdateMirror::Direct &&
                        ParseUpdateMirror("WGET.LA") == UpdateMirror::WgetLa,
                    true);
  for (const auto& invalid_key : {
           "",
           "   ",
           "custom",
           "https://gh-proxy.com",
           "https://gh-proxy.com/",
           "https://custom.example.com/",
           "gh-proxy.com:443",
           "gh-proxy.com/path",
           "ghfast.top",
           "v6.gh-proxy.org",
           "mirror.example.com"}) {
    ok &= ExpectEqual(std::string("invalid mirror config falls back to Auto: ") + invalid_key,
                      !TryParseUpdateMirror(invalid_key).has_value() &&
                          ParseUpdateMirror(invalid_key) == UpdateMirror::Auto,
                      true);
  }
  ok &= ExpectEqual("out-of-range mirror index and enum normalize to Auto",
                    UpdateMirrorFromIndex(-1) == UpdateMirror::Auto &&
                        UpdateMirrorFromIndex(static_cast<int>(kUpdateMirrorCount)) ==
                            UpdateMirror::Auto &&
                        UpdateMirrorToKey(static_cast<UpdateMirror>(99)) == "auto" &&
                        UpdateMirrorToIndex(static_cast<UpdateMirror>(-5)) == 0,
                    true);

  // 2. Built-in mirror URL rewriting (manifest + asset + manual download).
  const std::string canonical_manifest = crossdesk::kUpdateManifestUrl;
  const std::string canonical_asset =
      "https://github.com/Dawnnnnnn/crossdeck/releases/download/v1.7.14/"
      "crossdeck-linux-amd64-v1.7.14.deb";
  ok &= ExpectEqual("Direct manifest rewrite keeps canonical URL",
                    RewriteManifestUrl(canonical_manifest, UpdateMirror::Direct) ==
                        canonical_manifest,
                    true);
  ok &= ExpectEqual("Direct download rewrite keeps canonical URL",
                    RewriteDownloadUrl(canonical_asset, UpdateMirror::Direct) == canonical_asset,
                    true);
  ok &= ExpectEqual("Auto mode fails closed for direct single-request rewrite",
                    RewriteManifestUrl(canonical_manifest, UpdateMirror::Auto).empty() &&
                        RewriteDownloadUrl(canonical_asset, UpdateMirror::Auto).empty(),
                    true);

  const std::array<UpdateMirror, 5> builtin_mirrors = {{
      UpdateMirror::GhProxyCom,
      UpdateMirror::GhProxyOrg,
      UpdateMirror::HkGhProxyOrg,
      UpdateMirror::GhProxyIcu,
      UpdateMirror::WgetLa,
  }};
  for (const auto mirror : builtin_mirrors) {
    const std::string host(UpdateMirrorHost(mirror));
    const std::string expected_manifest = "https://" + host + "/" + canonical_manifest;
    const std::string expected_asset = "https://" + host + "/" + canonical_asset;
    ok &= ExpectEqual("manifest rewrite for " + host,
                      RewriteManifestUrl(canonical_manifest, mirror) == expected_manifest, true);
    ok &= ExpectEqual("download rewrite for " + host,
                      RewriteDownloadUrl(canonical_asset, mirror) == expected_asset, true);
    ok &= ExpectEqual("manifest host mapping for " + host,
                      ManifestHostForMirror(mirror) == host && IsBuiltinProxyMirror(mirror) &&
                          IsConcreteUpdateMirror(mirror),
                      true);
    ok &= ExpectEqual("rewritten URLs are allowed in their own scoped mirror: " + host,
                      IsAllowedManifestUrlForMirror(expected_manifest, mirror) &&
                          IsAllowedDownloadUrlForMirror(expected_asset, mirror),
                      true);
  }
  ok &= ExpectEqual("ManifestHostForMirror for Direct and Auto is raw.githubusercontent.com",
                    ManifestHostForMirror(UpdateMirror::Direct) == "raw.githubusercontent.com" &&
                        ManifestHostForMirror(UpdateMirror::Auto) == "raw.githubusercontent.com" &&
                        !IsBuiltinProxyMirror(UpdateMirror::Direct) &&
                        IsConcreteUpdateMirror(UpdateMirror::Direct) &&
                        !IsConcreteUpdateMirror(UpdateMirror::Auto),
                    true);

  for (const auto& non_canonical : {
           "http://github.com/Dawnnnnnn/crossdeck/releases/download/v1.7.14/pkg.deb",
           "https://github.com/Dawnnnnnn/crossdeck/releases",
           "https://github.com/Dawnnnnnn/crossdeck/releases/download/",
           "https://github.com/other/repo/releases/download/v1.7.14/pkg.deb",
           "https://github.com/Dawnnnnnn/crossdeck/releases/download/../evil.deb",
           "https://github.com/Dawnnnnnn/crossdeck/releases/download/v1.7.14/pkg.deb?x=1",
           "https://github.com@evil.example/Dawnnnnnn/crossdeck/releases/download/v1.7.14/pkg.deb",
           "https://github.com:8443/Dawnnnnnn/crossdeck/releases/download/v1.7.14/pkg.deb"}) {
    ok &= ExpectEqual(std::string("RewriteDownloadUrl rejects non-canonical URL: ") + non_canonical,
                      RewriteDownloadUrl(non_canonical, UpdateMirror::GhProxyCom).empty(), true);
  }
  for (const auto& non_canonical_manifest : {
           "http://raw.githubusercontent.com/Dawnnnnnn/crossdeck/update-channel/version.json",
           "https://raw.githubusercontent.com/other/repo/update-channel/version.json",
           "https://evil.example/Dawnnnnnn/crossdeck/update-channel/version.json",
           "https://raw.githubusercontent.com/Dawnnnnnn/crossdeck/update-channel/version.json?x=1",
           "https://raw.githubusercontent.com/Dawnnnnnn/crossdeck/../secret.json"}) {
    ok &= ExpectEqual(std::string("RewriteManifestUrl rejects non-canonical URL: ") +
                          non_canonical_manifest,
                      RewriteManifestUrl(non_canonical_manifest, UpdateMirror::GhProxyCom).empty(),
                      true);
  }

  // Manual browser downloads bypass in-app Ed25519 + SHA-256 verification and
  // must NEVER be rewritten through untrusted third-party proxy mirrors.
  ok &= ExpectEqual(
      "manual download URL keeps canonical GitHub URL in Auto mode even with effective proxy mirror",
      RewriteManualDownloadUrl(canonical_asset, UpdateMirror::Auto, UpdateMirror::GhProxyOrg) ==
          canonical_asset,
      true);
  ok &= ExpectEqual(
      "manual download URL keeps canonical GitHub URL in Auto mode without effective mirror",
      RewriteManualDownloadUrl(canonical_asset, UpdateMirror::Auto, std::nullopt) ==
          canonical_asset,
      true);
  ok &= ExpectEqual(
      "manual download URL keeps canonical GitHub URL in Direct mode",
      RewriteManualDownloadUrl(canonical_asset, UpdateMirror::Direct, UpdateMirror::GhProxyCom) ==
          canonical_asset,
      true);
  for (const auto mirror : builtin_mirrors) {
    ok &= ExpectEqual(
        std::string("manual download URL refuses proxy rewrite for ") +
            std::string(UpdateMirrorHost(mirror)),
        RewriteManualDownloadUrl(canonical_asset, mirror, mirror) == canonical_asset &&
            RewriteManualDownloadUrl(canonical_asset, UpdateMirror::Auto, mirror) ==
                canonical_asset,
        true);
  }
  ok &= ExpectEqual(
      "manual download URL never proxies releases HTML page",
      RewriteManualDownloadUrl(crossdesk::kUpdateReleasesPageUrl, UpdateMirror::GhProxyCom,
                               UpdateMirror::GhProxyCom) == crossdesk::kUpdateReleasesPageUrl,
      true);

  // 3. Scoped HTTPS redirect whitelist enforcement.
  for (const auto mirror : builtin_mirrors) {
    const std::string host(UpdateMirrorHost(mirror));
    const std::string mirror_manifest = "https://" + host + "/" + canonical_manifest;
    const std::string mirror_asset = "https://" + host + "/" + canonical_asset;
    // Direct mode MUST reject every built-in mirror host.
    ok &= ExpectEqual("Direct manifest rejects mirror redirect: " + host,
                      IsAllowedManifestUrlForMirror(mirror_manifest, UpdateMirror::Direct) ||
                          IsAllowedManifestRedirectForMirror(mirror_manifest, UpdateMirror::Direct),
                      false);
    ok &= ExpectEqual("Direct download rejects mirror redirect: " + host,
                      IsAllowedDownloadUrlForMirror(mirror_asset, UpdateMirror::Direct) ||
                          IsAllowedDownloadRedirectForMirror(mirror_asset, UpdateMirror::Direct) ||
                          crossdesk::updater::IsAllowedDownloadUrl(mirror_asset),
                      false);

    // Active mirror allows itself with optional :443 and relative redirect.
    ok &= ExpectEqual("Active mirror allows :443 and relative redirect: " + host,
                      IsAllowedManifestUrlForMirror("https://" + host + ":443/v.json", mirror) &&
                          IsAllowedManifestRedirectForMirror("/relative/version.json", mirror) &&
                          IsAllowedDownloadUrlForMirror("https://" + host + ":443/pkg.deb",
                                                        mirror) &&
                          IsAllowedDownloadRedirectForMirror("/relative/pkg.deb", mirror),
                      true);

    // Active mirror manifest rejects official raw host (scoped strictly to mirror host).
    ok &= ExpectEqual("Active mirror manifest rejects raw.githubusercontent.com: " + host,
                      IsAllowedManifestUrlForMirror(canonical_manifest, mirror), false);

    // Active mirror download allows 302 fallback to official GitHub asset hosts.
    for (const auto& official_url : {
             canonical_asset,
             std::string("https://objects.githubusercontent.com/github-production-release-asset/1"),
             std::string("https://release-assets.githubusercontent.com/release-asset/2"),
             std::string("https://raw.githubusercontent.com/Dawnnnnnn/crossdeck/asset")}) {
      ok &= ExpectEqual("Active mirror download allows official 302 fallback: " + host,
                        IsAllowedDownloadUrlForMirror(official_url, mirror) &&
                            IsAllowedDownloadRedirectForMirror(official_url, mirror),
                        true);
    }

    // Active mirror MUST reject cross-mirror redirects to any other built-in mirror.
    for (const auto other : builtin_mirrors) {
      if (other == mirror) continue;
      const std::string other_host(UpdateMirrorHost(other));
      const std::string other_url = "https://" + other_host + "/payload";
      ok &= ExpectEqual("Active mirror rejects cross-mirror redirect: " + host + " -> " +
                            other_host,
                        IsAllowedManifestRedirectForMirror(other_url, mirror) ||
                            IsAllowedDownloadRedirectForMirror(other_url, mirror),
                        false);
    }

    // Active mirror MUST reject third-party, http, userinfo @, non-443, backslash, protocol-rel.
    for (const auto& rejected : {
             std::string("http://") + host + "/pkg.deb",
             std::string("https://") + host + ":8443/pkg.deb",
             std::string("https://") + host + ":80/pkg.deb",
             std::string("https://") + host + ":/pkg.deb",
             std::string("https://") + host + "@evil.example/pkg.deb",
             std::string("https://user@") + host + "/pkg.deb",
             std::string("https://sub.") + host + "/pkg.deb",
             std::string("https://") + host + ".evil.example/pkg.deb",
             std::string("https://") + host + "\\@evil.example/pkg.deb",
             std::string("https://") + host + "/pkg.deb\r\nX-Inject: 1",
             std::string("//") + host + "/pkg.deb",
             std::string("/\\evil.example/pkg.deb"),
             std::string("https://evil.example/pkg.deb"),
             std::string("https://evil.githubusercontent.com/pkg.deb")}) {
      ok &= ExpectEqual("Active mirror (" + host + ") rejects unsafe redirect: " + rejected,
                        IsAllowedManifestRedirectForMirror(rejected, mirror) ||
                            IsAllowedDownloadRedirectForMirror(rejected, mirror),
                        false);
    }
  }

  // Scoped check fails closed when given Auto or invalid enum.
  ok &= ExpectEqual(
      "Scoped whitelists reject Auto and invalid mirror enum",
      IsAllowedManifestUrlForMirror(canonical_manifest, UpdateMirror::Auto) ||
          IsAllowedDownloadUrlForMirror(canonical_asset, UpdateMirror::Auto) ||
          IsAllowedManifestRedirectForMirror("/rel", UpdateMirror::Auto) ||
          IsAllowedDownloadRedirectForMirror("/rel", static_cast<UpdateMirror>(77)),
      false);

  // 4. Auto fallback order & manual strict single-mirror order.
  const std::vector<UpdateMirror> expected_auto = {
      UpdateMirror::Direct,       UpdateMirror::GhProxyCom, UpdateMirror::GhProxyOrg,
      UpdateMirror::HkGhProxyOrg, UpdateMirror::GhProxyIcu, UpdateMirror::WgetLa,
  };
  ok &= ExpectEqual("Auto fallback order matches verified priority",
                    BuildMirrorAttemptOrder(UpdateMirror::Auto) == expected_auto, true);
  ok &= ExpectEqual("Invalid mirror enum falls back to Auto attempt order",
                    BuildMirrorAttemptOrder(static_cast<UpdateMirror>(123)) == expected_auto, true);
  const std::vector<UpdateMirror> expected_preferred = {
      UpdateMirror::HkGhProxyOrg, UpdateMirror::Direct,     UpdateMirror::GhProxyCom,
      UpdateMirror::GhProxyOrg,   UpdateMirror::GhProxyIcu, UpdateMirror::WgetLa,
  };
  ok &= ExpectEqual(
      "Auto attempt order prioritizes remembered successful mirror without duplicates",
      BuildMirrorAttemptOrder(UpdateMirror::Auto, UpdateMirror::HkGhProxyOrg) ==
              expected_preferred &&
          BuildMirrorAttemptOrder(UpdateMirror::Auto, UpdateMirror::Direct) == expected_auto &&
          BuildMirrorAttemptOrder(UpdateMirror::Auto, UpdateMirror::Auto) == expected_auto,
      true);
  ok &= ExpectEqual("Manual Direct strictly tries Direct only",
                    BuildMirrorAttemptOrder(UpdateMirror::Direct, UpdateMirror::GhProxyCom) ==
                        std::vector<UpdateMirror>{UpdateMirror::Direct},
                    true);
  for (const auto mirror : builtin_mirrors) {
    ok &= ExpectEqual(
        std::string("Manual mirror strictly tries itself only: ") +
            std::string(UpdateMirrorHost(mirror)),
        BuildMirrorAttemptOrder(mirror, UpdateMirror::Direct) == std::vector<UpdateMirror>{mirror},
        true);
  }

  // 5. Anti-429 concurrency limits for built-in mirrors vs direct GitHub.
  const auto direct_policy = DownloadConcurrencyForMirror(UpdateMirror::Direct);
  ok &= ExpectEqual("Direct download retains 4-8 adaptive concurrency",
                    direct_policy.initial_limit == 4 && direct_policy.max_limit == 8 &&
                        direct_policy.allow_probing &&
                        !direct_policy.downgrade_to_single_stream_on_429,
                    true);
  for (const auto mirror : builtin_mirrors) {
    const auto mirror_policy = DownloadConcurrencyForMirror(mirror);
    ok &= ExpectEqual(
        std::string("Mirror download limits concurrency to 1-2 with 429 single-stream downgrade: ") +
            std::string(UpdateMirrorHost(mirror)),
        mirror_policy.initial_limit >= 1 && mirror_policy.initial_limit <= 2 &&
            mirror_policy.max_limit >= 1 && mirror_policy.max_limit <= 2 &&
            !mirror_policy.allow_probing && mirror_policy.downgrade_to_single_stream_on_429,
        true);
  }

  // 6. Real failed host extraction & diagnostics (no hardcoded raw.githubusercontent.com).
  ok &= ExpectEqual("ExtractEffectiveHost normalizes valid HTTPS host and rejects invalid URLs",
                    ExtractEffectiveHost("HTTPS://GH-PROXY.ORG:443/https://example") ==
                            "gh-proxy.org" &&
                        ExtractEffectiveHost("http://gh-proxy.org/x").empty() &&
                        ExtractEffectiveHost("https://gh-proxy.org@evil/x").empty(),
                    true);
  {
    crossdesk::HttpProxyRoute invalid_proxy{};
    invalid_proxy.valid = false;
    crossdesk::UpdateCheckDiagnostics diag;
    const auto res = crossdesk::CheckUpdateViaProxy(invalid_proxy, UpdateMirror::HkGhProxyOrg,
                                                    &diag);
    const auto outcome =
        crossdesk::CheckUpdateWithDetails(invalid_proxy, UpdateMirror::GhProxyIcu);
    ok &= ExpectEqual("manual mirror failure reports real mirror host rather than hardcoded GitHub",
                      std::holds_alternative<crossdesk::UpdateCheckError>(res) &&
                          diag.requested_mirror == UpdateMirror::HkGhProxyOrg &&
                          !diag.effective_mirror.has_value() &&
                          diag.failed_host == "hk.gh-proxy.org" &&
                          outcome.failed_host == "ghproxy.icu",
                      true);
  }

  // 7. Ed25519 signature verification still strictly requires canonical GitHub URL,
  //    and VerifyPackage enforces exact size + SHA-256.
  {
    std::unique_ptr<EVP_PKEY_CTX, decltype(&EVP_PKEY_CTX_free)> kctx(
        EVP_PKEY_CTX_new_id(EVP_PKEY_ED25519, nullptr), EVP_PKEY_CTX_free);
    EVP_PKEY* raw_key = nullptr;
    const bool generated =
        kctx && EVP_PKEY_keygen_init(kctx.get()) == 1 && EVP_PKEY_keygen(kctx.get(), &raw_key) == 1;
    std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> key(raw_key, EVP_PKEY_free);
    unsigned char pub[32]{};
    std::size_t pub_len = sizeof(pub);
    const bool got_pub =
        generated && key && EVP_PKEY_get_raw_public_key(key.get(), pub, &pub_len) == 1 &&
        pub_len == sizeof(pub);
    ok &= ExpectEqual("Ed25519 test keypair generated", got_pub, true);
    if (got_pub) {
      const std::string pub_hex = HexBytes(pub, pub_len);
      const std::string content = "crossdeck-verified-package-content";
      const std::string digest = crossdesk::updater::Sha256(content);
      const nlohmann::json canonical_payload = {
          {"schema", 1},
          {"platform", "linux-amd64"},
          {"version", "1.7.14"},
          {"filename", "crossdeck-linux-amd64-v1.7.14.deb"},
          {"url", canonical_asset},
          {"sha256", digest},
          {"size", content.size()},
      };
      const std::string canonical_payload_str = canonical_payload.dump();
      const std::string canonical_envelope =
          nlohmann::json{{"payload", canonical_payload_str},
                         {"signature", SignPayload(key.get(), canonical_payload_str)}}
              .dump();

      bool verified_canonical = false;
      crossdesk::updater::Artifact verified_artifact;
      try {
        verified_artifact = crossdesk::updater::VerifyEnvelope(canonical_envelope, pub_hex,
                                                               "linux-amd64", "1.7.13");
        verified_canonical = (verified_artifact.url == canonical_asset &&
                              verified_artifact.sha256 == digest &&
                              verified_artifact.size == content.size());
      } catch (const std::exception&) {
        verified_canonical = false;
      }
      ok &= ExpectEqual("VerifyEnvelope accepts canonical GitHub URL in signed payload",
                        verified_canonical, true);

      // Even with a valid Ed25519 signature, a mirrored URL inside the signed payload MUST fail.
      nlohmann::json mirrored_payload = canonical_payload;
      mirrored_payload["url"] = RewriteDownloadUrl(canonical_asset, UpdateMirror::GhProxyCom);
      const std::string mirrored_payload_str = mirrored_payload.dump();
      const std::string mirrored_envelope =
          nlohmann::json{{"payload", mirrored_payload_str},
                         {"signature", SignPayload(key.get(), mirrored_payload_str)}}
              .dump();
      bool rejected_mirrored = false;
      try {
        (void)crossdesk::updater::VerifyEnvelope(mirrored_envelope, pub_hex, "linux-amd64",
                                                 "1.7.13");
      } catch (const std::exception&) {
        rejected_mirrored = true;
      }
      ok &= ExpectEqual("VerifyEnvelope rejects mirror-rewritten URL in signed payload",
                        rejected_mirrored, true);

      // Portable artifact Ed25519 envelope verification accepts valid official portable
      // payloads and rejects platform mismatch or tampered signatures.
      const std::string portable_asset =
          "https://github.com/Dawnnnnnn/crossdeck/releases/download/v1.7.14/"
          "crossdeck-win-x64-portable-v1.7.14.zip";
      const nlohmann::json portable_payload = {
          {"schema", 1},
          {"platform", "windows-x64-portable"},
          {"version", "1.7.14"},
          {"filename", "crossdeck-win-x64-portable-v1.7.14.zip"},
          {"url", portable_asset},
          {"sha256", digest},
          {"size", content.size()},
      };
      const std::string portable_payload_str = portable_payload.dump();
      const std::string portable_sig = SignPayload(key.get(), portable_payload_str);
      const nlohmann::json portable_manifest = {
          {"latest_version", "1.7.14"},
          {"downloads",
           {{"windows-x64-portable",
             {{"version", "1.7.14"},
              {"filename", "crossdeck-win-x64-portable-v1.7.14.zip"},
              {"url", portable_asset},
              {"update",
               {{"payload", portable_payload_str},
                {"signature", portable_sig}}}}}}},
      };
      const std::string portable_manifest_json = portable_manifest.dump();
      const std::string extracted_portable_env =
          crossdesk::updater::SignedDownload(portable_manifest_json, "windows-x64-portable");
      ok &= ExpectEqual(
          "SignedDownload + VerifyPortableEnvelope verify valid portable artifact",
          crossdesk::updater::VerifyPortableEnvelope(
              extracted_portable_env, pub_hex, "windows-x64-portable", "1.7.14", portable_asset),
          true);
      ok &= ExpectEqual(
          "VerifyPortableEnvelope rejects mismatched platform, version, or URL",
          crossdesk::updater::VerifyPortableEnvelope(
              extracted_portable_env, pub_hex, "windows-x86-portable", "1.7.14", portable_asset) ||
              crossdesk::updater::VerifyPortableEnvelope(
                  extracted_portable_env, pub_hex, "windows-x64", "1.7.14", portable_asset) ||
              crossdesk::updater::VerifyPortableEnvelope(
                  extracted_portable_env, pub_hex, "windows-x64-portable", "1.7.15",
                  portable_asset) ||
              crossdesk::updater::VerifyPortableEnvelope(
                  extracted_portable_env, pub_hex, "windows-x64-portable", "1.7.14",
                  RewriteDownloadUrl(portable_asset, UpdateMirror::GhProxyCom)) ||
              crossdesk::updater::VerifyPortableEnvelope(
                  "", pub_hex, "windows-x64-portable", "1.7.14", portable_asset),
          false);
      std::string bad_portable_sig = portable_sig;
      bad_portable_sig[0] = (bad_portable_sig[0] == 'a') ? 'b' : 'a';
      const std::string bad_portable_env =
          nlohmann::json{{"payload", portable_payload_str}, {"signature", bad_portable_sig}}.dump();
      ok &= ExpectEqual(
          "VerifyPortableEnvelope rejects tampered portable signature",
          crossdesk::updater::VerifyPortableEnvelope(
              bad_portable_env, pub_hex, "windows-x64-portable", "1.7.14", portable_asset),
          false);
      // In-place installer VerifyEnvelope must still reject portable platform keys.
      bool installer_rejected_portable = false;
      try {
        (void)crossdesk::updater::VerifyEnvelope(
            extracted_portable_env, pub_hex, "windows-x64-portable", "1.7.13");
      } catch (const std::exception&) {
        installer_rejected_portable = true;
      }
      ok &= ExpectEqual("in-place VerifyEnvelope still rejects portable platform",
                        installer_rejected_portable, true);

      // DownloadPackage must also reject a non-canonical artifact.url before any network I/O.
      crossdesk::updater::Artifact tampered_artifact = verified_artifact;
      tampered_artifact.url = RewriteDownloadUrl(canonical_asset, UpdateMirror::GhProxyCom);
      std::atomic<int> progress{0};
      std::atomic<bool> cancel{false};
      bool rejected_download_url = false;
      try {
        crossdesk::updater::DownloadPackage(
            tampered_artifact,
            std::filesystem::temp_directory_path() / "crossdeck-unused-download.deb", progress,
            cancel, {}, UpdateMirror::GhProxyCom);
      } catch (const std::exception&) {
        rejected_download_url = true;
      }
      ok &= ExpectEqual("DownloadPackage rejects non-canonical artifact.url",
                        rejected_download_url, true);

      // Exact size + SHA-256 verification remains intact.
      const auto pkg_file =
          std::filesystem::temp_directory_path() / "crossdeck-verify-package-test.deb";
      std::error_code ec;
      std::filesystem::remove(pkg_file, ec);
      {
        std::ofstream out(pkg_file, std::ios::binary | std::ios::trunc);
        out << content;
      }
      bool exact_ok = false;
      try {
        crossdesk::updater::VerifyPackage(pkg_file, verified_artifact);
        exact_ok = true;
      } catch (const std::exception&) {
        exact_ok = false;
      }
      ok &= ExpectEqual("VerifyPackage accepts exact size and SHA-256", exact_ok, true);

      {
        std::ofstream out(pkg_file, std::ios::binary | std::ios::trunc);
        std::string corrupted = content;
        corrupted[0] = 'X';
        out << corrupted;
      }
      bool hash_mismatch_rejected = false;
      try {
        crossdesk::updater::VerifyPackage(pkg_file, verified_artifact);
      } catch (const std::exception&) {
        hash_mismatch_rejected = true;
      }
      ok &= ExpectEqual("VerifyPackage rejects tampered content", hash_mismatch_rejected, true);

      {
        std::ofstream out(pkg_file, std::ios::binary | std::ios::trunc);
        out << content << '!';
      }
      bool size_mismatch_rejected = false;
      try {
        crossdesk::updater::VerifyPackage(pkg_file, verified_artifact);
      } catch (const std::exception&) {
        size_mismatch_rejected = true;
      }
      ok &= ExpectEqual("VerifyPackage rejects size mismatch", size_mismatch_rejected, true);
      std::filesystem::remove(pkg_file, ec);
    }
  }

  return ok;
}

bool TestServiceUpdateHelpers() {
  using crossdesk::updater::FormatUpdaterUtcLogLine;
  using crossdesk::updater::FormatUtcIso8601Timestamp;
  using crossdesk::updater::FormatUtcLogTimestamp;
  using crossdesk::updater::IsUpdateShutdownSignaled;
  using crossdesk::updater::MatchesNormalizedWindowsExecutablePath;
  using crossdesk::updater::ShouldRelaunchInteractiveGuiAfterServiceUpdate;

  bool ok = true;

  // Non-existent path must never report shutdown signaled and must never create an event.
  ok &= ExpectEqual("IsUpdateShutdownSignaled returns false for non-existent path",
                    IsUpdateShutdownSignaled(std::filesystem::path("crossdeck-nonexistent-app")),
                    false);
  ok &= ExpectEqual("IsUpdateShutdownSignaled returns false for empty path",
                    IsUpdateShutdownSignaled(std::filesystem::path{}), false);

  // Exact normalized Windows executable path matching (skipping self PID and portable copies).
  ok &= ExpectEqual("MatchesNormalizedWindowsExecutablePath accepts exact match with different PID",
                    MatchesNormalizedWindowsExecutablePath(
                        L"d:\\crossdeck\\crossdeck.exe",
                        L"d:\\crossdeck\\crossdeck.exe", 4242u, 1000u),
                    true);
  ok &= ExpectEqual("MatchesNormalizedWindowsExecutablePath skips self PID",
                    MatchesNormalizedWindowsExecutablePath(
                        L"d:\\crossdeck\\crossdeck.exe",
                        L"d:\\crossdeck\\crossdeck.exe", 1000u, 1000u),
                    false);
  ok &= ExpectEqual("MatchesNormalizedWindowsExecutablePath skips zero PID",
                    MatchesNormalizedWindowsExecutablePath(
                        L"d:\\crossdeck\\crossdeck.exe",
                        L"d:\\crossdeck\\crossdeck.exe", 0u, 1000u),
                    false);
  ok &= ExpectEqual("MatchesNormalizedWindowsExecutablePath rejects portable copy in other directory",
                    MatchesNormalizedWindowsExecutablePath(
                        L"c:\\portable\\crossdeck\\crossdeck.exe",
                        L"d:\\crossdeck\\crossdeck.exe", 4242u, 1000u),
                    false);
  ok &= ExpectEqual("MatchesNormalizedWindowsExecutablePath rejects empty expected path",
                    MatchesNormalizedWindowsExecutablePath(L"", L"", 4242u, 1000u),
                    false);

  // Post-install interactive GUI relaunch policy truth table.
  ok &= ExpectEqual("Locked session never relaunches GUI even if interactive mode requested",
                    ShouldRelaunchInteractiveGuiAfterServiceUpdate(true, true, true),
                    false);
  ok &= ExpectEqual("Locked session never relaunches GUI in service mode",
                    ShouldRelaunchInteractiveGuiAfterServiceUpdate(false, false, true),
                    false);
  ok &= ExpectEqual("Unlocked session without prior GUI and service mode does not relaunch",
                    ShouldRelaunchInteractiveGuiAfterServiceUpdate(false, false, false),
                    false);
  ok &= ExpectEqual("Unlocked session with prior unlocked GUI relaunches in service mode",
                    ShouldRelaunchInteractiveGuiAfterServiceUpdate(false, true, false),
                    true);
  ok &= ExpectEqual("Unlocked session with explicit interactive restart mode relaunches",
                    ShouldRelaunchInteractiveGuiAfterServiceUpdate(true, false, false),
                    true);

  // UTC timestamp & single-line updater log formatting compatible with diagnostic_export.cpp.
  const std::string log_ts = FormatUtcLogTimestamp(2026, 12, 24, 5, 9, 8, 7);
  ok &= ExpectEqual("FormatUtcLogTimestamp matches diagnostic_export bracket layout",
                    log_ts == "[2026-12-24 05:09:08.007]" && log_ts.size() == 25 &&
                        log_ts[0] == '[' && log_ts[5] == '-' && log_ts[11] == ' ' &&
                        log_ts[24] == ']',
                    true);
  const std::string iso_ts = FormatUtcIso8601Timestamp(2026, 12, 24, 5, 9, 8, 7);
  ok &= ExpectEqual("FormatUtcIso8601Timestamp formats strict UTC ISO-8601",
                    iso_ts == "2026-12-24T05:09:08.007Z", true);
  const std::string log_line = FormatUpdaterUtcLogLine(
      2026, 12, 24, 5, 9, 8, 7, 18836u, "ERROR", "force-\nterminate",
      "line1\r\nline2");
  ok &= ExpectEqual(
      "FormatUpdaterUtcLogLine sanitizes newlines and keeps single trailing LF",
      log_line ==
          "[2026-12-24 05:09:08.007] [ERROR] [pid=18836] [stage=force- terminate] line1  line2\n",
      true);

  return ok;
}

}  // namespace

int main() {
  bool ok = true;

  ok &= ExpectEqual("new patch-before-date is newer",
                    crossdesk::IsNewerVersionWithMetadata(
                        "v1.3.5-20260529", "v1.3.5-1-20260529", "", -1),
                    true);
  ok &= ExpectEqual("larger patch wins regardless of date",
                    crossdesk::IsNewerVersionWithMetadata(
                        "v1.3.5-2-20260530", "v1.3.5-3-20260529", "", -1),
                    true);
  ok &= ExpectEqual("smaller patch loses regardless of date",
                    crossdesk::IsNewerVersionWithMetadata(
                        "v1.3.5-3-20260529", "v1.3.5-2-20260530", "", -1),
                    false);
  ok &= ExpectEqual("old date-before-patch remains supported",
                    crossdesk::IsNewerVersionWithMetadata(
                        "v1.3.5-20260529-1", "v1.3.5-20260529-2", "", -1),
                    true);
  ok &= ExpectEqual("metadata patch overrides date",
                    crossdesk::IsNewerVersionWithMetadata(
                        "v1.3.5-9-20260530", "v1.3.5", "2026-05-31", 10),
                    true);
  ok &= ExpectEqual("date alone does not update same version",
                    crossdesk::IsNewerVersionWithMetadata(
                        "v1.3.5-20260529", "v1.3.5-20260530", "", -1),
                    false);
  ok &= ExpectEqual("numeric version still wins",
                    crossdesk::IsNewerVersionWithMetadata(
                        "v1.3.5-9-20260529", "v1.3.6-1-20260529", "", -1),
                    true);

  const auto info =
      crossdesk::ParseVersionInfo({{"latest_version", "v1.3.5-20260529"},
                                   {"patch", "10"},
                                   {"releaseName", "Release"},
                                   {"releaseNotes", "Changes"},
                                   {"releaseDate", "2026-05-29"}});
  ok &= ExpectEqual("valid metadata is normalized and retained",
                    info && info->version == "1.3.5-20260529" &&
                        info->patch == 10 && info->release_name == "Release" &&
                        info->release_notes == "Changes" &&
                        info->release_date == "2026-05-29",
                    true);
  const auto legacy = crossdesk::ParseVersionInfo({{"version", "1.3.6"}});
  ok &= ExpectEqual("legacy version field is supported",
                    legacy && legacy->version == "1.3.6" && legacy->patch == -1,
                    true);
  for (const auto& json :
       std::vector<nlohmann::json>{nullptr,
                                   nlohmann::json::array(),
                                   nlohmann::json::object(),
                                   {{"version", false}},
                                   {{"version", ""}},
                                   {{"version", "unknown"}},
                                   {{"version", "1..2"}},
                                   {{"version", ".1.2"}},
                                   {{"version", "1.2."}},
                                   {{"version", "1.2-"}},
                                   {{"version", "999999999999999999999.2"}}}) {
    ok &= ExpectEqual("invalid response is a failed check: " + json.dump(),
                      crossdesk::ParseVersionInfo(json).has_value(), false);
  }
  const auto malformed_optional = crossdesk::ParseVersionInfo(
      {{"version", "1.3.5"},
       {"patch", std::numeric_limits<uint64_t>::max()},
       {"releaseName", nullptr},
       {"releaseNotes", 123}});
  ok &= ExpectEqual("bad optional metadata does not leak into later checks",
                    malformed_optional && malformed_optional->patch == -1 &&
                        malformed_optional->release_name.empty() &&
                        malformed_optional->release_notes.empty(),
                    true);
  ok &= ExpectEqual("plain comparison has no hidden metadata from prior checks",
                    crossdesk::IsNewerVersion("1.3.5", "1.3.5"), false);

  const auto release = crossdesk::ParseVersionInfoJSON(
      R"({"latest_version":"v1.5.3-20260928","patch":2})");
  ok &= ExpectEqual("shared release JSON parser",
                    release.has_value(), true);
  if (release) {
    for (const auto& version : {"1.5.3-2-20260927", "1.5.3-3-20260928", "1.6.0"}) {
      ok &= ExpectEqual(std::string("no remote update for ") + version,
                        crossdesk::AvailableAppUpdate(version, *release).has_value(),
                        false);
    }
    for (const auto& version : {"", " ", "unknown", "ios-native", "1..5", "1.5-"}) {
      ok &= ExpectEqual(std::string("unavailable peer version is legacy: ") + version,
                        !crossdesk::IsValidAppVersion(version) &&
                            crossdesk::AvailableAppUpdate(version, *release) == "1.5.3-2",
                        true);
    }
    for (const auto& version : {"1.5.2", "v1.5.3-20260928", "1.5.3-1-20260929",
                               "1.5.3-20260928-1"}) {
      ok &= ExpectEqual(std::string("remote update includes metadata patch for ") + version,
                        crossdesk::AvailableAppUpdate(version, *release) == "1.5.3-2",
                        true);
    }
  }
  ok &= ExpectEqual("legacy peer cannot supply a missing latest release label",
                    crossdesk::AvailableAppUpdate("", crossdesk::VersionInfo{}).has_value(),
                    false);
  for (const auto& response : {"", "not JSON", "{}", "[]",
                               R"({"version":null})", R"({"version":"unknown"})"}) {
    ok &= ExpectEqual("invalid release response gives no update",
                      crossdesk::ParseVersionInfoJSON(response).has_value(), false);
  }

  const auto mobile_manifest = R"({"latest_version":"99.0.0","patch":99,
    "downloads":{"ios-arm64":{"version":"0.0.2-20261002"},
                 "android-arm64":{"version":"1.6.0-2-20261002"}}})";
  ok &= ExpectEqual("iOS uses its own release", crossdesk::CheckPlatformAppUpdate(
      "0.0.1", mobile_manifest, "ios-arm64") == "0.0.2", true);
  ok &= ExpectEqual("Android uses its own release and inline patch",
      crossdesk::CheckPlatformAppUpdate("1.6.0", mobile_manifest, "android-arm64") == "1.6.0-2", true);
  for (const auto& version : {"1.6.0-2", "1.6.0-3", "1.7.0"}) {
    ok &= ExpectEqual("desktop patch cannot affect mobile comparison",
        crossdesk::CheckPlatformAppUpdate(version, mobile_manifest, "android-arm64") == "", true);
  }
  ok &= ExpectEqual("mobile build date does not count as update",
      crossdesk::CheckPlatformAppUpdate("0.0.2-20261001", mobile_manifest, "ios-arm64") == "", true);
  ok &= ExpectEqual("invalid installed version is a failed local check",
      crossdesk::CheckPlatformAppUpdate("", mobile_manifest, "ios-arm64").has_value(), false);
  for (const auto& response : {"not JSON", "[]", R"({"version":"99.0.0"})",
      R"({"downloads":[]})", R"({"downloads":{"ios-arm64":null}})",
      R"({"downloads":{"android-arm64":{"version":"99.0.0"}}})",
      R"({"downloads":{"ios-arm64":{"url":"https://example.com/app.zip"}}})",
      R"({"downloads":{"ios-arm64":{"version":"invalid"}}})"}) {
    ok &= ExpectEqual("missing mobile metadata never falls back to desktop",
        crossdesk::CheckPlatformAppUpdate("0.0.1", response, "ios-arm64").has_value(), false);
  }
  ok &= ExpectEqual("platform patch metadata follows desktop rules",
      crossdesk::CheckPlatformAppUpdate("1.6.0-2",
          R"({"downloads":{"android-arm64":{"version":"1.6.0","patch":3}}})",
          "android-arm64") == "1.6.0-3", true);

  ok &= ExpectEqual("update manifest path points to CrossDeck repo",
      std::string(crossdesk::kUpdateManifestPath) ==
          "/Dawnnnnnn/crossdeck/update-channel/version.json",
      true);
  ok &= ExpectEqual("update manifest URL points to CrossDeck repo",
      std::string(crossdesk::kUpdateManifestUrl) ==
          "https://raw.githubusercontent.com/Dawnnnnnn/crossdeck/update-channel/version.json",
      true);
  ok &= ExpectEqual("releases page URL points to CrossDeck repo",
      std::string(crossdesk::kUpdateReleasesPageUrl) ==
              "https://github.com/Dawnnnnnn/crossdeck/releases" &&
          std::string(crossdesk::updater::kReleasesPageUrl) ==
              "https://github.com/Dawnnnnnn/crossdeck/releases",
      true);
  ok &= ExpectEqual("download origin points to CrossDeck repo",
      std::string(crossdesk::updater::kDownloadOrigin) ==
          "https://github.com/Dawnnnnnn/crossdeck/releases/download",
      true);

  const nlohmann::json desktop_manifest = {
      {"latest_version", "1.7.14"},
      {"downloads",
       {
           {"windows-x64",
            {{"version", "1.7.14"},
             {"filename", "crossdeck-win-x64-v1.7.14.exe"},
             {"url",
              "https://github.com/Dawnnnnnn/crossdeck/releases/download/v1.7.14/crossdeck-win-x64-v1.7.14.exe"}}},
           {"windows-x64-portable",
            {{"version", "1.7.14"},
             {"filename", "crossdeck-win-x64-portable-v1.7.14.zip"},
             {"url",
              "https://github.com/Dawnnnnnn/crossdeck/releases/download/v1.7.14/crossdeck-win-x64-portable-v1.7.14.zip"}}},
           {"macos-arm64",
            {{"version", "1.7.14"},
             {"filename", "crossdeck-macos-arm64-v1.7.14.pkg"},
             {"url",
              "https://github.com/Dawnnnnnn/crossdeck/releases/download/v1.7.14/crossdeck-macos-arm64-v1.7.14.pkg"}}},
           {"linux-amd64",
            {{"version", "1.7.14"},
             {"filename", "crossdeck-linux-amd64-v1.7.14.deb"},
             {"url",
              "https://github.com/Dawnnnnnn/crossdeck/releases/download/v1.7.14/crossdeck-linux-amd64-v1.7.14.deb"}}},
           {"linux-amd64-virtual-desktop-xfce",
            {{"version", "1.7.14"},
             {"filename",
              "crossdeck-virtual-desktop-xfce-linux-amd64-v1.7.14.deb"},
             {"url",
              "https://github.com/Dawnnnnnn/crossdeck/releases/download/v1.7.14/crossdeck-virtual-desktop-xfce-linux-amd64-v1.7.14.deb"}}},
       }},
  };
  const std::string desktop_manifest_json = desktop_manifest.dump();
  ok &= ExpectEqual(
      "windows-x64 download URL resolves CrossDeck asset",
      crossdesk::updater::DownloadUrl(desktop_manifest_json, "windows-x64", "1.7.14") ==
          "https://github.com/Dawnnnnnn/crossdeck/releases/download/v1.7.14/crossdeck-win-x64-v1.7.14.exe",
      true);
  ok &= ExpectEqual(
      "windows-x64-portable download URL resolves CrossDeck asset",
      crossdesk::updater::DownloadUrl(desktop_manifest_json, "windows-x64-portable", "1.7.14") ==
          "https://github.com/Dawnnnnnn/crossdeck/releases/download/v1.7.14/crossdeck-win-x64-portable-v1.7.14.zip",
      true);
  ok &= ExpectEqual(
      "macos-arm64 download URL resolves CrossDeck asset",
      crossdesk::updater::DownloadUrl(desktop_manifest_json, "macos-arm64", "1.7.14") ==
          "https://github.com/Dawnnnnnn/crossdeck/releases/download/v1.7.14/crossdeck-macos-arm64-v1.7.14.pkg",
      true);
  ok &= ExpectEqual(
      "linux-amd64 download URL resolves CrossDeck asset",
      crossdesk::updater::DownloadUrl(desktop_manifest_json, "linux-amd64", "1.7.14") ==
          "https://github.com/Dawnnnnnn/crossdeck/releases/download/v1.7.14/crossdeck-linux-amd64-v1.7.14.deb",
      true);
  ok &= ExpectEqual(
      "linux-amd64-virtual-desktop-xfce download URL resolves CrossDeck asset",
      crossdesk::updater::DownloadUrl(desktop_manifest_json, "linux-amd64-virtual-desktop-xfce", "1.7.14") ==
          "https://github.com/Dawnnnnnn/crossdeck/releases/download/v1.7.14/crossdeck-virtual-desktop-xfce-linux-amd64-v1.7.14.deb",
      true);

  {
    const auto temp_dir =
        std::filesystem::temp_directory_path() / "crossdeck-version-checker-test";
    std::error_code ec;
    std::filesystem::remove_all(temp_dir, ec);
    std::filesystem::create_directories(temp_dir, ec);
    crossdesk::VersionInfo latest{"1.7.14"};
    ok &= ExpectEqual(
        "LinuxUpdateDownloadUrl defaults to crossdeck package without marker",
        crossdesk::LinuxUpdateDownloadUrl(desktop_manifest, latest, "amd64", temp_dir) ==
            "https://github.com/Dawnnnnnn/crossdeck/releases/download/v1.7.14/crossdeck-linux-amd64-v1.7.14.deb",
        true);
    {
      std::ofstream marker(temp_dir / "package-name");
      marker << "crossdeck-virtual-desktop-xfce\n";
    }
    ok &= ExpectEqual(
        "LinuxUpdateDownloadUrl selects crossdeck-virtual-desktop-xfce from marker",
        crossdesk::LinuxUpdateDownloadUrl(desktop_manifest, latest, "amd64", temp_dir) ==
            "https://github.com/Dawnnnnnn/crossdeck/releases/download/v1.7.14/crossdeck-virtual-desktop-xfce-linux-amd64-v1.7.14.deb",
        true);
    std::filesystem::remove_all(temp_dir, ec);
  }

  ok &= ExpectEqual(
      "updater allows github.com release URLs",
      crossdesk::updater::IsAllowedDownloadUrl(
          "https://github.com/Dawnnnnnn/crossdeck/releases/download/v1.7.14/pkg.zip"),
      true);
  ok &= ExpectEqual(
      "updater allows objects.githubusercontent.com redirect",
      crossdesk::updater::IsAllowedDownloadUrl(
          "https://objects.githubusercontent.com/github-production-release-asset/123"),
      true);
  ok &= ExpectEqual(
      "updater allows release-assets.githubusercontent.com redirect",
      crossdesk::updater::IsAllowedDownloadUrl(
          "https://release-assets.githubusercontent.com/github-production-release-asset/123"),
      true);
  ok &= ExpectEqual(
      "updater allows raw.githubusercontent.com",
      crossdesk::updater::IsAllowedDownloadUrl(
          "https://raw.githubusercontent.com/Dawnnnnnn/crossdeck/update-channel/version.json"),
      true);
  for (const auto& rejected : {
           "http://github.com/Dawnnnnnn/crossdeck/releases/download/v1.7.14/pkg.zip",
           "https://evil.githubusercontent.com/pkg.zip",
           "https://gist.githubusercontent.com/user/123/raw/pkg.zip",
           "https://github.com@evil.example/pkg.zip",
           "https://github.com:8443/Dawnnnnnn/crossdeck/releases/download/v1.7.14/pkg.zip",
           "https://example.com/pkg.zip"}) {
    ok &= ExpectEqual(std::string("updater rejects disallowed download URL: ") + rejected,
                      crossdesk::updater::IsAllowedDownloadUrl(rejected), false);
  }

  ok &= ExpectEqual(
      "version checker allows raw.githubusercontent.com manifest URL",
      crossdesk::IsAllowedManifestUrl(
          "https://raw.githubusercontent.com/Dawnnnnnn/crossdeck/update-channel/version.json"),
      true);
  ok &= ExpectEqual(
      "version checker allows same-host relative redirect",
      crossdesk::IsAllowedManifestRedirectLocation(
          "/Dawnnnnnn/crossdeck/update-channel/version.json"),
      true);
  for (const auto& rejected : {
           "https://github.com/Dawnnnnnn/crossdeck/raw/update-channel/version.json",
           "https://objects.githubusercontent.com/version.json",
           "https://evil.example/version.json",
           "http://raw.githubusercontent.com/Dawnnnnnn/crossdeck/update-channel/version.json",
           "https://raw.githubusercontent.com@evil.example/version.json",
           "https://raw.githubusercontent.com:8443/version.json",
           "//evil.example/version.json"}) {
    ok &= ExpectEqual(std::string("version checker rejects cross-host manifest redirect: ") +
                          rejected,
                      crossdesk::IsAllowedManifestRedirectLocation(rejected), false);
  }

  ok &= TestUpdateMirrorCore();
  ok &= TestServiceUpdateHelpers();

  return ok ? 0 : 1;
}
