/*
 * @Author: DI JUNKUN
 * @Date: 2025-11-11
 * Copyright (c) 2025 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _VERSION_CHECKER_H_
#define _VERSION_CHECKER_H_

#include <nlohmann/json_fwd.hpp>
#include <app_version.h>
#include <string_view>
#include <variant>
#include "network/https_proxy.h"

namespace crossdesk {

inline constexpr char kUpdateServerHost[] = "raw.githubusercontent.com";
inline constexpr char kUpdateManifestPath[] =
    "/Dawnnnnnn/crossdeck/update-channel/version.json";
inline constexpr char kUpdateManifestUrl[] =
    "https://raw.githubusercontent.com/Dawnnnnnn/crossdeck/update-channel/version.json";
inline constexpr char kUpdateReleasesPageUrl[] =
    "https://github.com/Dawnnnnnn/crossdeck/releases";
enum class UpdateCheckError { Failed, CertificateVerification };
using UpdateCheckResult = std::variant<UpdateCheckError, VersionInfo>;

std::optional<VersionInfo> ParseVersionInfo(const nlohmann::json& json);
bool IsAllowedManifestUrl(std::string_view url);
bool IsAllowedManifestRedirectLocation(std::string_view location);
UpdateCheckResult CheckUpdate();
UpdateCheckResult CheckUpdateViaProxy(const HttpProxyRoute& proxy);

}  // namespace crossdesk

#endif
