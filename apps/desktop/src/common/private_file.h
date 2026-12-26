/*
 * @Author: DI JUNKUN
 * @Date: 2026-11-01
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _PRIVATE_FILE_H_
#define _PRIVATE_FILE_H_

#include <cstdint>
#include <exception>
#include <filesystem>
#include <optional>
#include <stdexcept>
#include <string>
#include <system_error>
#include <vector>

namespace crossdesk::private_file {
enum class ErrorCategory {
  kPermissionOrOwnership,
  kReparsePointOrType,
  kHardLink,
  kIoOrSize,
};

inline const char* ErrorCategoryName(ErrorCategory category) noexcept {
  switch (category) {
    case ErrorCategory::kPermissionOrOwnership:
      return "private_file_permission_or_ownership";
    case ErrorCategory::kReparsePointOrType:
      return "private_file_reparse_or_type";
    case ErrorCategory::kHardLink:
      return "private_file_hard_link";
    case ErrorCategory::kIoOrSize:
      return "private_file_io_or_size";
  }
  return "private_file_error";
}

class PrivateFileError : public std::runtime_error {
 public:
  PrivateFileError(ErrorCategory category, const std::string& message)
      : std::runtime_error(message), category_(category) {}

  ErrorCategory category() const noexcept { return category_; }

 private:
  ErrorCategory category_;
};

// Distinct error class for corrupted/undecodable credential cache contents so
// callers and logs never conflate payload corruption with ACL/ownership denial.
class CacheDataError : public std::runtime_error {
 public:
  explicit CacheDataError(const std::string& message)
      : std::runtime_error(message) {}
};

enum class CredentialLoadFailureKind {
  kPermissionOrOwnership,
  kReparsePointOrType,
  kHardLink,
  kCacheDataCorrupted,
  kSystemIo,
  kOther,
};

inline const char* CredentialLoadFailureKindName(
    CredentialLoadFailureKind kind) noexcept {
  switch (kind) {
    case CredentialLoadFailureKind::kPermissionOrOwnership:
      return "permission_or_ownership_rejected";
    case CredentialLoadFailureKind::kReparsePointOrType:
      return "reparse_point_or_type_rejected";
    case CredentialLoadFailureKind::kHardLink:
      return "hard_link_rejected";
    case CredentialLoadFailureKind::kCacheDataCorrupted:
      return "cache_data_corrupted";
    case CredentialLoadFailureKind::kSystemIo:
      return "system_io_error";
    case CredentialLoadFailureKind::kOther:
      return "unexpected_error";
  }
  return "unexpected_error";
}

inline CredentialLoadFailureKind ClassifyCredentialLoadException(
    const std::exception& error) noexcept {
  if (const auto* private_error =
          dynamic_cast<const PrivateFileError*>(&error)) {
    switch (private_error->category()) {
      case ErrorCategory::kPermissionOrOwnership:
        return CredentialLoadFailureKind::kPermissionOrOwnership;
      case ErrorCategory::kReparsePointOrType:
        return CredentialLoadFailureKind::kReparsePointOrType;
      case ErrorCategory::kHardLink:
        return CredentialLoadFailureKind::kHardLink;
      case ErrorCategory::kIoOrSize:
        return CredentialLoadFailureKind::kSystemIo;
    }
  }
  if (dynamic_cast<const CacheDataError*>(&error) != nullptr) {
    return CredentialLoadFailureKind::kCacheDataCorrupted;
  }
  if (dynamic_cast<const std::system_error*>(&error) != nullptr) {
    return CredentialLoadFailureKind::kSystemIo;
  }
  return CredentialLoadFailureKind::kOther;
}

inline std::string FormatCredentialLoadFailureSummary(
    const std::exception& error) {
  const auto kind = ClassifyCredentialLoadException(error);
  std::string summary = "[";
  summary += CredentialLoadFailureKindName(kind);
  summary += "]: ";
  summary += error.what();
  return summary;
}

// Cross-platform model of Windows security metadata so ACL/owner/parent
// policies are unit-testable on Linux, macOS, and Windows without <windows.h>.
enum class WindowsOwnerKind {
  kCurrentUser,
  kBuiltinAdministrators,
  kOther,
  kMissing,
};

enum class WindowsAceType {
  kAccessAllowed,
  kAccessDenied,
  kOther,
};

enum class WindowsTrusteeKind {
  kCurrentUser,
  kOther,
};

namespace windows_ace_flags {
inline constexpr uint8_t kObjectInherit = 0x01;       // OBJECT_INHERIT_ACE
inline constexpr uint8_t kContainerInherit = 0x02;    // CONTAINER_INHERIT_ACE
inline constexpr uint8_t kNoPropagateInherit = 0x04;  // NO_PROPAGATE_INHERIT_ACE
inline constexpr uint8_t kInheritOnly = 0x08;         // INHERIT_ONLY_ACE
inline constexpr uint8_t kInherited = 0x10;           // INHERITED_ACE
}  // namespace windows_ace_flags

inline constexpr uint32_t kWindowsFileAllAccess = 0x001F01FFu;
inline constexpr uint32_t kWindowsGenericAll = 0x10000000u;

struct WindowsAceDescriptor {
  WindowsAceType type = WindowsAceType::kOther;
  WindowsTrusteeKind trustee = WindowsTrusteeKind::kOther;
  uint32_t access_mask = 0;
  uint8_t flags = 0;
};

struct WindowsSecuritySnapshot {
  bool is_directory = false;
  bool is_reparse_point = false;
  uint32_t number_of_links = 1;
  WindowsOwnerKind owner = WindowsOwnerKind::kMissing;
  bool has_dacl = false;
  bool dacl_protected = false;
  std::vector<WindowsAceDescriptor> aces;
};

enum class WindowsPrivatePathVerdict {
  kStrictCurrentUser,
  kLegacyProtectedAdminOwner,
  kLegacyInheritedFromProtectedParent,
  kRejectReparsePoint,
  kRejectUnexpectedType,
  kRejectMultipleLinks,
  kRejectNullOrEmptyDacl,
  kRejectUnsafeAcl,
  kRejectUntrustedOwner,
  kRejectInsecureParent,
};

struct WindowsPrivatePathEvaluation {
  WindowsPrivatePathVerdict verdict = WindowsPrivatePathVerdict::kRejectUnsafeAcl;

  bool allowed() const noexcept {
    return verdict == WindowsPrivatePathVerdict::kStrictCurrentUser ||
           verdict == WindowsPrivatePathVerdict::kLegacyProtectedAdminOwner ||
           verdict ==
               WindowsPrivatePathVerdict::kLegacyInheritedFromProtectedParent;
  }

  bool needs_hardening() const noexcept {
    return verdict ==
           WindowsPrivatePathVerdict::kLegacyInheritedFromProtectedParent;
  }

  ErrorCategory error_category() const noexcept {
    switch (verdict) {
      case WindowsPrivatePathVerdict::kRejectReparsePoint:
      case WindowsPrivatePathVerdict::kRejectUnexpectedType:
        return ErrorCategory::kReparsePointOrType;
      case WindowsPrivatePathVerdict::kRejectMultipleLinks:
        return ErrorCategory::kHardLink;
      case WindowsPrivatePathVerdict::kRejectNullOrEmptyDacl:
      case WindowsPrivatePathVerdict::kRejectUnsafeAcl:
      case WindowsPrivatePathVerdict::kRejectUntrustedOwner:
      case WindowsPrivatePathVerdict::kRejectInsecureParent:
      default:
        return ErrorCategory::kPermissionOrOwnership;
    }
  }

  const char* reason() const noexcept {
    switch (verdict) {
      case WindowsPrivatePathVerdict::kStrictCurrentUser:
        return "strict current-user private path";
      case WindowsPrivatePathVerdict::kLegacyProtectedAdminOwner:
        return "legacy protected Administrators-owned private path";
      case WindowsPrivatePathVerdict::kLegacyInheritedFromProtectedParent:
        return "legacy Administrators-owned private file inheriting from protected current-user directory";
      case WindowsPrivatePathVerdict::kRejectReparsePoint:
        return "private path security check rejected reparse point or symlink";
      case WindowsPrivatePathVerdict::kRejectUnexpectedType:
        return "private path security check rejected unexpected file or directory type";
      case WindowsPrivatePathVerdict::kRejectMultipleLinks:
        return "private file security check rejected file with multiple hard links";
      case WindowsPrivatePathVerdict::kRejectNullOrEmptyDacl:
        return "private file security check rejected missing, NULL, or empty DACL";
      case WindowsPrivatePathVerdict::kRejectUnsafeAcl:
        return "private file security check rejected unsafe ACL entries or disallowed ACE flags";
      case WindowsPrivatePathVerdict::kRejectUntrustedOwner:
        return "private file security check rejected untrusted owner";
      case WindowsPrivatePathVerdict::kRejectInsecureParent:
        return "private file security check rejected legacy Administrators-owned file in unprotected or untrusted parent directory";
    }
    return "private file security check rejected path";
  }
};

// Parent directory check for the tightly scoped legacy upgrade transition:
// must be a real non-reparse directory owned by the current user with
// SE_DACL_PROTECTED and an allow-only DACL granting exclusive full control
// solely to the current user (no inherited ACEs, no shared groups/users).
inline bool IsProtectedCurrentUserParentDirectory(
    const WindowsSecuritySnapshot& parent) noexcept {
  if (!parent.is_directory || parent.is_reparse_point) {
    return false;
  }
  if (parent.owner != WindowsOwnerKind::kCurrentUser) {
    return false;
  }
  if (!parent.has_dacl || !parent.dacl_protected || parent.aces.empty()) {
    return false;
  }
  bool grants_full_control = false;
  for (const auto& ace : parent.aces) {
    if (ace.type != WindowsAceType::kAccessAllowed ||
        ace.trustee != WindowsTrusteeKind::kCurrentUser) {
      return false;
    }
    if ((ace.flags & windows_ace_flags::kInherited) != 0) {
      return false;
    }
    if (ace.access_mask == 0) {
      return false;
    }
    if ((ace.flags & windows_ace_flags::kInheritOnly) == 0 &&
        ((ace.access_mask & kWindowsFileAllAccess) == kWindowsFileAllAccess ||
         (ace.access_mask & kWindowsGenericAll) != 0)) {
      grants_full_control = true;
    }
  }
  return grants_full_control;
}

inline WindowsPrivatePathEvaluation EvaluateWindowsPrivatePathPolicy(
    const WindowsSecuritySnapshot& target,
    bool expect_directory,
    const std::optional<WindowsSecuritySnapshot>& parent_directory =
        std::nullopt) noexcept {
  if (target.is_reparse_point) {
    return {WindowsPrivatePathVerdict::kRejectReparsePoint};
  }
  if (target.is_directory != expect_directory) {
    return {WindowsPrivatePathVerdict::kRejectUnexpectedType};
  }
  if (!expect_directory && target.number_of_links != 1) {
    return {WindowsPrivatePathVerdict::kRejectMultipleLinks};
  }
  if (!target.has_dacl || target.aces.empty()) {
    return {WindowsPrivatePathVerdict::kRejectNullOrEmptyDacl};
  }

  for (const auto& ace : target.aces) {
    if (ace.type != WindowsAceType::kAccessAllowed ||
        ace.trustee != WindowsTrusteeKind::kCurrentUser ||
        ace.access_mask == 0) {
      return {WindowsPrivatePathVerdict::kRejectUnsafeAcl};
    }
  }

  if (target.owner == WindowsOwnerKind::kCurrentUser) {
    return {WindowsPrivatePathVerdict::kStrictCurrentUser};
  }

  if (target.owner != WindowsOwnerKind::kBuiltinAdministrators) {
    return {WindowsPrivatePathVerdict::kRejectUntrustedOwner};
  }

  // Existing legacy rule: protected full-access DACL with single exact ACE.
  const uint8_t expected_legacy_flags =
      expect_directory
          ? static_cast<uint8_t>(windows_ace_flags::kObjectInherit |
                                 windows_ace_flags::kContainerInherit)
          : static_cast<uint8_t>(0);
  if (target.dacl_protected && target.aces.size() == 1 &&
      target.aces[0].access_mask == kWindowsFileAllAccess &&
      target.aces[0].flags == expected_legacy_flags) {
    return {WindowsPrivatePathVerdict::kLegacyProtectedAdminOwner};
  }

  // Legacy upgrade transition applies strictly to regular single-link files
  // (never to directories).
  if (expect_directory) {
    return {WindowsPrivatePathVerdict::kRejectUntrustedOwner};
  }

  // Allow only plain or inherited (INHERITED_ACE) file ACEs for the current
  // user; reject inheritance-propagation or inherit-only flags, and reject a
  // contradictory protected DACL containing inherited ACEs.
  for (const auto& ace : target.aces) {
    if ((ace.flags & ~windows_ace_flags::kInherited) != 0) {
      return {WindowsPrivatePathVerdict::kRejectUnsafeAcl};
    }
    if (target.dacl_protected &&
        (ace.flags & windows_ace_flags::kInherited) != 0) {
      return {WindowsPrivatePathVerdict::kRejectUnsafeAcl};
    }
  }

  if (!parent_directory.has_value() ||
      !IsProtectedCurrentUserParentDirectory(*parent_directory)) {
    return {WindowsPrivatePathVerdict::kRejectInsecureParent};
  }

  return {WindowsPrivatePathVerdict::kLegacyInheritedFromProtectedParent};
}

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

template <typename StatFn, typename ReadFn>
bool ReadPrivateCacheIfPresent(const std::filesystem::path& path,
                               std::string& content,
                               bool* needs_hardening,
                               StatFn&& stat_fn,
                               ReadFn&& read_fn) {
  if (needs_hardening) {
    *needs_hardening = false;
  }
  std::error_code ec;
  const auto status = stat_fn(path, ec);
  if (IsMissingPathStatus(status, ec)) {
    return false;
  }
  if (ec) {
    throw std::filesystem::filesystem_error(
        "Cannot inspect private path", path, ec);
  }
  content = read_fn(path, needs_hardening);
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
std::string Read(const std::filesystem::path& path,
                 bool* needs_hardening = nullptr);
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
