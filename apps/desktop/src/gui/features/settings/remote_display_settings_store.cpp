#include "remote_display_settings_store.h"

#include <algorithm>
#include <fstream>

#include <display_resolution_preferences.h>

#include "common/private_file.h"

namespace crossdesk {
namespace {
constexpr std::uintmax_t kMaxStoreBytes = 8 * 1024 * 1024;
}

bool RemoteDisplaySettingsStore::Load(const std::filesystem::path &path) {
  std::lock_guard lock(mutex_);
  path_ = path;
  resolutions_.clear();
  video_.clear();
  toolbars_.clear();
  try {
    if (!std::filesystem::exists(path_)) return true;
    if (std::filesystem::file_size(path_) > kMaxStoreBytes) return false;
    std::ifstream input(path_, std::ios::binary);
    const auto json = nlohmann::json::parse(input);
    if (json.at("version") != 1 || !json.at("devices").is_object())
      return false;
    for (const auto &[device, values] : json.at("devices").items()) {
      std::vector<DisplayResolutionPreference> preferences;
      if (!device.empty() && ReadDisplayResolutionPreferences(values, preferences))
        resolutions_.emplace(device, std::move(preferences));
    }
    const auto video = json.find("video_settings");
    if (video != json.end() && video->is_object()) {
      for (const auto &[device, value] : video->items()) {
        if (device.empty() || !value.is_array() || value.size() != 3 ||
            !std::all_of(value.begin(), value.end(), [](const auto &v) {
              return v.is_number_integer() && v >= 0 && v <= kVideoFrameRates.back();
            })) continue;
        VideoSettings settings{};
        settings.quality = value[0].get<int>();
        settings.frame_rate = value[1].get<int>();
        settings.preference = value[2].get<int>();
        if (ValidVideoSettings(settings)) video_.emplace(device, settings);
      }
    }
    const auto toolbars = json.find("toolbar");
    if (toolbars != json.end() && toolbars->is_object()) {
      for (const auto &[device, value] : toolbars->items()) {
        if (device.empty() || !value.is_object()) continue;
        auto &saved = toolbars_[device];
        const auto read = [&toolbar = value](const char *name, bool &setting) {
          const auto it = toolbar.find(name);
          if (it != toolbar.end() && it->is_boolean()) setting = it->get<bool>();
        };
        read("privacy_screen", saved.privacy_screen);
        read("audio", saved.audio);
        read("microphone", saved.microphone);
        read("fullscreen", saved.fullscreen);
        read("lock_remote", saved.lock_remote);
        if (const auto it = value.find("true_color_444");
            it != value.end() && it->is_boolean()) {
          saved.true_color_444 = it->get<bool>();
        }
        if (const auto it = value.find("hdr_10bit");
            it != value.end() && it->is_boolean()) {
          saved.hdr_10bit = it->get<bool>();
        }
        if (saved.hdr_10bit.value_or(false) &&
            saved.true_color_444.value_or(false)) {
          saved.true_color_444 = false;
        }
        if (const auto it = value.find("auto_match_resolution");
            it != value.end() && it->is_boolean()) {
          saved.auto_match_resolution = it->get<bool>();
        }
      }
    }
    return true;
  } catch (const std::exception &) {
    return false;
  }
}

std::vector<DisplayResolutionPreference>
RemoteDisplaySettingsStore::GetResolutions(const std::string &device) const {
  std::lock_guard lock(mutex_);
  const auto found = resolutions_.find(device);
  if (found == resolutions_.end()) return {};
  return found->second;
}

bool RemoteDisplaySettingsStore::RememberResolution(
    const std::string &device, const DisplayResolutionPreference &preference) {
  if (device.empty() || !ValidDisplayResolutionPreference(preference))
    return false;
  std::lock_guard lock(mutex_);
  auto updated = resolutions_;
  auto &preferences = updated[device];
  const auto found = std::find_if(preferences.begin(), preferences.end(),
      [&](const auto &saved) { return saved.display_key == preference.display_key; });
  if (found != preferences.end()) {
    if (found->resolution == preference.resolution &&
        found->pixel_size == preference.pixel_size) return true;
    *found = preference;
  } else {
    if (preferences.size() >= kMaxResolutionDisplays)
      preferences.erase(preferences.begin());
    preferences.push_back(preference);
  }
  if (!Save(updated, video_, toolbars_)) return false;
  resolutions_ = std::move(updated);
  return true;
}

std::optional<VideoSettings> RemoteDisplaySettingsStore::GetVideoSettings(
    const std::string &device) const {
  std::lock_guard lock(mutex_);
  const auto it = video_.find(device);
  if (it == video_.end()) return {};
  return it->second;
}

bool RemoteDisplaySettingsStore::RememberVideoSettings(
    const std::string &device, const VideoSettings &settings) {
  if (device.empty() || !ValidVideoSettings(settings)) return false;
  std::lock_guard lock(mutex_);
  const auto it = video_.find(device);
  if (it != video_.end() && it->second.quality == settings.quality &&
      it->second.frame_rate == settings.frame_rate &&
      it->second.preference == settings.preference) return true;
  auto updated = video_;
  VideoSettings sanitized{};
  sanitized.quality = settings.quality;
  sanitized.frame_rate = settings.frame_rate;
  sanitized.preference = settings.preference;
  updated[device] = sanitized;
  if (!Save(resolutions_, updated, toolbars_)) return false;
  video_ = std::move(updated);
  return true;
}

ToolbarPreferences RemoteDisplaySettingsStore::GetToolbarPreferences(
    const std::string &device) const {
  std::lock_guard lock(mutex_);
  const auto it = toolbars_.find(device);
  return it == toolbars_.end() ? ToolbarPreferences{} : it->second;
}

bool RemoteDisplaySettingsStore::RememberToolbarSetting(
    const std::string &device, bool ToolbarPreferences::*setting, bool enabled) {
  if (device.empty() || !setting) return false;
  // Privacy confirmations can arrive while the UI changes audio or fullscreen.
  std::lock_guard lock(mutex_);
  const auto it = toolbars_.find(device);
  if (it != toolbars_.end() && it->second.*setting == enabled) return true;
  auto updated = toolbars_;
  updated[device].*setting = enabled;
  if (!Save(resolutions_, video_, updated)) return false;
  toolbars_ = std::move(updated);
  return true;
}

std::optional<bool> RemoteDisplaySettingsStore::GetTrueColor444(
    const std::string &device) const {
  std::lock_guard lock(mutex_);
  const auto it = toolbars_.find(device);
  return it == toolbars_.end() ? std::nullopt : it->second.true_color_444;
}

bool RemoteDisplaySettingsStore::RememberTrueColor444(
    const std::string &device, bool enabled) {
  if (device.empty()) return false;
  std::lock_guard lock(mutex_);
  const auto it = toolbars_.find(device);
  const bool clears_hdr =
      enabled && (it == toolbars_.end() || !it->second.hdr_10bit.has_value() ||
                  *it->second.hdr_10bit);
  if (it != toolbars_.end() && it->second.true_color_444 == enabled &&
      !clears_hdr) {
    return true;
  }
  auto updated = toolbars_;
  updated[device].true_color_444 = enabled;
  if (enabled) {
    updated[device].hdr_10bit = false;
  }
  if (!Save(resolutions_, video_, updated)) return false;
  toolbars_ = std::move(updated);
  return true;
}

std::optional<bool> RemoteDisplaySettingsStore::GetHdr10Bit(
    const std::string &device) const {
  std::lock_guard lock(mutex_);
  const auto it = toolbars_.find(device);
  return it == toolbars_.end() ? std::nullopt : it->second.hdr_10bit;
}

bool RemoteDisplaySettingsStore::RememberHdr10Bit(
    const std::string &device, bool enabled) {
  if (device.empty()) return false;
  std::lock_guard lock(mutex_);
  const auto it = toolbars_.find(device);
  const bool clears_444 =
      enabled && (it == toolbars_.end() ||
                  !it->second.true_color_444.has_value() ||
                  *it->second.true_color_444);
  if (it != toolbars_.end() && it->second.hdr_10bit == enabled &&
      !clears_444) {
    return true;
  }
  auto updated = toolbars_;
  updated[device].hdr_10bit = enabled;
  if (enabled) {
    updated[device].true_color_444 = false;
  }
  if (!Save(resolutions_, video_, updated)) return false;
  toolbars_ = std::move(updated);
  return true;
}

std::optional<bool> RemoteDisplaySettingsStore::GetAutoMatchResolution(
    const std::string &device) const {
  std::lock_guard lock(mutex_);
  const auto it = toolbars_.find(device);
  return it == toolbars_.end() ? std::nullopt : it->second.auto_match_resolution;
}

bool RemoteDisplaySettingsStore::RememberAutoMatchResolution(
    const std::string &device, bool enabled) {
  if (device.empty()) return false;
  std::lock_guard lock(mutex_);
  const auto it = toolbars_.find(device);
  if (it != toolbars_.end() && it->second.auto_match_resolution == enabled)
    return true;
  auto updated = toolbars_;
  updated[device].auto_match_resolution = enabled;
  if (!Save(resolutions_, video_, updated)) return false;
  toolbars_ = std::move(updated);
  return true;
}

bool RemoteDisplaySettingsStore::Save(const Resolutions &resolutions,
                                      const VideoPreferences &video,
                                      const Toolbars &toolbars) const {
  if (path_.empty()) return false;
  try {
    nlohmann::json json{{"version", 1}, {"devices", nlohmann::json::object()}};
    for (const auto &[id, saved] : resolutions)
      json["devices"][id] = DisplayResolutionPreferencesJson(saved);
    for (const auto &[id, settings] : video)
      json["video_settings"][id] = {settings.quality, settings.frame_rate, settings.preference};
    for (const auto &[id, saved] : toolbars) {
      nlohmann::json entry{{"privacy_screen", saved.privacy_screen},
                           {"audio", saved.audio},
                           {"microphone", saved.microphone},
                           {"fullscreen", saved.fullscreen},
                           {"lock_remote", saved.lock_remote}};
      if (saved.true_color_444.has_value()) {
        entry["true_color_444"] = *saved.true_color_444;
      }
      if (saved.hdr_10bit.has_value()) {
        entry["hdr_10bit"] = *saved.hdr_10bit;
      }
      if (saved.auto_match_resolution.has_value()) {
        entry["auto_match_resolution"] = *saved.auto_match_resolution;
      }
      json["toolbar"][id] = std::move(entry);
    }
    const auto text = json.dump(2);
    if (text.size() > kMaxStoreBytes) return false;
    private_file::EnsureDirectory(path_.parent_path());
    private_file::Write(path_, text);
    return true;
  } catch (const std::exception &) {
    return false;
  }
}

} // namespace crossdesk
