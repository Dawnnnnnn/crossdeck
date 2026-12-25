#ifndef _CROSSDESK_LINUX_VKMS_PROBE_H_
#define _CROSSDESK_LINUX_VKMS_PROBE_H_

#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <string>
#include <vector>

namespace crossdesk {
namespace linux_headless {

struct VkmsProbePaths {
  std::string configfs_vkms = "/sys/kernel/config/vkms";
  std::string module_vkms = "/sys/module/vkms";
  std::string sys_class_drm = "/sys/class/drm";
  std::string dev_dri = "/dev/dri";
};

struct VkmsProbeResult {
  bool configfs_available = false;
  bool module_loaded = false;
  std::string vkms_card_path;
  std::string gpu_render_node;

  bool vkms_available() const noexcept {
    return configfs_available || module_loaded || !vkms_card_path.empty();
  }

  bool hardware_render_available() const noexcept {
    return !gpu_render_node.empty();
  }
};

enum class HeadlessWaylandCompositorKind {
  kNone,
  kKwinWayland,
  kWeston,
  kCage,
};

struct HeadlessWaylandCompositor {
  HeadlessWaylandCompositorKind kind = HeadlessWaylandCompositorKind::kNone;
  std::string name;
  std::string executable;
  bool wraps_client = false;

  bool available() const noexcept {
    return kind != HeadlessWaylandCompositorKind::kNone && !executable.empty();
  }
};

inline bool IsAccessibleDeviceFile(const std::string& path, bool need_write) {
  struct stat st {};
  if (stat(path.c_str(), &st) != 0) {
    return false;
  }
  const int mode = need_write ? (R_OK | W_OK) : R_OK;
  return access(path.c_str(), mode) == 0;
}

inline bool IsVkmsSysfsCard(const std::filesystem::path& card_dir) {
  std::error_code ec;
  const auto driver_link = card_dir / "device" / "driver";
  if (std::filesystem::exists(driver_link, ec)) {
    const auto target = std::filesystem::read_symlink(driver_link, ec);
    if (!ec && target.filename() == "vkms") {
      return true;
    }
  }

  std::ifstream uevent(card_dir / "device" / "uevent");
  std::string line;
  while (std::getline(uevent, line)) {
    if (line == "DRIVER=vkms" || line == "OF_COMPATIBLE_0=vkms") {
      return true;
    }
  }
  return false;
}

inline VkmsProbeResult ProbeVkmsEnvironment(
    const VkmsProbePaths& paths = VkmsProbePaths{}) {
  VkmsProbeResult result;
  std::error_code ec;

  if (!paths.configfs_vkms.empty() &&
      std::filesystem::is_directory(paths.configfs_vkms, ec)) {
    result.configfs_available = true;
  }
  ec.clear();

  if (!paths.module_vkms.empty() &&
      std::filesystem::is_directory(paths.module_vkms, ec)) {
    result.module_loaded = true;
  }
  ec.clear();

  if (!paths.sys_class_drm.empty() &&
      std::filesystem::is_directory(paths.sys_class_drm, ec)) {
    std::vector<std::string> card_names;
    for (const auto& entry :
         std::filesystem::directory_iterator(paths.sys_class_drm, ec)) {
      if (ec) break;
      const std::string name = entry.path().filename().string();
      if (name.rfind("card", 0) != 0 || name.find('-') != std::string::npos) {
        continue;
      }
      if (name.size() <= 4 ||
          name.find_first_not_of("0123456789", 4) != std::string::npos) {
        continue;
      }
      card_names.push_back(name);
    }
    std::sort(card_names.begin(), card_names.end());
    for (const auto& card : card_names) {
      const auto sys_card = std::filesystem::path(paths.sys_class_drm) / card;
      if (!IsVkmsSysfsCard(sys_card)) {
        continue;
      }
      const std::string dev_card = paths.dev_dri + "/" + card;
      if (IsAccessibleDeviceFile(dev_card, false)) {
        result.vkms_card_path = dev_card;
        break;
      }
    }
  }
  ec.clear();

  if (!paths.dev_dri.empty() &&
      std::filesystem::is_directory(paths.dev_dri, ec)) {
    std::vector<std::string> render_nodes;
    for (const auto& entry :
         std::filesystem::directory_iterator(paths.dev_dri, ec)) {
      if (ec) break;
      const std::string name = entry.path().filename().string();
      if (name.rfind("renderD", 0) != 0 || name.size() <= 7 ||
          name.find_first_not_of("0123456789", 7) != std::string::npos) {
        continue;
      }
      render_nodes.push_back(name);
    }
    std::sort(render_nodes.begin(), render_nodes.end());
    for (const auto& node : render_nodes) {
      const std::string full = paths.dev_dri + "/" + node;
      if (IsAccessibleDeviceFile(full, true)) {
        result.gpu_render_node = full;
        break;
      }
    }
  }

  return result;
}

inline bool ShouldPreferVkmsWaylandHeadless(
    const VkmsProbeResult& probe, const HeadlessWaylandCompositor& compositor,
    const std::string& requested_session,
    const char* backend_override = std::getenv("CROSSDESK_HEADLESS_BACKEND")) {
  // Default to the proven Xvfb path; isolated headless Wayland compositors
  // require explicit operator opt-in (CROSSDESK_HEADLESS_BACKEND=wayland-vkms).
  if (!backend_override ||
      std::strcmp(backend_override, "wayland-vkms") != 0) {
    return false;
  }
  // X11 desktop session wrappers (e.g. startxfce4) require an X server with
  // full X11 session ownership; preserve Xvfb compatibility for them.
  if (!requested_session.empty() && requested_session != "none") {
    return false;
  }
  return probe.vkms_available() && compositor.available();
}

inline HeadlessWaylandCompositor SelectHeadlessWaylandCompositor(
    const std::function<std::string(const std::string&)>& find_executable) {
  if (!find_executable) return {};

  if (const std::string path = find_executable("kwin_wayland"); !path.empty()) {
    return {HeadlessWaylandCompositorKind::kKwinWayland, "kwin_wayland", path,
            false};
  }
  if (const std::string path = find_executable("weston"); !path.empty()) {
    return {HeadlessWaylandCompositorKind::kWeston, "weston", path, false};
  }
  if (const std::string path = find_executable("cage"); !path.empty()) {
    return {HeadlessWaylandCompositorKind::kCage, "cage", path, true};
  }
  return {};
}

inline std::vector<std::string> BuildHeadlessWaylandCompositorArgs(
    const HeadlessWaylandCompositor& compositor, int width, int height,
    const std::string& socket_name) {
  switch (compositor.kind) {
    case HeadlessWaylandCompositorKind::kKwinWayland:
      return {compositor.executable,
              "--virtual",
              "--width",
              std::to_string(width),
              "--height",
              std::to_string(height),
              "--socket",
              socket_name};
    case HeadlessWaylandCompositorKind::kWeston:
      return {compositor.executable,
              "--backend=headless",
              "--width=" + std::to_string(width),
              "--height=" + std::to_string(height),
              "--socket=" + socket_name};
    case HeadlessWaylandCompositorKind::kCage:
      return {compositor.executable, "-s", "--"};
    case HeadlessWaylandCompositorKind::kNone:
    default:
      return {};
  }
}

}  // namespace linux_headless
}  // namespace crossdesk

#endif  // _CROSSDESK_LINUX_VKMS_PROBE_H_
