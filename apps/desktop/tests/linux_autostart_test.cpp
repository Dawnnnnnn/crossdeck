#include <sys/stat.h>
#include <unistd.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>
#include <system_error>

#include "platform/autostart_backend.h"
#include "rd_log.h"

namespace {

bool Expect(bool condition, const char* message) {
  if (!condition) {
    std::cerr << "FAIL: " << message << '\n';
  }
  return condition;
}

std::string ReadText(const std::filesystem::path& path) {
  std::ifstream input(path);
  return std::string((std::istreambuf_iterator<char>(input)), {});
}

}  // namespace

int main() {
  namespace fs = std::filesystem;
  using namespace crossdesk::platform;

  const fs::path root =
      fs::temp_directory_path() /
      ("crossdeck-linux-autostart-test-" + std::to_string(getpid()));
  std::error_code ec;
  fs::remove_all(root, ec);
  fs::create_directories(root, ec);
  crossdesk::InitLogger(root / "logs", "linux-autostart-test");

  struct Cleanup {
    fs::path dir;
    ~Cleanup() {
      spdlog::shutdown();
      std::error_code cleanup_ec;
      // Restore permissions on any locked subdir before removal.
      chmod((dir / "locked-config").c_str(), 0700);
      fs::remove_all(dir, cleanup_ec);
    }
  } cleanup{root};

  const fs::path config_home = root / "config";
  setenv("XDG_CONFIG_HOME", config_home.c_str(), 1);
  const std::string app_name = "CrossDeckTest";
  const fs::path desktop_file = config_home / "autostart" / (app_name + ".desktop");

  bool ok = true;

  // 1. Initially disabled; DisableAutostart is idempotent when already absent.
  ok &= Expect(!IsAutostartEnabled(app_name), "initially disabled");
  ok &= Expect(DisableAutostart(app_name),
               "DisableAutostart must succeed idempotently when entry is absent");
  ok &= Expect(!IsAutostartEnabled(app_name), "still disabled after absent disable");

  // 2. Empty app name / empty executable path rejected cleanly.
  ok &= Expect(!EnableAutostart(app_name, ""),
               "EnableAutostart must reject empty executable path");
  ok &= Expect(!EnableAutostart("", "/usr/bin/crossdeck"),
               "EnableAutostart must reject empty app name");
  ok &= Expect(!IsAutostartEnabled(""), "IsAutostartEnabled must return false for empty app name");

  // 3. EnableAutostart creates entry, overwrites stale path cleanly, and DisableAutostart removes it.
  ok &= Expect(EnableAutostart(app_name, "/opt/old/crossdeck"),
               "EnableAutostart must create desktop entry");
  ok &= Expect(IsAutostartEnabled(app_name), "enabled after EnableAutostart");
  ok &= Expect(ReadText(desktop_file).find("Exec=\"/opt/old/crossdeck\" --autostart") !=
                   std::string::npos,
               "desktop entry must contain initial executable");

  ok &= Expect(EnableAutostart(app_name, "/usr/bin/crossdeck"),
               "EnableAutostart must overwrite existing desktop entry with new path");
  ok &= Expect(IsAutostartEnabled(app_name), "enabled after path update");
  ok &= Expect(ReadText(desktop_file).find("Exec=\"/usr/bin/crossdeck\" --autostart") !=
                   std::string::npos,
               "desktop entry must reflect updated executable");

  ok &= Expect(DisableAutostart(app_name), "DisableAutostart removes existing entry");
  ok &= Expect(!IsAutostartEnabled(app_name), "disabled after removal");
  ok &= Expect(DisableAutostart(app_name),
               "second DisableAutostart must succeed idempotently");

  // 4. IsAutostartEnabled must never throw on dangling symlink or inaccessible parent.
  fs::create_directories(desktop_file.parent_path(), ec);
  fs::create_symlink(root / "nonexistent-target.desktop", desktop_file, ec);
  ok &= Expect(!ec, "create dangling symlink fixture");
  bool threw = false;
  bool symlink_enabled = true;
  try {
    symlink_enabled = IsAutostartEnabled(app_name);
  } catch (...) {
    threw = true;
  }
  ok &= Expect(!threw && !symlink_enabled,
               "IsAutostartEnabled must return false without throwing on dangling symlink");
  fs::remove(desktop_file, ec);

  // Test permission-denied parent directory when running non-root.
  if (geteuid() != 0) {
    const fs::path locked = root / "locked-config";
    fs::create_directories(locked / "autostart", ec);
    ok &= Expect(chmod(locked.c_str(), 0000) == 0, "chmod 0000 locked config dir");
    setenv("XDG_CONFIG_HOME", locked.c_str(), 1);
    threw = false;
    bool locked_enabled = true;
    try {
      locked_enabled = IsAutostartEnabled(app_name);
    } catch (...) {
      threw = true;
    }
    ok &= Expect(!threw && !locked_enabled,
                 "IsAutostartEnabled must return false without throwing on EACCES parent");
    ok &= Expect(!DisableAutostart(app_name),
                 "DisableAutostart must return false on EACCES error");
    chmod(locked.c_str(), 0700);
    setenv("XDG_CONFIG_HOME", config_home.c_str(), 1);
  }

  // 5. MigrateLegacyAutostart succeeds cleanly when entry is absent or belongs to another executable.
  ok &= Expect(MigrateLegacyAutostart(app_name),
               "MigrateLegacyAutostart succeeds when entry is absent");
  ok &= Expect(EnableAutostart(app_name, "/opt/other/custom-app"),
               "create unrelated desktop entry");
  const std::string before_migrate = ReadText(desktop_file);
  ok &= Expect(MigrateLegacyAutostart(app_name) &&
                   ReadText(desktop_file) == before_migrate,
               "MigrateLegacyAutostart must leave unrelated custom entries untouched");

  if (ok) {
    std::cout << "PASS: linux autostart tests\n";
  }
  return ok ? 0 : 1;
}
