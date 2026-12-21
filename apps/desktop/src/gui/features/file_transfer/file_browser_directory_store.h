/*
 * Copyright (c) 2026 CrossDeck Contributors, All Rights Reserved.
 */

#ifndef CROSSDESK_GUI_FILE_BROWSER_DIRECTORY_STORE_H_
#define CROSSDESK_GUI_FILE_BROWSER_DIRECTORY_STORE_H_

#include <bounded_json.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#include <sys/stat.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

#include "common/filesystem_utf8.h"
#include "common/private_file.h"

namespace crossdesk {

// Stores per-device and global last-opened file browser directories on disk
// with 0600 atomic replacement and strict path/existence validation.
class FileBrowserDirectoryStore {
 public:
  static constexpr const char* kFileName = "file_browser_dirs.json";
  // Must stay <= private_file::Read's 64 KiB cap so persisted files always reload.
  static constexpr size_t kMaxStoreBytes = 64 * 1024;
  static constexpr size_t kMaxDevices = 256;
  static constexpr size_t kMaxPathLength = 4096;
  static constexpr size_t kMaxDeviceKeyLength = 256;

  struct DeviceDirectories {
    std::string local_dir;
    std::string remote_dir;
    uint64_t updated_seq = 0;
  };

  static bool HasControlChar(std::string_view text) {
    for (char ch : text) {
      const auto byte = static_cast<unsigned char>(ch);
      if (byte < 0x20 || byte == 0x7f) return true;
    }
    return false;
  }

  static bool HasParentTraversalSegment(std::string_view path) {
    size_t pos = 0;
    while (pos <= path.size()) {
      const size_t sep = path.find_first_of("/\\", pos);
      const size_t end = (sep == std::string_view::npos) ? path.size() : sep;
      if (path.substr(pos, end - pos) == "..") return true;
      if (sep == std::string_view::npos) break;
      pos = sep + 1;
    }
    return false;
  }

  static bool IsValidDeviceKey(std::string_view key) {
    return !key.empty() && key.size() <= kMaxDeviceKeyLength &&
           !HasControlChar(key);
  }

  static bool IsValidStoredPath(std::string_view path) {
    if (path.empty() || path.size() > kMaxPathLength) return false;
    if (HasControlChar(path)) return false;
    if (path == "@roots" || path.starts_with("@roots/") ||
        path.starts_with("@roots\\")) {
      return false;
    }
    if (HasParentTraversalSegment(path)) return false;
    return true;
  }

  // Remote paths can originate from Windows, macOS, or Linux, so validate
  // syntax cross-platform without probing the local filesystem.
  static bool IsValidRemotePath(std::string_view path) {
    if (!IsValidStoredPath(path)) return false;
    if (path.front() == '/') return true;
    if (path.size() >= 3 &&
        std::isalpha(static_cast<unsigned char>(path[0])) &&
        path[1] == ':' && (path[2] == '\\' || path[2] == '/')) {
      return true;
    }
    if (path.size() >= 5 && path.starts_with("\\\\")) {
      const size_t host_end = path.find('\\', 2);
      if (host_end != std::string_view::npos && host_end > 2 &&
          host_end + 1 < path.size()) {
        return true;
      }
    }
    return false;
  }

  static std::string ValidateExistingLocalDirectory(std::string_view path) {
    if (!IsValidStoredPath(path)) return {};
    const auto input = PathFromUtf8(path);
    if (!input.is_absolute()) return {};
    std::error_code ec;
    const auto canonical = std::filesystem::canonical(input, ec);
    if (ec || !std::filesystem::is_directory(canonical, ec) || ec) return {};
    // Probe read/list permission so unreadable directories fall back cleanly.
    std::filesystem::directory_iterator probe(canonical, ec);
    if (ec) return {};
    const auto normalized = PathToUtf8(canonical);
    if (!IsValidStoredPath(normalized)) return {};
    return normalized;
  }

  static std::string ResolveExistingLocalDirectory(
      std::string_view preferred, std::string_view fallback = {}) {
    if (auto resolved = ValidateExistingLocalDirectory(preferred);
        !resolved.empty()) {
      return resolved;
    }
    if (auto resolved = ValidateExistingLocalDirectory(fallback);
        !resolved.empty()) {
      return resolved;
    }
    return {};
  }

  static bool IsWritableLocalDirectory(
      const std::filesystem::path& path,
      std::filesystem::path* canonical_out = nullptr) {
    const auto utf8 = PathToUtf8(path);
    const auto normalized = ValidateExistingLocalDirectory(utf8);
    if (normalized.empty()) return false;
    const auto canonical = PathFromUtf8(normalized);

    static std::atomic<uint64_t> counter{0};
    const auto tick = static_cast<uint64_t>(
        std::chrono::steady_clock::now().time_since_epoch().count());
    const auto tid =
        static_cast<uint64_t>(std::hash<std::thread::id>{}(std::this_thread::get_id()));
    const uint64_t nonce =
        tick ^ (tid * 0x9e3779b97f4a7c15ULL) ^
        counter.fetch_add(1, std::memory_order_relaxed);
    const auto probe =
        canonical / (".crossdesk-probe-" + std::to_string(nonce));
    bool created = false;
#ifdef _WIN32
    const int fd =
        _wopen(probe.c_str(), _O_WRONLY | _O_CREAT | _O_EXCL | _O_BINARY,
               _S_IREAD | _S_IWRITE);
    if (fd >= 0) {
      _close(fd);
      created = true;
    }
#else
    const int fd =
        open(probe.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
    if (fd >= 0) {
      close(fd);
      created = true;
    }
#endif
    if (!created) return false;
    std::error_code ec;
    std::filesystem::remove(probe, ec);
    if (canonical_out) *canonical_out = canonical;
    return true;
  }

  bool Load(const std::filesystem::path& path) {
    std::lock_guard lock(mutex_);
    path_ = path;
    loaded_ = true;
    last_local_dir_.clear();
    devices_.clear();
    next_seq_ = 1;
    if (path_.empty()) return false;

    std::error_code ec;
    if (!std::filesystem::exists(path_, ec)) {
      return !ec;
    }
    try {
      const std::string raw = private_file::Read(path_);
      const auto json = ParseBoundedJson(raw, kMaxStoreBytes);
      if (!json.is_object() || !json.contains("version") ||
          !json["version"].is_number_integer() ||
          json["version"].get<int>() != 1) {
        return false;
      }
      if (const auto last = json.find("last_local_dir");
          last != json.end() && last->is_string()) {
        const auto candidate = last->get<std::string>();
        if (IsValidStoredPath(candidate) &&
            PathFromUtf8(candidate).is_absolute()) {
          last_local_dir_ = candidate;
        }
      }
      if (const auto devs = json.find("devices");
          devs != json.end() && devs->is_object()) {
        uint64_t max_seq = 0;
        for (const auto& [key, value] : devs->items()) {
          if (!IsValidDeviceKey(key) || !value.is_object()) continue;
          DeviceDirectories entry;
          if (const auto local = value.find("local_dir");
              local != value.end() && local->is_string()) {
            const auto candidate = local->get<std::string>();
            if (IsValidStoredPath(candidate) &&
                PathFromUtf8(candidate).is_absolute()) {
              entry.local_dir = candidate;
            }
          }
          if (const auto remote = value.find("remote_dir");
              remote != value.end() && remote->is_string()) {
            const auto candidate = remote->get<std::string>();
            if (IsValidRemotePath(candidate)) {
              entry.remote_dir = candidate;
            }
          }
          if (const auto seq = value.find("updated_seq");
              seq != value.end() && seq->is_number_unsigned()) {
            entry.updated_seq = seq->get<uint64_t>();
          }
          if (entry.local_dir.empty() && entry.remote_dir.empty()) continue;
          max_seq = std::max(max_seq, entry.updated_seq);
          devices_.emplace(key, std::move(entry));
        }
        next_seq_ = max_seq + 1;
        TrimDeviceLimit(devices_);
      }
      return true;
    } catch (const std::exception&) {
      last_local_dir_.clear();
      devices_.clear();
      next_seq_ = 1;
      return false;
    }
  }

  bool Loaded() const {
    std::lock_guard lock(mutex_);
    return loaded_;
  }

  std::string ResolveInitialLocalDirectory(const std::string& device_key) const {
    std::string device_local;
    std::string global_local;
    {
      std::lock_guard lock(mutex_);
      if (IsValidDeviceKey(device_key)) {
        if (const auto it = devices_.find(device_key); it != devices_.end()) {
          device_local = it->second.local_dir;
        }
      }
      global_local = last_local_dir_;
    }
    return ResolveExistingLocalDirectory(device_local, global_local);
  }

  std::string ResolveInitialRemoteDirectory(const std::string& device_key) const {
    if (!IsValidDeviceKey(device_key)) return {};
    std::lock_guard lock(mutex_);
    const auto it = devices_.find(device_key);
    if (it == devices_.end() || !IsValidRemotePath(it->second.remote_dir)) {
      return {};
    }
    return it->second.remote_dir;
  }

  std::string ResolveLastLocalDirectory() const {
    std::string global_local;
    {
      std::lock_guard lock(mutex_);
      global_local = last_local_dir_;
    }
    return ValidateExistingLocalDirectory(global_local);
  }

  bool RememberDirectory(const std::string& device_key, bool is_remote,
                         const std::string& path) {
    std::string normalized;
    if (is_remote) {
      if (!IsValidDeviceKey(device_key) || !IsValidRemotePath(path)) {
        return false;
      }
      normalized = path;
    } else {
      normalized = ValidateExistingLocalDirectory(path);
      if (normalized.empty()) return false;
    }

    std::lock_guard lock(mutex_);
    auto updated_last = last_local_dir_;
    auto updated_devices = devices_;
    uint64_t updated_seq = next_seq_;
    bool changed = false;

    if (is_remote) {
      auto& entry = updated_devices[device_key];
      if (entry.remote_dir != normalized) {
        entry.remote_dir = normalized;
        entry.updated_seq = updated_seq++;
        changed = true;
      }
    } else {
      if (updated_last != normalized) {
        updated_last = normalized;
        changed = true;
      }
      if (IsValidDeviceKey(device_key)) {
        auto& entry = updated_devices[device_key];
        if (entry.local_dir != normalized) {
          entry.local_dir = normalized;
          entry.updated_seq = updated_seq++;
          changed = true;
        }
      }
    }

    if (!changed) return true;
    TrimDeviceLimit(updated_devices);
    if (!SaveLocked(updated_last, updated_devices)) return false;
    last_local_dir_ = std::move(updated_last);
    devices_ = std::move(updated_devices);
    next_seq_ = updated_seq;
    return true;
  }

  bool ClearDirectory(const std::string& device_key, bool is_remote) {
    std::lock_guard lock(mutex_);
    auto updated_last = last_local_dir_;
    auto updated_devices = devices_;
    bool changed = false;
    std::string cleared_local;

    if (IsValidDeviceKey(device_key)) {
      if (const auto it = updated_devices.find(device_key);
          it != updated_devices.end()) {
        if (is_remote) {
          if (!it->second.remote_dir.empty()) {
            it->second.remote_dir.clear();
            changed = true;
          }
        } else {
          if (!it->second.local_dir.empty()) {
            cleared_local = it->second.local_dir;
            it->second.local_dir.clear();
            changed = true;
          }
        }
        if (it->second.local_dir.empty() && it->second.remote_dir.empty()) {
          updated_devices.erase(it);
        }
      }
    }
    if (!is_remote && !updated_last.empty() &&
        (updated_last == cleared_local ||
         ValidateExistingLocalDirectory(updated_last).empty())) {
      updated_last.clear();
      changed = true;
    }

    if (!changed) return true;
    if (!SaveLocked(updated_last, updated_devices)) return false;
    last_local_dir_ = std::move(updated_last);
    devices_ = std::move(updated_devices);
    return true;
  }

 private:
  using DeviceMap = std::map<std::string, DeviceDirectories>;

  static void EvictOldestDevice(DeviceMap& devices) {
    if (devices.empty()) return;
    auto oldest = devices.begin();
    for (auto it = std::next(devices.begin()); it != devices.end(); ++it) {
      if (it->second.updated_seq < oldest->second.updated_seq) {
        oldest = it;
      }
    }
    devices.erase(oldest);
  }

  static void TrimDeviceLimit(DeviceMap& devices) {
    while (devices.size() > kMaxDevices) {
      EvictOldestDevice(devices);
    }
  }

  static std::string Serialize(const std::string& last_local,
                               const DeviceMap& devices) {
    nlohmann::json doc{{"version", 1}, {"devices", nlohmann::json::object()}};
    if (!last_local.empty()) {
      doc["last_local_dir"] = last_local;
    }
    auto& dev_obj = doc["devices"];
    for (const auto& [key, entry] : devices) {
      nlohmann::json item = nlohmann::json::object();
      if (!entry.local_dir.empty()) item["local_dir"] = entry.local_dir;
      if (!entry.remote_dir.empty()) item["remote_dir"] = entry.remote_dir;
      if (entry.updated_seq > 0) item["updated_seq"] = entry.updated_seq;
      dev_obj[key] = std::move(item);
    }
    return doc.dump();
  }

  bool SaveLocked(const std::string& last_local, DeviceMap& devices) const {
    if (path_.empty()) return true;
    try {
      std::string text = Serialize(last_local, devices);
      while (text.size() > kMaxStoreBytes && !devices.empty()) {
        EvictOldestDevice(devices);
        text = Serialize(last_local, devices);
      }
      if (text.size() > kMaxStoreBytes) return false;
      const auto parent = path_.parent_path();
      if (!parent.empty()) {
        private_file::EnsureDirectory(parent, true);
      }
      private_file::Write(path_, text);
      return true;
    } catch (const std::exception&) {
      return false;
    }
  }

  mutable std::mutex mutex_;
  std::filesystem::path path_;
  bool loaded_ = false;
  std::string last_local_dir_;
  DeviceMap devices_;
  uint64_t next_seq_ = 1;
};

}  // namespace crossdesk

#endif  // CROSSDESK_GUI_FILE_BROWSER_DIRECTORY_STORE_H_
