#include "updater/update_platform.h"

#include <unistd.h>
#include <sys/stat.h>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <stdexcept>
#include <thread>

namespace crossdesk::updater {
namespace {
bool VerifiedInstallation(const fs::path& application, const std::string& name,
                          const std::string& version) {
  std::string status;
  const char* format = "--showformat=${db:Status-Status} ${db:Status-Eflag} ${Version}";
  if (Run("/usr/bin/dpkg-query", {"--show", format, name}, &status) != 0 ||
      status != "installed ok " + version) return false;

  // dpkg --verify reports differences on stdout even when it returns zero.
  // Require checksum coverage, including the exact private Slint runtime,
  // since older dpkg versions can skip missing files.
  std::string sums, differences;
  if (Run("/usr/bin/dpkg-query", {"--control-show", name, "md5sums"}, &sums) != 0 ||
      Run("/usr/bin/dpkg", {"--verify", name}, &differences) != 0 || !differences.empty())
    return false;
  for (const auto& path : {fs::path("/usr/bin/crossdeck"), application, HelperPath(application)}) {
    if (sums.find("  " + path.relative_path().string() + "\n") == std::string::npos ||
        !InstalledExecutable(path)) return false;
  }
  std::istringstream files(sums);
  std::string checksum, relative;
  while (files >> checksum >> relative) {
    if (relative.rfind("usr/lib/crossdeck/libslint_cpp", 0) != 0) continue;
    const auto library = fs::path("/") / relative;
    const auto info = fs::symlink_status(library);
    return library.parent_path() == application.parent_path() && fs::is_regular_file(info) &&
           (info.permissions() & fs::perms::others_read) != fs::perms::none &&
           fs::file_size(library) > 0;
  }
  return false;
}

std::vector<std::string> HeadlessArguments(const std::vector<std::string>& arguments) {
  std::vector<std::string> result;
  for (std::size_t i = 0; i < arguments.size(); ++i) {
    const auto& argument = arguments[i];
    if (argument == "--headless" || argument == "--no-headless") {
      result.push_back(argument);
    } else if (argument == "--headless-display" || argument == "--headless-size" ||
               argument == "--headless-session") {
      if (i + 1 == arguments.size() || arguments[i + 1].empty() ||
          arguments[i + 1].rfind("--", 0) == 0)
        throw std::runtime_error("Missing headless restart argument");
      result.push_back(argument);
      result.push_back(arguments[++i]);
    }
    // Internal modes such as --child must never replace a normal restart.
  }
  return result;
}
}  // namespace

fs::path ExecutablePath() { return fs::read_symlink("/proc/self/exe"); }
bool SupportedInstallation(const fs::path& application) {
  return application == fs::path("/usr/lib/crossdeck/crossdeck-bin") &&
         !PlatformKey(application).empty() && fs::is_regular_file(HelperPath(application)) &&
         access("/usr/bin/pkexec", X_OK) == 0 && access("/usr/bin/apt-get", X_OK) == 0;
}
int RunElevated(const fs::path& executable, const fs::path& job) {
  return Run("/usr/bin/pkexec", {executable.string(), "--install", job.string()});
}
void WaitForApplicationExit(const fs::path& application) {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(45);
  do {
    bool running = false;
    for (const auto& entry : fs::directory_iterator("/proc")) {
      const auto name = entry.path().filename().string();
      if (name.empty() || name.find_first_not_of("0123456789") != std::string::npos) continue;
      std::error_code error;
      const auto executable = fs::read_symlink(entry.path() / "exe", error);
      if (!error && executable == application) running = true;
      // Fail closed when a matching process cannot be inspected. A disappeared
      // process has no comm file and does not block installation.
      if (error) {
        std::ifstream comm(entry.path() / "comm");
        std::string process_name;
        std::getline(comm, process_name);
        if (process_name == "crossdeck-bin") running = true;
      }
    }
    if (!running) return;
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
  } while (std::chrono::steady_clock::now() < deadline);
  throw std::runtime_error("CrossDeck is still running; stop other sessions or its supervisor and retry");
}
InstallResult InstallPackage(const fs::path& package, const fs::path& application,
                             const Artifact& artifact) {
  if (PlatformKey(application) != artifact.platform) return InstallResult::kRepairRequired;
  const auto name = artifact.platform.find("-virtual-desktop-xfce") != std::string::npos
      ? "crossdeck-virtual-desktop-xfce" : "crossdeck";
  // No shell and no automatic dependency removal. apt owns dpkg locking and
  // dependency resolution; a busy/broken package manager is reported as failure.
  setenv("DEBIAN_FRONTEND", "noninteractive", 1);
  const int code = Run("/usr/bin/apt-get", {"install", "--yes", "--no-remove",
                         "-o", "Dpkg::Options::=--force-confold", package.string()});
  if (PlatformKey(application) != artifact.platform) return InstallResult::kRepairRequired;
  if (VerifiedInstallation(application, name, artifact.version))
    return code == 0 ? InstallResult::kInstalled : InstallResult::kVerifiedAfterFailure;
  auto previous = BuildVersion();
  if (!previous.empty() && previous.front() == 'v') previous.erase(0, 1);
  return VerifiedInstallation(application, name, previous)
      ? InstallResult::kVerifiedAfterFailure : InstallResult::kRepairRequired;
}
void NotifyRepairRequired(const std::string& message) {
  if (access("/usr/bin/zenity", X_OK) == 0)
    Launch("/usr/bin/zenity", {"--error", "--title=CrossDeck", "--text", message});
  else if (access("/usr/bin/notify-send", X_OK) == 0)
    Launch("/usr/bin/notify-send", {"--urgency=critical", "CrossDeck", message});
}
std::vector<std::string> RestartArguments() {
  // The built-in headless supervisor forks the GUI without exec, so procfs
  // still contains its original display/session options in the GUI process.
  std::istringstream command_line(ReadText("/proc/self/cmdline", 32768));
  std::string argument;
  std::getline(command_line, argument, '\0');  // Executable name.
  std::vector<std::string> arguments;
  while (std::getline(command_line, argument, '\0')) arguments.push_back(argument);
  return HeadlessArguments(arguments);
}
void Restart(const fs::path&, const std::vector<std::string>& arguments) {
  Launch("/usr/bin/crossdeck", HeadlessArguments(arguments));
}

namespace {

std::string ReadEnvString(const char* name) {
  const char* value = std::getenv(name);
  return value ? std::string(value) : std::string{};
}

bool HasHeadlessCmdlineFlag() {
  try {
    const auto args = RestartArguments();
    bool headless = false;
    for (const auto& arg : args) {
      if (arg == "--headless") headless = true;
      else if (arg == "--no-headless") headless = false;
    }
    return headless;
  } catch (const std::exception&) {
    return false;
  }
}

bool IsKnownPolkitAgentComm(std::string_view comm) noexcept {
  // /proc/<pid>/comm is truncated to 15 chars by the Linux kernel.
  constexpr const char* kPrefixes[] = {
      "gnome-shell",
      "cinnamon",
      "polkit-gnome",
      "polkit-kde",
      "polkit-mate",
      "lxqt-policykit",
      "lxpolkit",
      "xfce-polkit",
      "hyprpolkitagent",
      "pantheon-agent",
      "ukui-polkit",
      "dde-polkit",
      "polkit-dumb",
      "mate-polkit",
      "cosmic-osd",
  };
  for (const char* prefix : kPrefixes) {
    const std::string_view p(prefix);
    if (comm.size() >= p.size() && comm.substr(0, p.size()) == p) return true;
  }
  return false;
}

bool DetectRunningPolkitAgent() {
  std::error_code ec;
  for (const auto& entry : fs::directory_iterator("/proc", ec)) {
    if (ec) break;
    const auto name = entry.path().filename().string();
    if (name.empty() || name.find_first_not_of("0123456789") != std::string::npos) continue;
    std::ifstream comm_file(entry.path() / "comm");
    std::string comm;
    if (std::getline(comm_file, comm) && IsKnownPolkitAgentComm(comm)) {
      return true;
    }
  }
  return false;
}

}  // namespace

RemoteUpdateCapability QueryRemoteUpdateCapabilityForBuild(bool portable_build) {
  RemoteUpdateCapability cap;
  if (portable_build) {
    cap.reason = "portable_build";
    return cap;
  }
  if (PublicKey().size() != 64) {
    cap.reason = "update_key_unavailable";
    return cap;
  }
  try {
    if (!SupportedInstallation(ExecutablePath())) {
      cap.reason = "unsupported_installation";
      return cap;
    }
  } catch (const std::exception&) {
    cap.reason = "unsupported_installation";
    return cap;
  }

  LinuxDesktopEnvironmentProbe probe;
  probe.headless_flag = HasHeadlessCmdlineFlag();
  probe.display = ReadEnvString("DISPLAY");
  probe.wayland_display = ReadEnvString("WAYLAND_DISPLAY");
  probe.xdg_session_type = ReadEnvString("XDG_SESSION_TYPE");
  probe.xdg_current_desktop = ReadEnvString("XDG_CURRENT_DESKTOP");
  probe.ssh_tty = ReadEnvString("SSH_TTY");
  probe.ssh_connection = ReadEnvString("SSH_CONNECTION");
  probe.has_polkit_agent_process = DetectRunningPolkitAgent();

  if (!HasLinuxGraphicalPolkitEnvironment(probe)) {
    cap.supported = false;
    cap.silent_capable = false;
    cap.requires_local_auth = false;
    cap.reason = "non_interactive_elevation";
    return cap;
  }

  cap.supported = true;
  cap.silent_capable = false;
  cap.requires_local_auth = true;
  cap.reason = "polkit_auth_required";
  return cap;
}
}  // namespace crossdesk::updater
