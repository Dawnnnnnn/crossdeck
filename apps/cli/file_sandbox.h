/*
 * Copyright (c) 2026 by CrossDesk contributors, All Rights Reserved.
 */

#ifndef _CROSSDESK_CLI_FILE_SANDBOX_H_
#define _CROSSDESK_CLI_FILE_SANDBOX_H_

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace crossdesk::cli {

class FileTransferSandbox {
public:
  struct Options {
    std::vector<std::string> explicit_roots;
    std::string config_dir;
    std::string home_dir;
    bool use_env = true;
  };

  FileTransferSandbox() : FileTransferSandbox(Options{}) {}

  explicit FileTransferSandbox(Options options) {
    if (!options.config_dir.empty()) {
      std::filesystem::path cfg;
      if (TryCanonicalPath(options.config_dir, false, &cfg)) {
        blocked_config_dirs_.push_back(cfg);
        auto parent = cfg.parent_path();
        auto parent_name = ToLower(PathComponentUtf8(parent.filename()));
        if (parent_name == "crossdesk" || parent_name == "crossdeck") {
          blocked_config_dirs_.push_back(parent);
        }
      }
    } else if (options.use_env) {
      std::string env_cfg;
      if (HasEnvVar("CROSSDESK_MCP_CONFIG_DIR", &env_cfg) && !env_cfg.empty()) {
        std::filesystem::path cfg;
        if (TryCanonicalPath(env_cfg, false, &cfg)) {
          blocked_config_dirs_.push_back(cfg);
          auto parent = cfg.parent_path();
          auto parent_name = ToLower(PathComponentUtf8(parent.filename()));
          if (parent_name == "crossdesk" || parent_name == "crossdeck") {
            blocked_config_dirs_.push_back(parent);
          }
        }
      }
    }

    std::vector<std::string> candidates;
    bool has_configured_roots = false;
    for (const auto &raw : options.explicit_roots) {
      auto trimmed = Trim(raw);
      if (!trimmed.empty()) {
        candidates.push_back(std::move(trimmed));
        has_configured_roots = true;
      }
    }

    if (!has_configured_roots && options.use_env) {
      std::string env_roots;
      if (HasEnvVar("CROSSDECK_MCP_FILE_ROOTS", &env_roots) ||
          HasEnvVar("CROSSDESK_MCP_FILE_ROOTS", &env_roots)) {
        has_configured_roots = true;
#ifdef _WIN32
        constexpr char kDelim = ';';
#else
        constexpr char kDelim = ':';
#endif
        std::string_view view(env_roots);
        std::size_t start = 0;
        while (start <= view.size()) {
          const auto end = view.find(kDelim, start);
          const auto piece =
              end == std::string_view::npos ? view.substr(start)
                                            : view.substr(start, end - start);
          auto trimmed = Trim(std::string(piece));
          if (!trimmed.empty()) candidates.push_back(std::move(trimmed));
          if (end == std::string_view::npos) break;
          start = end + 1;
        }
      }
    }

    if (!has_configured_roots) {
      std::string home = options.home_dir;
      if (home.empty()) home = DetectHomeDir();
      if (!home.empty()) {
        candidates.push_back(PathToUtf8(Utf8ToPath(home) / "CrossDesk-Transfers"));
      }
    }

    for (const auto &candidate : candidates) {
      std::filesystem::path canonical;
      if (!TryCanonicalPath(candidate, false, &canonical)) continue;
      if (IsFilesystemRoot(canonical)) continue;
      if (IsSensitivePath(canonical)) continue;
      if (!ContainsRoot(canonical)) {
        allowed_roots_.push_back(std::move(canonical));
      }
    }
  }

  const std::vector<std::filesystem::path> &AllowedRoots() const {
    return allowed_roots_;
  }

  bool IsSensitivePath(const std::filesystem::path &canonical_path) const {
    if (IsFilesystemRoot(canonical_path)) return true;

    for (const auto &cfg : blocked_config_dirs_) {
      if (IsSubPath(cfg, canonical_path)) return true;
    }

#ifndef _WIN32
    static const std::vector<std::filesystem::path> kPosixSystemRoots = {
        "/etc", "/proc", "/sys", "/dev", "/root", "/boot", "/run", "/var/run"};
    for (const auto &sys_root : kPosixSystemRoots) {
      if (IsSubPath(sys_root, canonical_path)) return true;
    }
#endif

    const auto segments = SplitLowerSegments(canonical_path);
    if (segments.empty()) return true;

#ifdef _WIN32
    if (segments.size() >= 2 &&
        (segments[1] == "windows" || segments[1] == "programdata")) {
      return true;
    }
#endif

    static const std::set<std::string> kSensitiveDirs = {
        ".ssh",        ".gnupg",       ".aws",       "launchagents",
        "launchdaemons", "startup",    ".crossdesk", ".crossdeck"};
    for (const auto &seg : segments) {
      if (kSensitiveDirs.count(seg)) return true;
    }

    static const std::set<std::string> kSensitiveFiles = {
        ".bashrc",     ".bash_profile", ".bash_login", ".bash_logout",
        ".profile",    ".zshrc",        ".zprofile",   ".zshenv",
        ".zlogin",     ".zlogout",      ".cshrc",      ".tcshrc",
        ".kshrc",      ".fishrc",       "config.fish"};
    if (kSensitiveFiles.count(segments.back())) return true;

    static const std::vector<std::vector<std::string>> kSensitiveSequences = {
        {".config", "autostart"},
        {".config", "crossdesk"},
        {".config", "crossdeck"},
        {".config", "fish"},
        {"library", "application support", "crossdesk"},
        {"library", "application support", "crossdeck"},
        {"appdata", "roaming", "crossdesk"},
        {"appdata", "local", "crossdesk"},
        {"appdata", "roaming", "crossdeck"},
        {"appdata", "local", "crossdeck"},
        {"start menu", "programs", "startup"}};
    for (const auto &seq : kSensitiveSequences) {
      if (segments.size() < seq.size()) continue;
      for (std::size_t i = 0; i + seq.size() <= segments.size(); ++i) {
        bool match = true;
        for (std::size_t j = 0; j < seq.size(); ++j) {
          if (segments[i + j] != seq[j]) {
            match = false;
            break;
          }
        }
        if (match) return true;
      }
    }

    return false;
  }

  std::string ValidateLocalPath(const std::string &input_path,
                                bool is_upload) const {
    if (allowed_roots_.empty()) {
      throw std::invalid_argument("FILE_PATH_DENIED");
    }
    if (input_path.empty() || input_path.size() > 4096 ||
        input_path.find('\0') != std::string::npos) {
      throw std::invalid_argument("FILE_PATH_DENIED");
    }

    const auto raw_path = Utf8ToPath(input_path);
    if (!raw_path.is_absolute()) {
      throw std::invalid_argument("FILE_PATH_DENIED");
    }

    std::filesystem::path canonical;
    if (!TryCanonicalPath(input_path, is_upload, &canonical)) {
      throw std::invalid_argument("FILE_PATH_DENIED");
    }
    if (IsSensitivePath(canonical)) {
      throw std::invalid_argument("FILE_PATH_DENIED");
    }

    const auto lexical = raw_path.lexically_normal();
    if (IsSensitivePath(lexical)) {
      throw std::invalid_argument("FILE_PATH_DENIED");
    }

    const std::filesystem::path *matched_root = nullptr;
    for (const auto &root : allowed_roots_) {
      if (IsSubPath(root, canonical)) {
        matched_root = &root;
        break;
      }
    }
    if (!matched_root) {
      throw std::invalid_argument("FILE_PATH_DENIED");
    }

    if (is_upload) {
      std::error_code ec;
      const auto st = std::filesystem::symlink_status(canonical, ec);
      if (ec || !std::filesystem::exists(st)) {
        throw std::invalid_argument("FILE_PATH_DENIED");
      }
      if (std::filesystem::is_directory(st)) {
        ScanDirectorySymlinks(canonical, *matched_root);
      }
    }

    return PathToUtf8(canonical);
  }

  static bool IsSubPath(const std::filesystem::path &root,
                        const std::filesystem::path &target) {
    const auto root_parts = SplitComparableSegments(root);
    const auto target_parts = SplitComparableSegments(target);
    if (root_parts.empty() || target_parts.size() < root_parts.size()) {
      return false;
    }
    for (std::size_t i = 0; i < root_parts.size(); ++i) {
      if (target_parts[i] != root_parts[i]) return false;
    }
    return true;
  }

private:
  static constexpr std::size_t kMaxDirEntries = 4096;
  static constexpr std::size_t kMaxDirDepth = 64;

  static std::string ToLower(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return value;
  }

  static std::string Trim(std::string value) {
    const auto not_space = [](unsigned char c) { return !std::isspace(c); };
    value.erase(value.begin(), std::find_if(value.begin(), value.end(), not_space));
    value.erase(std::find_if(value.rbegin(), value.rend(), not_space).base(),
                value.end());
    return value;
  }

  static std::filesystem::path Utf8ToPath(const std::string &utf8) {
#ifdef _WIN32
    if (utf8.empty()) return {};
    const int wide_len = MultiByteToWideChar(
        CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(), static_cast<int>(utf8.size()),
        nullptr, 0);
    if (wide_len <= 0) return {};
    std::wstring wide(static_cast<std::size_t>(wide_len), L'\0');
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(),
                        static_cast<int>(utf8.size()), wide.data(), wide_len);
    return std::filesystem::path(std::move(wide));
#else
    return std::filesystem::path(utf8);
#endif
  }

  static std::string PathToUtf8(const std::filesystem::path &path) {
#ifdef _WIN32
    const auto &wide = path.native();
    if (wide.empty()) return {};
    const int utf8_len = WideCharToMultiByte(
        CP_UTF8, WC_ERR_INVALID_CHARS, wide.data(), static_cast<int>(wide.size()),
        nullptr, 0, nullptr, nullptr);
    if (utf8_len <= 0) return {};
    std::string utf8(static_cast<std::size_t>(utf8_len), '\0');
    WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wide.data(),
                        static_cast<int>(wide.size()), utf8.data(), utf8_len,
                        nullptr, nullptr);
    return utf8;
#else
    return path.string();
#endif
  }

  static std::string PathComponentUtf8(const std::filesystem::path &part) {
    return PathToUtf8(part);
  }

  static bool HasEnvVar(const char *name, std::string *out) {
    if (!name || !*name) return false;
#ifdef _WIN32
    char *buf = nullptr;
    std::size_t len = 0;
    if (_dupenv_s(&buf, &len, name) != 0 || !buf) {
      return false;
    }
    if (out) *out = buf;
    std::free(buf);
    return true;
#else
    const char *value = std::getenv(name);
    if (!value) return false;
    if (out) *out = value;
    return true;
#endif
  }

  static std::string DetectHomeDir() {
#ifdef _WIN32
    wchar_t *profile = nullptr;
    std::size_t len = 0;
    if (_wdupenv_s(&profile, &len, L"USERPROFILE") == 0 && profile) {
      std::string out =
          *profile ? PathToUtf8(std::filesystem::path(profile)) : std::string{};
      std::free(profile);
      return out;
    }
    return {};
#else
    std::string home;
    return HasEnvVar("HOME", &home) ? home : std::string{};
#endif
  }

  static bool IsFilesystemRoot(const std::filesystem::path &p) {
    if (p.empty()) return true;
    const auto norm = p.lexically_normal();
    return norm == norm.root_path();
  }

  static std::vector<std::string> SplitLowerSegments(
      const std::filesystem::path &p) {
    std::vector<std::string> result;
    const std::string s = PathToUtf8(p);
    std::size_t start = 0;
    while (start < s.size()) {
      while (start < s.size() && (s[start] == '/' || s[start] == '\\')) ++start;
      if (start >= s.size()) break;
      std::size_t end = start;
      while (end < s.size() && s[end] != '/' && s[end] != '\\') ++end;
      result.push_back(ToLower(s.substr(start, end - start)));
      start = end;
    }
    return result;
  }

  static std::vector<std::string> SplitComparableSegments(
      const std::filesystem::path &p) {
    std::vector<std::string> result;
    const auto norm = p.lexically_normal();
    const std::string s = PathToUtf8(norm);
    std::size_t start = 0;
    while (start < s.size()) {
      while (start < s.size() && (s[start] == '/' || s[start] == '\\')) ++start;
      if (start >= s.size()) break;
      std::size_t end = start;
      while (end < s.size() && s[end] != '/' && s[end] != '\\') ++end;
      std::string piece = s.substr(start, end - start);
#if defined(_WIN32) || defined(__APPLE__)
      piece = ToLower(std::move(piece));
#endif
      result.push_back(std::move(piece));
      start = end;
    }
    return result;
  }

  static bool TryCanonicalPath(const std::string &input_path,
                               bool require_existing,
                               std::filesystem::path *out) {
    if (!out || input_path.empty() || input_path.size() > 4096 ||
        input_path.find('\0') != std::string::npos) {
      return false;
    }
    std::filesystem::path p = Utf8ToPath(input_path);
    if (p.empty() || !p.is_absolute()) return false;
    p = p.lexically_normal();

    std::error_code ec;
    auto canonical = std::filesystem::canonical(p, ec);
    if (!ec) {
      *out = std::move(canonical);
      return true;
    }
    if (require_existing || ec != std::errc::no_such_file_or_directory) {
      return false;
    }

    std::vector<std::filesystem::path> missing;
    std::filesystem::path cursor = p;
    while (true) {
      auto parent = cursor.parent_path();
      if (parent == cursor) return false;
      auto leaf = cursor.filename();
      if (leaf == ".." || leaf == ".") return false;
      if (!leaf.empty()) missing.push_back(std::move(leaf));
      cursor = std::move(parent);

      ec.clear();
      auto real_ancestor = std::filesystem::canonical(cursor, ec);
      if (!ec) {
        for (auto it = missing.rbegin(); it != missing.rend(); ++it) {
          real_ancestor /= *it;
        }
        *out = std::move(real_ancestor);
        return true;
      }
      if (ec != std::errc::no_such_file_or_directory) return false;
    }
  }

  bool ContainsRoot(const std::filesystem::path &candidate) const {
    const auto cand_parts = SplitComparableSegments(candidate);
    for (const auto &existing : allowed_roots_) {
      if (SplitComparableSegments(existing) == cand_parts) return true;
    }
    return false;
  }

  void ScanDirectorySymlinks(const std::filesystem::path &dir_path,
                             const std::filesystem::path &root_path) const {
    struct Frame {
      std::filesystem::path path;
      std::size_t depth;
    };
    std::vector<Frame> stack;
    stack.push_back({dir_path, 0});
    std::size_t visited = 0;

    while (!stack.empty()) {
      auto current = std::move(stack.back());
      stack.pop_back();
      if (current.depth > kMaxDirDepth) {
        throw std::invalid_argument("FILE_PATH_DENIED");
      }
      std::error_code ec;
      std::filesystem::directory_iterator it(
          current.path, std::filesystem::directory_options::none, ec);
      if (ec) {
        throw std::invalid_argument("FILE_PATH_DENIED");
      }
      for (; !ec && it != std::filesystem::directory_iterator(); it.increment(ec)) {
        if (++visited > kMaxDirEntries) {
          throw std::invalid_argument("FILE_PATH_DENIED");
        }
        const auto entry_path = it->path();
        if (IsSensitivePath(entry_path)) {
          throw std::invalid_argument("FILE_PATH_DENIED");
        }
        std::error_code st_ec;
        const auto st = std::filesystem::symlink_status(entry_path, st_ec);
        if (st_ec) {
          throw std::invalid_argument("FILE_PATH_DENIED");
        }
        if (std::filesystem::is_symlink(st)) {
          std::error_code target_ec;
          const auto target = std::filesystem::canonical(entry_path, target_ec);
          if (target_ec || !IsSubPath(root_path, target) || IsSensitivePath(target)) {
            throw std::invalid_argument("FILE_PATH_DENIED");
          }
        } else if (std::filesystem::is_directory(st)) {
          stack.push_back({entry_path, current.depth + 1});
        }
      }
      if (ec) {
        throw std::invalid_argument("FILE_PATH_DENIED");
      }
    }
  }

  std::vector<std::filesystem::path> allowed_roots_;
  std::vector<std::filesystem::path> blocked_config_dirs_;
};

} // namespace crossdesk::cli

#endif // _CROSSDESK_CLI_FILE_SANDBOX_H_
