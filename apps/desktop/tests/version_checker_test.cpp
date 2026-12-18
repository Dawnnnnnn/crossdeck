#include "version_checker.h"
#include "linux_update_download.h"
#include "updater/update_core.h"

#include <nlohmann/json.hpp>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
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

  return ok ? 0 : 1;
}
