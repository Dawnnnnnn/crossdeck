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

namespace detail {

inline void AppendZeroPadded(std::string& out, int value, int width) {
  int clamped = value < 0 ? 0 : value;
  int divisor = 1;
  for (int i = 1; i < width; ++i) divisor *= 10;
  const int max_value = divisor * 10 - 1;
  if (clamped > max_value) clamped = max_value;
  for (int i = 0; i < width; ++i) {
    const int digit = (clamped / divisor) % 10;
    out.push_back(static_cast<char>('0' + digit));
    divisor /= 10;
  }
}

inline void AppendSanitizedSingleLine(std::string& out, std::string_view text) {
  for (char c : text) {
    if (c == '\r' || c == '\n' || c == '\0') {
      out.push_back(' ');
    } else {
      out.push_back(c);
    }
  }
}

}  // namespace detail

inline bool ShouldRelaunchInteractiveGuiAfterServiceUpdate(
    bool restart_mode_interactive,
    bool had_unlocked_interactive_gui_before_stop,
    bool console_session_locked_now) noexcept {
  if (console_session_locked_now) return false;
  return restart_mode_interactive || had_unlocked_interactive_gui_before_stop;
}

inline bool MatchesNormalizedWindowsExecutablePath(
    std::wstring_view candidate_normalized,
    std::wstring_view expected_normalized,
    std::uint32_t candidate_pid,
    std::uint32_t self_pid) noexcept {
  if (candidate_pid == 0 || candidate_pid == self_pid) return false;
  if (expected_normalized.empty()) return false;
  return candidate_normalized == expected_normalized;
}

inline std::string FormatUtcLogTimestamp(int year, int month, int day, int hour,
                                         int minute, int second,
                                         int millisecond) {
  std::string out;
  out.reserve(25);
  out.push_back('[');
  detail::AppendZeroPadded(out, year, 4);
  out.push_back('-');
  detail::AppendZeroPadded(out, month, 2);
  out.push_back('-');
  detail::AppendZeroPadded(out, day, 2);
  out.push_back(' ');
  detail::AppendZeroPadded(out, hour, 2);
  out.push_back(':');
  detail::AppendZeroPadded(out, minute, 2);
  out.push_back(':');
  detail::AppendZeroPadded(out, second, 2);
  out.push_back('.');
  detail::AppendZeroPadded(out, millisecond, 3);
  out.push_back(']');
  return out;
}

inline std::string FormatUtcIso8601Timestamp(int year, int month, int day,
                                             int hour, int minute, int second,
                                             int millisecond) {
  std::string out;
  out.reserve(24);
  detail::AppendZeroPadded(out, year, 4);
  out.push_back('-');
  detail::AppendZeroPadded(out, month, 2);
  out.push_back('-');
  detail::AppendZeroPadded(out, day, 2);
  out.push_back('T');
  detail::AppendZeroPadded(out, hour, 2);
  out.push_back(':');
  detail::AppendZeroPadded(out, minute, 2);
  out.push_back(':');
  detail::AppendZeroPadded(out, second, 2);
  out.push_back('.');
  detail::AppendZeroPadded(out, millisecond, 3);
  out.push_back('Z');
  return out;
}

inline std::string FormatUpdaterUtcLogLine(int year, int month, int day,
                                           int hour, int minute, int second,
                                           int millisecond, std::uint32_t pid,
                                           std::string_view level,
                                           std::string_view stage,
                                           std::string_view message) {
  std::string line = FormatUtcLogTimestamp(year, month, day, hour, minute,
                                           second, millisecond);
  line += " [";
  detail::AppendSanitizedSingleLine(line, level);
  line += "] [pid=";
  line += std::to_string(pid);
  line += "] [stage=";
  detail::AppendSanitizedSingleLine(line, stage);
  line += "] ";
  detail::AppendSanitizedSingleLine(line, message);
  line.push_back('\n');
  return line;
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
bool HasUnlockedInteractiveApplication(const fs::path& application,
                                       std::uint32_t* console_session_id = nullptr);
bool IsTargetInteractiveSessionLocked(std::uint32_t preferred_session_id,
                                      std::uint32_t* resolved_session_id = nullptr);

void InitializeServiceUpdateLog();
void LogServiceUpdateEvent(std::string_view level, std::string_view stage,
                           std::string_view message) noexcept;
bool WriteLastServiceUpdateResult(const std::string& target_version,
                                  const std::string& stage,
                                  const std::string& error,
                                  int exit_code) noexcept;

class UpdateShutdownSignal {
 public:
  explicit UpdateShutdownSignal(const fs::path& application);
  ~UpdateShutdownSignal();
  UpdateShutdownSignal(const UpdateShutdownSignal&) = delete;
  UpdateShutdownSignal& operator=(const UpdateShutdownSignal&) = delete;
  bool active() const noexcept { return handle_ != -1; }

 private:
  std::intptr_t handle_ = -1;
};

bool IsUpdateShutdownSignaled(const fs::path& application) noexcept;

void WaitForApplicationExit(const fs::path& application, bool force_after_grace);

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
#else
inline bool IsUpdateShutdownSignaled(const fs::path&) noexcept { return false; }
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
