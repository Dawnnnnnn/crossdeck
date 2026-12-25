/*
 * @Author: DI JUNKUN
 * @Date: 2026-12-09
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _REMOTE_DISPLAY_SETTINGS_STORE_H_
#define _REMOTE_DISPLAY_SETTINGS_STORE_H_

#include <filesystem>
#include <map>
#include <mutex>
#include <optional>

#include <remote_action.h>

namespace crossdesk {

struct ToolbarPreferences {
  bool privacy_screen = false;
  bool audio = true;
  bool microphone = false;
  bool fullscreen = false;
  bool lock_remote = false;
  std::optional<bool> true_color_444;
  std::optional<bool> hdr_10bit;
  std::optional<bool> auto_match_resolution;
  std::optional<int> quality_preset;
};

struct ExtendedDisplayPreferences {
  bool has_saved = false;
  ExtendedDisplayPlacement placement = ExtendedDisplayPlacement::right;
  int width = 0;   // 0 means match local display
  int height = 0;  // 0 means match local display
  int refresh_rate = kDefaultExtendedDisplayRefreshRate;
  int dpi_percent = 0;  // 0 means follow host system default
  bool allow_input = true;
  bool use_custom_resolution = false;
  bool has_custom_position = false;
  int custom_left = 0;
  int custom_top = 0;

  bool operator==(const ExtendedDisplayPreferences &other) const noexcept {
    return has_saved == other.has_saved && placement == other.placement &&
           width == other.width && height == other.height &&
           refresh_rate == other.refresh_rate &&
           dpi_percent == other.dpi_percent &&
           allow_input == other.allow_input &&
           use_custom_resolution == other.use_custom_resolution &&
           has_custom_position == other.has_custom_position &&
           custom_left == other.custom_left && custom_top == other.custom_top;
  }
  bool operator!=(const ExtendedDisplayPreferences &other) const noexcept {
    return !(*this == other);
  }
};

class RemoteDisplaySettingsStore {
public:
  bool Load(const std::filesystem::path &path);
  std::vector<DisplayResolutionPreference> GetResolutions(const std::string &device) const;
  bool RememberResolution(const std::string &device,
                          const DisplayResolutionPreference &preference);

  std::optional<VideoSettings> GetVideoSettings(const std::string &device) const;
  bool RememberVideoSettings(const std::string &device, const VideoSettings &settings);

  ToolbarPreferences GetToolbarPreferences(const std::string &device) const;
  bool RememberToolbarSetting(const std::string &device,
                              bool ToolbarPreferences::*setting, bool enabled);
  std::optional<bool> GetTrueColor444(const std::string &device) const;
  bool RememberTrueColor444(const std::string &device, bool enabled);
  std::optional<bool> GetHdr10Bit(const std::string &device) const;
  bool RememberHdr10Bit(const std::string &device, bool enabled);
  std::optional<bool> GetAutoMatchResolution(const std::string &device) const;
  bool RememberAutoMatchResolution(const std::string &device, bool enabled);
  std::optional<int> GetQualityPreset(const std::string &device) const;
  bool RememberQualityPreset(const std::string &device, int preset);

  ExtendedDisplayPreferences GetExtendedDisplayPreferences(
      const std::string &device) const;
  bool SaveExtendedDisplayPreferences(
      const std::string &device,
      const ExtendedDisplayPreferences &preferences);
  bool ClearAll();

private:
  using Resolutions = std::map<std::string, std::vector<DisplayResolutionPreference>>;
  using VideoPreferences = std::map<std::string, VideoSettings>;
  using Toolbars = std::map<std::string, ToolbarPreferences>;
  using ExtendedDisplays = std::map<std::string, ExtendedDisplayPreferences>;
  bool Save(const Resolutions &resolutions, const VideoPreferences &video,
            const Toolbars &toolbars,
            const ExtendedDisplays &extended_displays) const;

  mutable std::mutex mutex_;
  std::filesystem::path path_;
  Resolutions resolutions_;
  VideoPreferences video_;
  Toolbars toolbars_;
  ExtendedDisplays extended_displays_;
};

} // namespace crossdesk

#endif
