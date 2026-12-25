/*
 * @Author: DI JUNKUN
 * @Date: 2026-11-01
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _PRIVATE_FILE_H_
#define _PRIVATE_FILE_H_

#include <filesystem>
#include <string>
#include <system_error>

namespace crossdesk::private_file {
// MSVC STL's std::filesystem::symlink_status(path, ec) / status(path, ec)
// returns file_type::not_found AND sets ec to ERROR_FILE_NOT_FOUND (2) or
// ERROR_PATH_NOT_FOUND (3), both of which compare equal to
// std::errc::no_such_file_or_directory. POSIX STLs clear ec on not_found.
// Non-missing errors (e.g. permission_denied, I/O errors, ERROR_NOT_READY)
// and existing files, directories, or symlinks return false.
inline bool IsMissingPathStatus(std::filesystem::file_status status,
                                const std::error_code& ec) noexcept {
  return status.type() == std::filesystem::file_type::not_found &&
         (!ec || ec == std::errc::no_such_file_or_directory);
}

// Inspects `path` without following symlinks and returns true only when the
// path is definitively absent. Any other error (such as permission_denied or
// an unavailable volume) throws std::filesystem::filesystem_error.
inline bool IsPathMissingOrThrow(
    const std::filesystem::path& path,
    const char* error_context = "Cannot inspect private path") {
  std::error_code ec;
  const auto status = std::filesystem::symlink_status(path, ec);
  if (IsMissingPathStatus(status, ec)) {
    return true;
  }
  if (ec) {
    throw std::filesystem::filesystem_error(error_context, path, ec);
  }
  return false;
}

// Reads a private cache file if present; returns false only when the file is
// definitively absent (compatible with both MSVC and POSIX STL symlink_status).
// Non-missing errors (e.g. permission_denied) throw immediately without
// falling through to creation or legacy fallback.
template <typename StatFn, typename ReadFn>
bool ReadPrivateCacheIfPresent(const std::filesystem::path& path,
                               std::string& content,
                               StatFn&& stat_fn,
                               ReadFn&& read_fn) {
  std::error_code ec;
  const auto status = stat_fn(path, ec);
  if (IsMissingPathStatus(status, ec)) {
    return false;
  }
  if (ec) {
    throw std::filesystem::filesystem_error(
        "Cannot inspect private path", path, ec);
  }
  content = read_fn(path);
  return true;
}

// Returns true if any credential cache file exists OR cannot be confirmed
// definitively absent (fail-closed against overwriting existing identities).
template <typename StatFn>
bool HasAnyExistingCacheFile(const std::filesystem::path& cache_dir,
                             StatFn&& stat_fn) {
  static constexpr const char* kCacheFiles[] = {
      "secure_cache_v3.enc", "secure_cache_v2.enc", "secure_cache.enc"};
  for (const char* name : kCacheFiles) {
    std::error_code ec;
    const auto status = stat_fn(cache_dir / name, ec);
    if (!IsMissingPathStatus(status, ec)) {
      return true;
    }
  }
  return false;
}

// User-only files, atomic replacement, and rejection of shared/linked stores.
void EnsureDirectory(const std::filesystem::path& directory,
                     bool protect_existing = false);
std::string Read(const std::filesystem::path& path);
void Write(const std::filesystem::path& path, const std::string& text);
#ifdef _WIN32
// Atomically replace a private file and return the Win32 status, including
// sharing violations that MoveFileEx reports as access denied.
unsigned long ReplaceTemporaryFile(const std::filesystem::path& temporary,
                                   const std::filesystem::path& target,
                                   bool write_through = true);
#endif
}

#endif
