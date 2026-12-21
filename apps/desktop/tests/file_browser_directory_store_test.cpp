#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <system_error>

#ifndef _WIN32
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "features/file_transfer/file_browser_directory_store.h"

namespace {

namespace fs = std::filesystem;

bool Expect(bool condition, const char* message) {
  if (condition) return true;
  std::cerr << "FAIL: " << message << '\n';
  return false;
}

struct TempDirGuard {
  fs::path root;
  explicit TempDirGuard(const std::string& name) {
    root = fs::temp_directory_path() / name;
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(root, ec);
  }
  ~TempDirGuard() {
    std::error_code ec;
    // Restore permissions on any chmod-000/0555 test dirs before removal.
    for (const auto& entry : fs::recursive_directory_iterator(
             root, fs::directory_options::skip_permission_denied, ec)) {
      std::error_code perm_ec;
      fs::permissions(entry.path(), fs::perms::owner_all,
                      fs::perm_options::add, perm_ec);
    }
    fs::remove_all(root, ec);
  }
};

bool TestPerDeviceAndGlobalPersistence() {
  bool ok = true;
  TempDirGuard guard("crossdeck-file-browser-dir-store-persist");
  const auto cache_dir = guard.root / "cache";
  const auto store_file = cache_dir / crossdesk::FileBrowserDirectoryStore::kFileName;
  const auto dir_a = guard.root / "local_a";
  const auto dir_b = guard.root / "local_b";
  fs::create_directories(dir_a);
  fs::create_directories(dir_b);

  const auto canon_a = crossdesk::PathToUtf8(fs::canonical(dir_a));
  const auto canon_b = crossdesk::PathToUtf8(fs::canonical(dir_b));

  {
    crossdesk::FileBrowserDirectoryStore store;
    ok &= Expect(store.Load(store_file), "loading missing store file must succeed");
    ok &= Expect(store.RememberDirectory("dev-win", false, canon_a),
                 "remembering local dir for dev-win must succeed");
    ok &= Expect(store.RememberDirectory("dev-win", true, "C:\\Users\\Alice\\Downloads"),
                 "remembering Windows remote dir for dev-win must succeed");
    ok &= Expect(store.RememberDirectory("dev-mac", false, canon_b),
                 "remembering local dir for dev-mac must succeed");
    ok &= Expect(store.RememberDirectory("dev-mac", true, "/Users/bob/Desktop"),
                 "remembering macOS remote dir for dev-mac must succeed");
  }

#ifndef _WIN32
  {
    struct stat st{};
    ok &= Expect(lstat(store_file.c_str(), &st) == 0 && S_ISREG(st.st_mode),
                 "store file must be a regular file");
    ok &= Expect((st.st_mode & 0777) == 0600,
                 "store file must be written atomically with mode 0600");
  }
#endif

  // Reload from disk and verify device isolation + fallback chain.
  {
    crossdesk::FileBrowserDirectoryStore reloaded;
    ok &= Expect(reloaded.Load(store_file), "reloading persisted store must succeed");
    ok &= Expect(reloaded.ResolveInitialLocalDirectory("dev-win") == canon_a,
                 "dev-win must restore its own remembered local directory");
    ok &= Expect(reloaded.ResolveInitialLocalDirectory("dev-mac") == canon_b,
                 "dev-mac must restore its own remembered local directory");
    ok &= Expect(reloaded.ResolveLastLocalDirectory() == canon_b,
                 "global last_local_dir must track most recent local directory");
    // Unseen device falls back to global last_local_dir, NEVER remote_dir.
    ok &= Expect(reloaded.ResolveInitialLocalDirectory("dev-new") == canon_b,
                 "new device local directory must fall back to last_local_dir");
    ok &= Expect(reloaded.ResolveInitialRemoteDirectory("dev-win") == "C:\\Users\\Alice\\Downloads",
                 "dev-win remote path must persist verbatim");
    ok &= Expect(reloaded.ResolveInitialRemoteDirectory("dev-mac") == "/Users/bob/Desktop",
                 "dev-mac remote path must persist verbatim");
    ok &= Expect(reloaded.ResolveInitialRemoteDirectory("dev-new").empty(),
                 "remote directory must NEVER leak across devices");
  }

  // Delete dev-win's local directory -> falls back to global last_local_dir (dir_b).
  fs::remove_all(dir_a);
  {
    crossdesk::FileBrowserDirectoryStore reloaded;
    ok &= Expect(reloaded.Load(store_file), "reload after deleting dir_a must succeed");
    ok &= Expect(reloaded.ResolveInitialLocalDirectory("dev-win") == canon_b,
                 "deleted device local dir must fall back to existing global last_local_dir");
  }

  // Delete dir_b as well -> both device and global fall back to "" (default Home).
  fs::remove_all(dir_b);
  {
    crossdesk::FileBrowserDirectoryStore reloaded;
    ok &= Expect(reloaded.Load(store_file), "reload after deleting dir_b must succeed");
    ok &= Expect(reloaded.ResolveInitialLocalDirectory("dev-win").empty(),
                 "when both device and global dirs disappear, must fall back to default");
    ok &= Expect(reloaded.ResolveLastLocalDirectory().empty(),
                 "deleted last_local_dir must fall back to empty default");
    ok &= Expect(reloaded.ClearDirectory("dev-win", true),
                 "clearing invalidated remote dir must succeed");
    ok &= Expect(reloaded.ResolveInitialRemoteDirectory("dev-win").empty(),
                 "cleared remote dir must be empty");
    ok &= Expect(reloaded.ResolveInitialRemoteDirectory("dev-mac") == "/Users/bob/Desktop",
                 "clearing dev-win must not affect dev-mac");
  }
  return ok;
}

bool TestSecurityBoundariesAndValidation() {
  using Store = crossdesk::FileBrowserDirectoryStore;
  bool ok = true;
  TempDirGuard guard("crossdeck-file-browser-dir-store-sec");
  const auto cache_dir = guard.root / "cache";
  const auto store_file = cache_dir / Store::kFileName;
  const auto valid_dir = guard.root / "valid_dir";
  const auto dotdot_name_dir = guard.root / "my..folder";
  const auto regular_file = guard.root / "plain.txt";
  const auto good_link = guard.root / "link_to_valid";
  const auto dangling_link = guard.root / "dangling_link";
  const auto file_link = guard.root / "link_to_file";
  fs::create_directories(valid_dir);
  fs::create_directories(dotdot_name_dir);
  {
    std::ofstream out(regular_file);
    out << "hello";
  }
  fs::create_directory_symlink(valid_dir, good_link);
  fs::create_directory_symlink(guard.root / "missing_target", dangling_link);
  fs::create_symlink(regular_file, file_link);

  const auto canon_valid = crossdesk::PathToUtf8(fs::canonical(valid_dir));
  const auto canon_dotdot_name = crossdesk::PathToUtf8(fs::canonical(dotdot_name_dir));

  // 1. Valid directory, double-dot-in-filename, and symlink resolution.
  ok &= Expect(Store::ValidateExistingLocalDirectory(canon_valid) == canon_valid,
               "valid absolute directory must pass");
  ok &= Expect(Store::ValidateExistingLocalDirectory(canon_dotdot_name) == canon_dotdot_name,
               "folder name containing '..' substring must be allowed");
  ok &= Expect(Store::ValidateExistingLocalDirectory(crossdesk::PathToUtf8(good_link)) == canon_valid,
               "valid directory symlink must resolve to canonical directory");
  ok &= Expect(Store::ValidateExistingLocalDirectory(crossdesk::PathToUtf8(dangling_link)).empty(),
               "dangling symlink must be rejected");
  ok &= Expect(Store::ValidateExistingLocalDirectory(crossdesk::PathToUtf8(file_link)).empty(),
               "symlink to regular file must be rejected");
  ok &= Expect(Store::ValidateExistingLocalDirectory(crossdesk::PathToUtf8(regular_file)).empty(),
               "regular file must be rejected as directory");

  // 2. Reject @roots, relative paths, '..' segments, NUL, control chars, >4096 bytes.
  ok &= Expect(!Store::IsValidStoredPath(""), "empty path must be rejected");
  ok &= Expect(!Store::IsValidStoredPath("@roots"), "@roots virtual path must be rejected");
  ok &= Expect(!Store::IsValidStoredPath("@roots/sub"), "@roots child must be rejected");
  ok &= Expect(!Store::IsValidRemotePath("relative/path"), "relative remote path must be rejected");
  ok &= Expect(!Store::IsValidRemotePath("C:relative"), "drive-relative Windows path must be rejected");
  ok &= Expect(!Store::IsValidRemotePath("/tmp/../etc"), "POSIX '..' segment must be rejected");
  ok &= Expect(!Store::IsValidRemotePath("C:\\Users\\..\\Windows"), "Windows '..' segment must be rejected");
  ok &= Expect(!Store::IsValidRemotePath("\\\\server\\"), "UNC without share must be rejected");
  ok &= Expect(Store::IsValidRemotePath("\\\\server\\share\\folder"), "valid UNC path must pass");
  ok &= Expect(Store::IsValidRemotePath("C:\\"), "Windows drive root must pass");
  ok &= Expect(Store::IsValidRemotePath("/"), "POSIX root must pass");
  ok &= Expect(Store::ValidateExistingLocalDirectory("relative_dir").empty(),
               "relative local path must be rejected");
  ok &= Expect(Store::ValidateExistingLocalDirectory(canon_valid + "/../valid_dir").empty(),
               "local path with '..' traversal segment must be rejected");

  std::string with_nul = canon_valid;
  with_nul.push_back('\0');
  with_nul += "extra";
  ok &= Expect(!Store::IsValidStoredPath(with_nul), "embedded NUL must be rejected");
  ok &= Expect(!Store::IsValidStoredPath(canon_valid + "\n"), "newline control char must be rejected");
  ok &= Expect(!Store::IsValidStoredPath(std::string(Store::kMaxPathLength + 1, 'a')),
               "path exceeding 4096 bytes must be rejected");

  // 3. Unreadable & read-only directory checks (POSIX non-root).
#ifndef _WIN32
  if (geteuid() != 0) {
    const auto unreadable_dir = guard.root / "chmod_000";
    const auto readonly_dir = guard.root / "chmod_555";
    fs::create_directories(unreadable_dir);
    fs::create_directories(readonly_dir);
    chmod(unreadable_dir.c_str(), 0000);
    chmod(readonly_dir.c_str(), 0555);

    ok &= Expect(Store::ValidateExistingLocalDirectory(
                     crossdesk::PathToUtf8(unreadable_dir)).empty(),
                 "unreadable (0000) directory must be rejected");
    ok &= Expect(Store::ResolveExistingLocalDirectory(
                     crossdesk::PathToUtf8(unreadable_dir), canon_valid) == canon_valid,
                 "unreadable preferred dir must fall back to readable fallback");
    ok &= Expect(!Store::IsWritableLocalDirectory(readonly_dir),
                 "read-only (0555) directory must fail writability probe");
    fs::path writable_canon;
    ok &= Expect(Store::IsWritableLocalDirectory(valid_dir, &writable_canon) &&
                     writable_canon == fs::canonical(valid_dir),
                 "writable directory must pass writability probe and clean up probe file");
    ok &= Expect(fs::is_empty(valid_dir),
                 "writability probe must not leave behind temporary probe files");

    chmod(unreadable_dir.c_str(), 0700);
    chmod(readonly_dir.c_str(), 0755);
  }
#endif

  // 4. Corrupt JSON, wrong version, excessive depth, and bad permissions fail safely.
  crossdesk::private_file::EnsureDirectory(cache_dir, true);
  {
    crossdesk::private_file::Write(store_file, "{not valid json");
    Store store;
    ok &= Expect(!store.Load(store_file), "corrupt JSON must return false safely");
    ok &= Expect(store.ResolveLastLocalDirectory().empty(),
                 "corrupt JSON must leave store empty");
  }
  {
    crossdesk::private_file::Write(store_file, R"({"version":99,"last_local_dir":"/tmp"})");
    Store store;
    ok &= Expect(!store.Load(store_file), "unsupported version must be rejected");
  }
  {
    std::string deep(40, '[');
    deep += std::string(40, ']');
    crossdesk::private_file::Write(store_file, deep);
    Store store;
    ok &= Expect(!store.Load(store_file), "overly deep JSON must be rejected");
  }
  {
    // Poisoned JSON with mixed valid/invalid entries keeps only sanitized entries.
    const std::string mixed =
        std::string(R"({"version":1,"last_local_dir":"@roots","devices":{)") +
        R"("bad\nkey":{"local_dir":")" + canon_valid + R"("},)" +
        R"("dev-ok":{"local_dir":"relative/dir","remote_dir":"@roots"},)" +
        R"("dev-good":{"local_dir":")" + canon_valid + R"(","remote_dir":"/opt/data"}}})";
    crossdesk::private_file::Write(store_file, mixed);
    Store store;
    ok &= Expect(store.Load(store_file), "sanitized mixed JSON must load");
    ok &= Expect(store.ResolveLastLocalDirectory().empty(),
                 "@roots in last_local_dir must be discarded");
    ok &= Expect(store.ResolveInitialRemoteDirectory("dev-ok").empty(),
                 "@roots remote_dir must be discarded");
    ok &= Expect(store.ResolveInitialLocalDirectory("dev-good") == canon_valid,
                 "valid device local_dir must survive sanitization");
    ok &= Expect(store.ResolveInitialRemoteDirectory("dev-good") == "/opt/data",
                 "valid device remote_dir must survive sanitization");
  }
#ifndef _WIN32
  {
    // World-readable file (0644) must be rejected by private_file::Read.
    chmod(store_file.c_str(), 0644);
    Store store;
    ok &= Expect(!store.Load(store_file), "non-0600 store file must be rejected");
    // Re-writing via RememberDirectory atomically replaces with clean 0600 file.
    ok &= Expect(store.RememberDirectory("dev-recover", false, canon_valid),
                 "atomic save must recover from rejected file");
    struct stat st{};
    ok &= Expect(lstat(store_file.c_str(), &st) == 0 && (st.st_mode & 0777) == 0600,
                 "recovered store file must have mode 0600");
  }
#endif

  // 5. Device cap & 64 KiB store byte cap enforcement via LRU eviction.
  {
    Store store;
    ok &= Expect(store.Load(cache_dir / "capped_store.json"), "load capped store");
    for (int i = 0; i < 270; ++i) {
      const std::string key = "device-" + std::to_string(i);
      const std::string remote = "/srv/remote/path/" + std::to_string(i);
      ok &= Expect(store.RememberDirectory(key, true, remote),
                   "remembering device within cap must succeed");
    }
    const auto capped_path = cache_dir / "capped_store.json";
    ok &= Expect(fs::file_size(capped_path) <= Store::kMaxStoreBytes,
                 "persisted store must stay <= 64 KiB private_file limit");
    Store reloaded;
    ok &= Expect(reloaded.Load(capped_path), "capped store must reload cleanly");
    ok &= Expect(reloaded.ResolveInitialRemoteDirectory("device-0").empty(),
                 "oldest device must be evicted once cap > 256 is exceeded");
    ok &= Expect(reloaded.ResolveInitialRemoteDirectory("device-269") == "/srv/remote/path/269",
                 "newest device must be preserved after eviction");
  }

  return ok;
}

}  // namespace

int main() {
  bool ok = true;
  ok &= TestPerDeviceAndGlobalPersistence();
  ok &= TestSecurityBoundariesAndValidation();
  if (!ok) {
    std::cerr << "file_browser_directory_store_test FAILED\n";
    return 1;
  }
  std::cout << "ALL file_browser_directory_store_test checks passed.\n";
  return 0;
}
