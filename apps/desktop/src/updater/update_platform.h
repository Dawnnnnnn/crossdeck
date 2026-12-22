/*
 * @Author: DI JUNKUN
 * @Date: 2026-10-20
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _UPDATE_PLATFORM_H_
#define _UPDATE_PLATFORM_H_

#include "updater/update_core.h"
#include <algorithm>
#include <cctype>
#include <cstdint>
#include <memory>
#ifdef _WIN32
#include <stdexcept>
#endif
#include <string>
#include <string_view>
#include <vector>

namespace crossdesk::updater {

struct LinuxDesktopEnvironmentProbe {
  bool headless_flag = false;
  std::string display;
  std::string wayland_display;
  std::string xdg_session_type;
  std::string xdg_current_desktop;
  std::string ssh_tty;
  std::string ssh_connection;
  bool has_polkit_agent_process = false;
};

inline bool HasLinuxGraphicalPolkitEnvironment(
    const LinuxDesktopEnvironmentProbe& probe) noexcept {
  if (probe.headless_flag) return false;
  const bool has_display = !probe.display.empty() || !probe.wayland_display.empty();
  if (!has_display) return false;

  auto lower_equals = [](std::string_view value, std::string_view expected) noexcept {
    if (value.size() != expected.size()) return false;
    for (std::size_t i = 0; i < value.size(); ++i) {
      const unsigned char c = static_cast<unsigned char>(value[i]);
      const char lc = (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a')
                                             : static_cast<char>(c);
      if (lc != expected[i]) return false;
    }
    return true;
  };

  if (!probe.xdg_session_type.empty() &&
      !lower_equals(probe.xdg_session_type, "x11") &&
      !lower_equals(probe.xdg_session_type, "wayland")) {
    return false;
  }

  // Require either a detected graphical polkit agent process or a desktop
  // environment with an active display (not an isolated SSH/Xvfb shell).
  if (probe.has_polkit_agent_process) return true;
  if (!probe.xdg_current_desktop.empty()) {
    // Reject pure SSH shells that accidentally inherit a stale DISPLAY unless
    // XDG_SESSION_TYPE confirms a graphical session.
    if ((!probe.ssh_tty.empty() || !probe.ssh_connection.empty()) &&
        probe.xdg_session_type.empty()) {
      return false;
    }
    return true;
  }
  return false;
}

#ifdef _WIN32
struct ServiceUpdateIpcStatus {
  bool ok = false;
  bool active = false;
  std::string stage;
  int progress = 0;
  std::string current_version;
  std::string target_version;
  int estimated_restart_seconds = 0;
  std::string error_code;
  std::string reason;
};

bool IsWindowsServiceUpdateAvailable(const fs::path& application);
bool TriggerWindowsServiceUpdate(UpdateMirror mirror, std::string* error_code = nullptr,
                                 std::string* reason = nullptr);
ServiceUpdateIpcStatus QueryWindowsServiceUpdateStatus();
bool CancelWindowsServiceUpdate();
bool AcknowledgeWindowsServiceRestart();
bool LaunchApplicationInConsoleSession(const fs::path& application,
                                       std::uint32_t preferred_session_id);

class FileInstallFailure : public std::runtime_error {
 public:
  static constexpr int install_failed = 43;
  static constexpr int restore_failed = 44;
  explicit FileInstallFailure(int code) : std::runtime_error(code == restore_failed
      ? "Windows could not restore all CrossDeck files. Run the full installer in the original directory."
      : "Windows could not replace the CrossDeck files. Close other copies, check disk space and retry."),
      exit_code(code) {}
  const int exit_code;
};

class ServiceUpgradeIncomplete : public std::runtime_error {
 public:
  // The Windows installer returns this code after copying the application.
  static constexpr int exit_code = 42;
  explicit ServiceUpgradeIncomplete(const fs::path& application) : std::runtime_error(
      "Windows service upgrade incomplete. Double-click the following file and approve "
      "the administrator prompt to repair and verify the service:\n" +
      PathUtf8(application.parent_path() / "Repair-CrossDeck-Service.cmd")) {}
};
#endif
fs::path ExecutablePath();
fs::path HelperPath(const fs::path& application);
bool SupportedInstallation(const fs::path& application);
bool IsPrivileged();
bool OwnedJobDirectory(const fs::path& job);
void Launch(const fs::path& executable, const std::vector<std::string>& arguments);
#ifdef _WIN32
int Run(const fs::path& executable, const std::vector<std::string>& arguments,
        bool elevate = false);
void InstallPackage(const fs::path& package, const fs::path& application);
void RestoreServices();
#else
// Only explicit helper outcomes permit a restart. Other exit codes (including
// signals and errors from the authorization tool) leave installation state unknown.
enum class InstallResult {
  kInstalled = 0,
  kNotStarted = 45,
  kVerifiedAfterFailure = 46,
  kRepairRequired = 47
};
int Run(const fs::path& executable, const std::vector<std::string>& arguments,
        std::string* output = nullptr);
bool InstalledExecutable(const fs::path& path);
InstallResult InstallPackage(const fs::path& package, const fs::path& application,
                             const Artifact& artifact);
void NotifyRepairRequired(const std::string& message);
#endif
int RunElevated(const fs::path& executable, const fs::path& job);
void WaitForApplicationExit(const fs::path& application);
std::vector<std::string> RestartArguments();
void Restart(const fs::path& application, const std::vector<std::string>& arguments);
// Pin relocated helper files against changes during elevation (Windows).
std::shared_ptr<void> PinHelper(const fs::path& helper);

class MaintenanceLock {
 public:
  explicit MaintenanceLock(const fs::path& application);
  ~MaintenanceLock();
  MaintenanceLock(const MaintenanceLock&) = delete;
  MaintenanceLock& operator=(const MaintenanceLock&) = delete;
 private:
  std::intptr_t handle_ = -1;
#ifndef _WIN32
  int status_reader_ = -1;
#endif
};
bool MaintenanceActive(const fs::path& application);
}  // namespace crossdesk::updater

#endif
