#include "remote_display_settings_store.h"

#include <algorithm>
#include <fstream>

#include <display_resolution_preferences.h>

#include "common/private_file.h"
#include "config_center/video_quality_preset.h"

namespace crossdesk {
namespace {
constexpr std::uintmax_t kMaxStoreBytes = 8 * 1024 * 1024;

bool ReadBoundedInt(const nlohmann::json &object, const char *key,
                    int64_t min_val, int64_t max_val, int *out) {
  if (out == nullptr) return false;
  const auto it = object.find(key);
  if (it == object.end() || !it->is_number_integer()) return false;
  if (it->is_number_unsigned() &&
      it->get<uint64_t>() > static_cast<uint64_t>(max_val)) {
    return false;
  }
  const int64_t value = it->get<int64_t>();
  if (value < min_val || value > max_val) return false;
  *out = static_cast<int>(value);
  return true;
}

ExtendedDisplayPreferences SanitizeExtendedDisplayPreferences(
    const ExtendedDisplayPreferences &input) {
  ExtendedDisplayPreferences out{};
  out.has_saved = true;
  out.placement = ValidExtendedDisplayPlacement(
                      static_cast<int64_t>(input.placement))
                      ? input.placement
                      : ExtendedDisplayPlacement::right;
  if (input.width > 0 && input.height > 0) {
    NormalizeExtendedDisplayResolution(input.width, input.height, &out.width,
                                       &out.height);
    out.use_custom_resolution = input.use_custom_resolution;
  } else {
    out.width = 0;
    out.height = 0;
    out.use_custom_resolution = false;
  }
  out.refresh_rate = NormalizeExtendedDisplayRefreshRate(input.refresh_rate);
  out.dpi_percent = NormalizeExtendedDisplayDpiPercent(input.dpi_percent);
  out.allow_input = input.allow_input;
  if (input.has_custom_position &&
      ValidExtendedDisplayCustomCoord(input.custom_left) &&
      ValidExtendedDisplayCustomCoord(input.custom_top)) {
    out.has_custom_position = true;
    out.custom_left = input.custom_left;
    out.custom_top = input.custom_top;
  } else {
    out.has_custom_position = false;
    out.custom_left = 0;
    out.custom_top = 0;
  }
  return out;
}

}  // namespace

bool RemoteDisplaySettingsStore::Load(const std::filesystem::path &path) {
  std::lock_guard lock(mutex_);
  path_ = path;
  resolutions_.clear();
  video_.clear();
  toolbars_.clear();
  extended_displays_.clear();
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
    bool migrated_low_bandwidth = false;
    const bool already_migrated =
        json.contains("low_bandwidth_migrated") &&
        json.at("low_bandwidth_migrated").is_boolean() &&
        json.at("low_bandwidth_migrated").get<bool>();
    const auto video = json.find("video_settings");
    if (video != json.end() && video->is_object()) {
      for (const auto &[device, value] : video->items()) {
        if (device.empty() || !value.is_array() || value.size() != 3 ||
            !std::all_of(value.begin(), value.end(), [](const auto &v) {
              return v.is_number_integer() && v >= 0 && v <= kVideoFrameRates.back();
            })) continue;
        // Accepts 5-tier quality presets (kMinVideoQuality..kMaxVideoQuality = 0..4)
        // as well as legacy 0..2 entries; ValidVideoSettings enforces exact bounds.
        VideoSettings settings{};
        settings.quality = value[0].get<int>();
        settings.frame_rate = value[1].get<int>();
        settings.preference = value[2].get<int>();
        if (settings.quality >= kMinVideoQuality &&
            settings.quality <= kMaxVideoQuality &&
            ValidVideoSettings(settings)) {
          if (!already_migrated && settings.quality == 0 &&
              settings.frame_rate == 30 && settings.preference != 1) {
            settings.quality = 2;
            settings.frame_rate = 60;
            settings.preference = 1;
            migrated_low_bandwidth = true;
          }
          video_.emplace(device, settings);
        }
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
        int parsed_preset = 0;
        if (ReadBoundedInt(value, "quality_preset", 0, 5, &parsed_preset)) {
          if (parsed_preset == kLegacyLowBandwidthPresetValue) {
            saved.quality_preset =
                static_cast<int>(VideoQualityPreset::SmartBalanced);
            auto video_it = video_.find(device);
            if (video_it != video_.end() &&
                (video_it->second.quality == 0 ||
                 video_it->second.preference != 1)) {
              video_it->second.quality = 2;
              video_it->second.frame_rate = 60;
              video_it->second.preference = 1;
            }
            migrated_low_bandwidth = true;
          } else {
            saved.quality_preset =
                static_cast<int>(NormalizeVideoQualityPreset(parsed_preset));
          }
        }
      }
    }
    const auto ext_displays = json.find("extended_display");
    if (ext_displays != json.end() && ext_displays->is_object()) {
      for (const auto &[device, value] : ext_displays->items()) {
        if (device.empty() || !value.is_object()) continue;
        ExtendedDisplayPreferences parsed{};
        if (const auto it = value.find("placement"); it != value.end()) {
          if (it->is_string()) {
            ExtendedDisplayPlacement pl = ExtendedDisplayPlacement::right;
            if (ParseExtendedDisplayPlacement(
                    it->get_ref<const std::string &>(), &pl)) {
              parsed.placement = pl;
            }
          } else {
            int pl_num = 0;
            if (ReadBoundedInt(
                    value, "placement",
                    static_cast<int64_t>(ExtendedDisplayPlacement::left),
                    static_cast<int64_t>(ExtendedDisplayPlacement::bottom),
                    &pl_num)) {
              parsed.placement = static_cast<ExtendedDisplayPlacement>(pl_num);
            }
          }
        }
        int parsed_w = 0;
        int parsed_h = 0;
        if (ReadBoundedInt(value, "width", 0, kMaxExtendedDisplayWidth,
                           &parsed_w) &&
            ReadBoundedInt(value, "height", 0, kMaxExtendedDisplayHeight,
                           &parsed_h) &&
            parsed_w > 0 && parsed_h > 0) {
          parsed.width = parsed_w;
          parsed.height = parsed_h;
        }
        int parsed_hz = kDefaultExtendedDisplayRefreshRate;
        if (ReadBoundedInt(value, "refresh_rate", 0, 240, &parsed_hz)) {
          parsed.refresh_rate = parsed_hz;
        }
        int parsed_dpi = 0;
        if (ReadBoundedInt(value, "dpi_percent", 0,
                           kMaxExtendedDisplayDpiPercent, &parsed_dpi)) {
          parsed.dpi_percent = parsed_dpi;
        }
        if (const auto it = value.find("allow_input");
            it != value.end() && it->is_boolean()) {
          parsed.allow_input = it->get<bool>();
        }
        if (const auto it = value.find("use_custom_resolution");
            it != value.end() && it->is_boolean()) {
          parsed.use_custom_resolution = it->get<bool>();
        }
        bool allow_custom_pos = true;
        if (const auto it = value.find("has_custom_position");
            it != value.end()) {
          allow_custom_pos = it->is_boolean() && it->get<bool>();
        }
        int parsed_left = 0;
        int parsed_top = 0;
        if (allow_custom_pos &&
            ReadBoundedInt(value, "custom_left",
                           kMinExtendedDisplayCustomCoord,
                           kMaxExtendedDisplayCustomCoord, &parsed_left) &&
            ReadBoundedInt(value, "custom_top",
                           kMinExtendedDisplayCustomCoord,
                           kMaxExtendedDisplayCustomCoord, &parsed_top)) {
          parsed.has_custom_position = true;
          parsed.custom_left = parsed_left;
          parsed.custom_top = parsed_top;
        }
        extended_displays_.emplace(device,
                                   SanitizeExtendedDisplayPreferences(parsed));
      }
    }
    if (migrated_low_bandwidth) {
      (void)Save(resolutions_, video_, toolbars_, extended_displays_);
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
  if (!Save(updated, video_, toolbars_, extended_displays_)) return false;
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
  if (!Save(resolutions_, updated, toolbars_, extended_displays_)) return false;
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
  if (!Save(resolutions_, video_, updated, extended_displays_)) return false;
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
  if (!Save(resolutions_, video_, updated, extended_displays_)) return false;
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
  if (!Save(resolutions_, video_, updated, extended_displays_)) return false;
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
  if (!Save(resolutions_, video_, updated, extended_displays_)) return false;
  toolbars_ = std::move(updated);
  return true;
}

std::optional<int> RemoteDisplaySettingsStore::GetQualityPreset(
    const std::string &device) const {
  std::lock_guard lock(mutex_);
  const auto it = toolbars_.find(device);
  return it == toolbars_.end() ? std::nullopt : it->second.quality_preset;
}

bool RemoteDisplaySettingsStore::RememberQualityPreset(
    const std::string &device, int preset) {
  if (device.empty() || preset < kMinVideoQualityPreset ||
      preset > kMaxVideoQualityPreset) {
    return false;
  }
  const int normalized = static_cast<int>(NormalizeVideoQualityPreset(preset));
  std::lock_guard lock(mutex_);
  const auto it = toolbars_.find(device);
  if (it != toolbars_.end() && it->second.quality_preset == normalized) {
    return true;
  }
  auto updated = toolbars_;
  updated[device].quality_preset = normalized;
  if (!Save(resolutions_, video_, updated, extended_displays_)) return false;
  toolbars_ = std::move(updated);
  return true;
}

bool RemoteDisplaySettingsStore::ClearAll() {
  std::lock_guard lock(mutex_);
  Resolutions empty_res;
  VideoPreferences empty_video;
  Toolbars empty_toolbars;
  ExtendedDisplays empty_ext;
  if (!path_.empty() &&
      !Save(empty_res, empty_video, empty_toolbars, empty_ext)) {
    return false;
  }
  resolutions_.clear();
  video_.clear();
  toolbars_.clear();
  extended_displays_.clear();
  return true;
}

ExtendedDisplayPreferences
RemoteDisplaySettingsStore::GetExtendedDisplayPreferences(
    const std::string &device) const {
  std::lock_guard lock(mutex_);
  const auto it = extended_displays_.find(device);
  return it == extended_displays_.end() ? ExtendedDisplayPreferences{}
                                        : it->second;
}

bool RemoteDisplaySettingsStore::SaveExtendedDisplayPreferences(
    const std::string &device, const ExtendedDisplayPreferences &preferences) {
  if (device.empty()) return false;
  const ExtendedDisplayPreferences sanitized =
      SanitizeExtendedDisplayPreferences(preferences);
  std::lock_guard lock(mutex_);
  const auto it = extended_displays_.find(device);
  if (it != extended_displays_.end() && it->second == sanitized) return true;
  auto updated = extended_displays_;
  updated[device] = sanitized;
  if (!Save(resolutions_, video_, toolbars_, updated)) return false;
  extended_displays_ = std::move(updated);
  return true;
}

bool RemoteDisplaySettingsStore::Save(
    const Resolutions &resolutions, const VideoPreferences &video,
    const Toolbars &toolbars,
    const ExtendedDisplays &extended_displays) const {
  if (path_.empty()) return false;
  try {
    nlohmann::json json{{"version", 1},
                        {"low_bandwidth_migrated", true},
                        {"devices", nlohmann::json::object()}};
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
      if (saved.quality_preset.has_value()) {
        entry["quality_preset"] = *saved.quality_preset;
      }
      json["toolbar"][id] = std::move(entry);
    }
    for (const auto &[id, saved] : extended_displays) {
      nlohmann::json entry{
          {"placement", ExtendedDisplayPlacementName(saved.placement)},
          {"width", saved.width},
          {"height", saved.height},
          {"refresh_rate", saved.refresh_rate},
          {"dpi_percent", saved.dpi_percent},
          {"allow_input", saved.allow_input},
          {"use_custom_resolution", saved.use_custom_resolution}};
      if (saved.has_custom_position) {
        entry["has_custom_position"] = true;
        entry["custom_left"] = saved.custom_left;
        entry["custom_top"] = saved.custom_top;
      }
      json["extended_display"][id] = std::move(entry);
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
