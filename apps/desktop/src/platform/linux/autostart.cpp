#include "platform/autostart_backend.h"

#include <limits.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>

#include "rd_log.h"

namespace crossdesk::platform {
namespace {

constexpr const char* kInstalledExecutable = "/usr/lib/crossdeck/crossdeck-bin";
constexpr const char* kInstalledLauncher = "/usr/bin/crossdeck";

std::string LoginCommand(const std::string& executable) {
  std::string command = "Exec=\"";
  for (char c : executable) {
    // Desktop files unescape string values before parsing quoted Exec arguments.
    switch (c) {
      case '\\': command += "\\\\\\\\"; break;
      case '"': case '$': case '`': command += "\\\\"; command += c; break;
      case '%': command += "%%"; break;
      case '\n': command += "\\n"; break;
      case '\r': command += "\\r"; break;
      case '\t': command += "\\t"; break;
      default: command += c;
    }
  }
  return command + "\" --autostart";
}

std::filesystem::path AutostartPath(const std::string& app_name) {
  if (app_name.empty()) return {};
  const char* config = std::getenv("XDG_CONFIG_HOME");
  if (config && *config) return std::filesystem::path(config) / "autostart" / (app_name + ".desktop");
  const char* home = std::getenv("HOME");
  if (!home || !home[0]) return {};
  return std::filesystem::path(home) / ".config" / "autostart" /
         (app_name + ".desktop");
}

bool WriteDesktopEntry(const std::filesystem::path& path,
                       const std::string& contents) {
  // In particular, a failed migration must leave the previous entry intact.
  std::string temporary = path.string() + ".XXXXXX";
  const int fd = mkstemp(temporary.data());
  if (fd < 0) {
    const int err = errno;
    LOG_ERROR("Cannot create temporary Linux autostart entry '{}': {} ({})",
              temporary, std::strerror(err), err);
    return false;
  }
  std::FILE* file = fdopen(fd, "w");
  if (!file) {
    const int err = errno;
    close(fd);
    std::remove(temporary.c_str());
    LOG_ERROR("Cannot open temporary Linux autostart entry '{}': {} ({})",
              temporary, std::strerror(err), err);
    return false;
  }
  const bool written =
      std::fwrite(contents.data(), 1, contents.size(), file) == contents.size();
  const int write_err = written ? 0 : errno;
  const bool closed = std::fclose(file) == 0;
  const int close_err = closed ? 0 : errno;
  if (written && closed && std::rename(temporary.c_str(), path.c_str()) == 0)
    return true;
  const int err = !written ? write_err : (!closed ? close_err : errno);
  std::remove(temporary.c_str());
  LOG_ERROR("Cannot persist Linux autostart entry '{}': {} ({})",
            path.string(), std::strerror(err), err);
  return false;
}

}  // namespace

std::string GetAutostartExecutablePath() {
  char path[PATH_MAX] = {};
  const ssize_t count = readlink("/proc/self/exe", path, sizeof(path) - 1);
  if (count <= 0 || count >= static_cast<ssize_t>(sizeof(path) - 1)) return {};
  const std::string executable(path, static_cast<size_t>(count));
  // The deb launcher sets LD_LIBRARY_PATH for the private Slint runtime.
  // /proc/self/exe resolves to its exec() target and loses that setup.
  if (executable == kInstalledExecutable && access(kInstalledLauncher, X_OK) == 0)
    return kInstalledLauncher;
  return executable;
}

bool EnableAutostart(const std::string& app_name,
                     const std::string& executable_path) {
  if (executable_path.empty()) {
    LOG_ERROR("Cannot enable Linux autostart: executable path is empty");
    return false;
  }
  const std::filesystem::path path = AutostartPath(app_name);
  if (path.empty()) {
    LOG_ERROR("Cannot enable Linux autostart: XDG_CONFIG_HOME/HOME is unavailable");
    return false;
  }

  std::error_code error;
  std::filesystem::create_directories(path.parent_path(), error);
  if (error) {
    LOG_ERROR("Cannot create Linux autostart directory '{}': {} ({})",
              path.parent_path().string(), error.message(), error.value());
    return false;
  }

  return WriteDesktopEntry(path,
      "[Desktop Entry]\n"
      "Type=Application\n" + LoginCommand(executable_path) + "\n"
      "Hidden=false\n"
      "NoDisplay=false\n"
      "X-GNOME-Autostart-enabled=true\n"
      "Terminal=false\n"
      "StartupNotify=false\n"
      "Name=" + app_name + "\n");
}

bool MigrateLegacyAutostart(const std::string& app_name) {
  const auto launcher = GetAutostartExecutablePath();
  if (launcher.empty()) {
    LOG_ERROR("Cannot migrate Linux autostart: executable path is unavailable");
    return false;
  }
  const std::filesystem::path path = AutostartPath(app_name);
  if (path.empty()) {
    LOG_ERROR("Cannot migrate Linux autostart: XDG_CONFIG_HOME/HOME is unavailable");
    return false;
  }
  std::error_code error;
  const bool exists = std::filesystem::exists(path, error);
  if (error) {
    LOG_ERROR("Cannot inspect Linux autostart entry '{}': {} ({})",
              path.string(), error.message(), error.value());
    return false;
  }
  if (!exists) return true;
  if (!std::filesystem::is_regular_file(path, error) || error) {
    LOG_ERROR("Cannot migrate non-regular Linux autostart entry '{}'{}",
              path.string(), error ? (": " + error.message()) : "");
    return false;
  }

  std::ifstream file(path);
  if (!file.is_open()) {
    LOG_ERROR("Cannot open Linux autostart entry '{}' for migration", path.string());
    return false;
  }
  std::string contents((std::istreambuf_iterator<char>(file)), {});
  if (file.bad()) {
    LOG_ERROR("Cannot read Linux autostart entry '{}' for migration", path.string());
    return false;
  }
  file.close();

  bool desktop_entry = false;
  for (size_t start = 0; start < contents.size();) {
    const size_t newline = contents.find('\n', start);
    const size_t end = newline == std::string::npos ? contents.size() : newline;
    size_t line_end = end;
    if (line_end > start && contents[line_end - 1] == '\r') --line_end;
    const std::string line = contents.substr(start, line_end - start);
    if (!line.empty() && line.front() == '[')
      desktop_entry = line == "[Desktop Entry]";
    if (desktop_entry && line.rfind("Exec=", 0) == 0) {
      const std::string command = "Exec=" + launcher;
      const std::string marked = LoginCommand(launcher);
      if (line == marked) return true;
      if (line == command ||
          (launcher == kInstalledLauncher && line == std::string("Exec=") + kInstalledExecutable)) {
        // Preserve Hidden, desktop restrictions and all other user settings.
        contents.replace(start, line_end - start, marked);
        return WriteDesktopEntry(path, contents);
      }
    }
    start = end == contents.size() ? end : end + 1;
  }
  return true;  // Leave custom commands and other installations alone.
}

bool DisableAutostart(const std::string& app_name) {
  const std::filesystem::path path = AutostartPath(app_name);
  if (path.empty()) {
    LOG_ERROR("Cannot disable Linux autostart: XDG_CONFIG_HOME/HOME is unavailable");
    return false;
  }
  std::error_code error;
  std::filesystem::remove(path, error);
  if (error) {
    LOG_ERROR("Cannot remove Linux autostart entry '{}': {} ({})",
              path.string(), error.message(), error.value());
    return false;
  }
  return true;
}

bool IsAutostartEnabled(const std::string& app_name) {
  const std::filesystem::path path = AutostartPath(app_name);
  if (path.empty()) return false;
  std::error_code error;
  const bool enabled = std::filesystem::is_regular_file(path, error);
  if (error && error != std::errc::no_such_file_or_directory &&
      error != std::errc::not_a_directory) {
    LOG_ERROR("Cannot inspect Linux autostart entry '{}': {} ({})",
              path.string(), error.message(), error.value());
  }
  return !error && enabled;
}

}  // namespace crossdesk::platform
