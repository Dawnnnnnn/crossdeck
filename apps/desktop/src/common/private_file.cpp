#include "private_file.h"

#include <openssl/rand.h>

#include <cerrno>
#include <cstdint>
#include <fstream>
#include <limits>
#include <memory>
#include <optional>
#include <stdexcept>
#include <system_error>
#include <vector>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <Aclapi.h>
#include <sddl.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace crossdesk::private_file {
namespace {
constexpr size_t kMaxPrivateFileBytes = 64 * 1024;

void Require(bool ok, const char* error,
             ErrorCategory category = ErrorCategory::kIoOrSize) {
  if (!ok) throw PrivateFileError(category, error);
}

std::string RandomSuffix() {
  unsigned char bytes[16];
  Require(RAND_bytes(bytes, sizeof(bytes)) == 1,
          "Secure random source unavailable");
  constexpr char hex[] = "0123456789abcdef";
  std::string value;
  value.reserve(sizeof(bytes) * 2);
  for (auto byte : bytes) {
    value += hex[byte >> 4];
    value += hex[byte & 15];
  }
  return value;
}

#ifdef _WIN32
static_assert(windows_ace_flags::kObjectInherit == OBJECT_INHERIT_ACE);
static_assert(windows_ace_flags::kContainerInherit == CONTAINER_INHERIT_ACE);
static_assert(windows_ace_flags::kNoPropagateInherit == NO_PROPAGATE_INHERIT_ACE);
static_assert(windows_ace_flags::kInheritOnly == INHERIT_ONLY_ACE);
static_assert(windows_ace_flags::kInherited == INHERITED_ACE);
static_assert(kWindowsFileAllAccess == FILE_ALL_ACCESS);
static_assert(kWindowsGenericAll == GENERIC_ALL);

using FileHandle = std::unique_ptr<void, decltype(&CloseHandle)>;
using LocalAllocGuard = std::unique_ptr<void, decltype(&LocalFree)>;

std::vector<unsigned char> CurrentUser() {
  HANDLE raw_token = nullptr;
  Require(OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &raw_token) != FALSE,
          "Cannot open user token");
  FileHandle token(raw_token, CloseHandle);
  DWORD size = 0;
  GetTokenInformation(token.get(), TokenUser, nullptr, 0, &size);
  Require(size > 0, "Cannot determine user token size");
  std::vector<unsigned char> data(size);
  const bool ok = GetTokenInformation(token.get(), TokenUser, data.data(), size,
                                      &size) != FALSE;
  Require(ok, "Cannot read user token");
  return data;
}

LocalAllocGuard PrivateSecurityDescriptor(bool directory) {
  auto user = CurrentUser();
  LPWSTR raw_sid = nullptr;
  Require(ConvertSidToStringSidW(
              reinterpret_cast<TOKEN_USER*>(user.data())->User.Sid,
              &raw_sid) != FALSE,
          "Cannot read user SID");
  LocalAllocGuard sid_guard(raw_sid, LocalFree);
  // An elevated token can default to Administrators as the owner even when
  // its DACL grants access only to TokenUser. Always set both explicitly.
  const auto acl = L"O:" + std::wstring(raw_sid) + L"D:P(A;" +
                   (directory ? L"OICI" : L"") + L";FA;;;" + raw_sid + L")";
  PSECURITY_DESCRIPTOR descriptor = nullptr;
  Require(ConvertStringSecurityDescriptorToSecurityDescriptorW(
              acl.c_str(), SDDL_REVISION_1, &descriptor, nullptr) != FALSE &&
              descriptor != nullptr,
          "Cannot protect private file");
  return LocalAllocGuard(descriptor, LocalFree);
}

std::wstring FinalNormalizedPath(HANDLE handle) {
  const DWORD needed = GetFinalPathNameByHandleW(
      handle, nullptr, 0, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
  if (needed == 0) {
    return {};
  }
  std::wstring buffer(static_cast<size_t>(needed), L'\0');
  const DWORD written = GetFinalPathNameByHandleW(
      handle, buffer.data(), needed, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
  if (written == 0 || written >= needed) {
    return {};
  }
  buffer.resize(static_cast<size_t>(written));
  return buffer;
}

std::wstring StripTrailingBackslashExceptRoot(std::wstring path) {
  while (path.size() > 1 && path.back() == L'\\') {
    if (path.size() >= 2 && path[path.size() - 2] == L':') {
      break;
    }
    path.pop_back();
  }
  return path;
}

std::wstring ParentDirectoryFromFinalPath(const std::wstring& final_file_path) {
  if (final_file_path.empty()) {
    return {};
  }
  const size_t sep = final_file_path.find_last_of(L'\\');
  if (sep == std::wstring::npos || sep == 0) {
    return {};
  }
  if (final_file_path[sep - 1] == L':') {
    return final_file_path.substr(0, sep + 1);
  }
  return final_file_path.substr(0, sep);
}

WindowsSecuritySnapshot BuildWindowsSecuritySnapshot(
    HANDLE handle,
    const BY_HANDLE_FILE_INFORMATION& info,
    PSID current_user_sid) {
  WindowsSecuritySnapshot snapshot{};
  snapshot.is_directory = (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
  snapshot.is_reparse_point =
      (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
  snapshot.number_of_links = static_cast<uint32_t>(info.nNumberOfLinks);

  PSID owner = nullptr;
  PSECURITY_DESCRIPTOR raw_descriptor = nullptr;
  const DWORD sec_err = GetSecurityInfo(
      handle, SE_FILE_OBJECT,
      OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION, &owner, nullptr,
      nullptr, nullptr, &raw_descriptor);
  if (sec_err != ERROR_SUCCESS || raw_descriptor == nullptr) {
    throw std::system_error(
        static_cast<int>(sec_err != ERROR_SUCCESS ? sec_err : ERROR_ACCESS_DENIED),
        std::system_category(), "Cannot read private file permissions");
  }
  LocalAllocGuard security(raw_descriptor, LocalFree);

  if (owner == nullptr || IsValidSid(owner) == FALSE) {
    snapshot.owner = WindowsOwnerKind::kMissing;
  } else if (EqualSid(owner, current_user_sid) != FALSE) {
    snapshot.owner = WindowsOwnerKind::kCurrentUser;
  } else if (IsWellKnownSid(owner, WinBuiltinAdministratorsSid) != FALSE) {
    snapshot.owner = WindowsOwnerKind::kBuiltinAdministrators;
  } else {
    snapshot.owner = WindowsOwnerKind::kOther;
  }

  SECURITY_DESCRIPTOR_CONTROL control{};
  DWORD revision = 0;
  if (GetSecurityDescriptorControl(raw_descriptor, &control, &revision) != FALSE) {
    snapshot.dacl_protected = (control & SE_DACL_PROTECTED) != 0;
  }

  BOOL dacl_present = FALSE;
  BOOL dacl_defaulted = FALSE;
  PACL dacl = nullptr;
  if (GetSecurityDescriptorDacl(raw_descriptor, &dacl_present, &dacl,
                                &dacl_defaulted) != FALSE &&
      dacl_present != FALSE && dacl != nullptr) {
    snapshot.has_dacl = true;
    snapshot.aces.reserve(static_cast<size_t>(dacl->AceCount));
    for (DWORD i = 0; i < dacl->AceCount; ++i) {
      void* raw = nullptr;
      if (GetAce(dacl, i, &raw) == FALSE || raw == nullptr) {
        snapshot.aces.push_back(WindowsAceDescriptor{
            WindowsAceType::kOther, WindowsTrusteeKind::kOther, 0, 0});
        continue;
      }
      const auto* header = static_cast<const ACE_HEADER*>(raw);
      WindowsAceDescriptor entry{};
      entry.flags = static_cast<uint8_t>(header->AceFlags);
      if (header->AceType == ACCESS_ALLOWED_ACE_TYPE) {
        const auto* ace = static_cast<const ACCESS_ALLOWED_ACE*>(raw);
        entry.type = WindowsAceType::kAccessAllowed;
        entry.access_mask = static_cast<uint32_t>(ace->Mask);
        PSID ace_sid = const_cast<DWORD*>(&ace->SidStart);
        entry.trustee =
            (IsValidSid(ace_sid) != FALSE &&
             EqualSid(ace_sid, current_user_sid) != FALSE)
                ? WindowsTrusteeKind::kCurrentUser
                : WindowsTrusteeKind::kOther;
      } else if (header->AceType == ACCESS_DENIED_ACE_TYPE) {
        const auto* ace = static_cast<const ACCESS_DENIED_ACE*>(raw);
        entry.type = WindowsAceType::kAccessDenied;
        entry.access_mask = static_cast<uint32_t>(ace->Mask);
        PSID ace_sid = const_cast<DWORD*>(&ace->SidStart);
        entry.trustee =
            (IsValidSid(ace_sid) != FALSE &&
             EqualSid(ace_sid, current_user_sid) != FALSE)
                ? WindowsTrusteeKind::kCurrentUser
                : WindowsTrusteeKind::kOther;
      } else {
        entry.type = WindowsAceType::kOther;
        entry.trustee = WindowsTrusteeKind::kOther;
      }
      snapshot.aces.push_back(entry);
    }
  } else {
    snapshot.has_dacl = false;
  }
  return snapshot;
}

std::optional<WindowsSecuritySnapshot> InspectVerifiedParentDirectorySnapshot(
    const std::filesystem::path& file_path,
    HANDLE file_handle,
    PSID current_user_sid) {
  const std::wstring initial_parent_final =
      ParentDirectoryFromFinalPath(FinalNormalizedPath(file_handle));
  if (initial_parent_final.empty()) {
    return std::nullopt;
  }

  // Open the declared parent path without following reparse points when
  // available so a junction/symlink parent directory is rejected directly.
  const std::wstring parent_open_path =
      file_path.has_parent_path() && !file_path.parent_path().empty()
          ? file_path.parent_path().wstring()
          : initial_parent_final;
  HANDLE raw_parent = CreateFileW(
      parent_open_path.c_str(), READ_CONTROL,
      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
      OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT,
      nullptr);
  if (raw_parent == INVALID_HANDLE_VALUE) {
    return std::nullopt;
  }
  FileHandle parent_handle(raw_parent, CloseHandle);

  BY_HANDLE_FILE_INFORMATION parent_info{};
  if (GetFileInformationByHandle(parent_handle.get(), &parent_info) == FALSE) {
    return std::nullopt;
  }
  if ((parent_info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0 ||
      (parent_info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
    return std::nullopt;
  }

  // Confirm the opened parent handle resolves to the exact directory holding
  // the already-opened file handle.
  const std::wstring opened_parent_final = StripTrailingBackslashExceptRoot(
      FinalNormalizedPath(parent_handle.get()));
  const std::wstring rechecked_parent_final = StripTrailingBackslashExceptRoot(
      ParentDirectoryFromFinalPath(FinalNormalizedPath(file_handle)));
  if (opened_parent_final.empty() || rechecked_parent_final.empty() ||
      CompareStringOrdinal(opened_parent_final.c_str(), -1,
                           rechecked_parent_final.c_str(), -1,
                           TRUE) != CSTR_EQUAL) {
    return std::nullopt;
  }

  try {
    return BuildWindowsSecuritySnapshot(parent_handle.get(), parent_info,
                                        current_user_sid);
  } catch (...) {
    return std::nullopt;
  }
}
#endif
}  // namespace

#ifdef _WIN32
unsigned long ReplaceTemporaryFile(const std::filesystem::path& temporary,
                                   const std::filesystem::path& target,
                                   bool write_through) {
  const DWORD flags = MOVEFILE_REPLACE_EXISTING |
                      (write_through ? MOVEFILE_WRITE_THROUGH : 0);
  if (MoveFileExW(temporary.c_str(), target.c_str(), flags) != FALSE)
    return ERROR_SUCCESS;
  const DWORD error = GetLastError();
  if (error == ERROR_ACCESS_DENIED) {
    HANDLE probe = CreateFileW(
        target.c_str(), DELETE,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
        OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (probe != INVALID_HANDLE_VALUE)
      CloseHandle(probe);
    else if (GetLastError() == ERROR_SHARING_VIOLATION)
      return ERROR_SHARING_VIOLATION;
  }
  return error;
}
#endif

void Write(const std::filesystem::path& path, const std::string& text) {
  const auto temporary = path.parent_path() / (".write-" + RandomSuffix());
#ifdef _WIN32
  if constexpr (sizeof(size_t) > sizeof(DWORD)) {
    Require(text.size() <=
                static_cast<size_t>((std::numeric_limits<DWORD>::max)()),
            "Private file content exceeds Windows write limit");
  }
  auto descriptor = PrivateSecurityDescriptor(false);
  SECURITY_ATTRIBUTES security{sizeof(security), descriptor.get(), FALSE};
  HANDLE raw_file = CreateFileW(temporary.c_str(), GENERIC_WRITE, 0, &security,
                                CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
  DWORD error = GetLastError();
  descriptor.reset();
  if (raw_file == INVALID_HANDLE_VALUE) {
    throw std::system_error(static_cast<int>(error), std::system_category(),
                            "Cannot create private file");
  }
  DWORD written = 0;
  const bool ok =
      WriteFile(raw_file, text.data(), static_cast<DWORD>(text.size()),
                &written, nullptr) != FALSE &&
      written == static_cast<DWORD>(text.size()) &&
      FlushFileBuffers(raw_file) != FALSE;
  error = ok ? ERROR_SUCCESS : GetLastError();
  CloseHandle(raw_file);
  if (ok) error = ReplaceTemporaryFile(temporary, path);
  if (!ok || error != ERROR_SUCCESS) {
    DeleteFileW(temporary.c_str());
    throw std::system_error(
        static_cast<int>(error ? error : ERROR_WRITE_FAULT),
        std::system_category(), "Cannot persist private file");
  }
#else
  int fd =
      open(temporary.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
  Require(fd >= 0, "Cannot create private file");
  size_t offset = 0;
  while (offset < text.size()) {
    const auto count = write(fd, text.data() + offset, text.size() - offset);
    if (count < 0 && errno == EINTR) continue;
    if (count <= 0) break;
    offset += static_cast<size_t>(count);
  }
  const bool ok = offset == text.size() && fsync(fd) == 0;
  close(fd);
  if (!ok || rename(temporary.c_str(), path.c_str()) != 0) {
    unlink(temporary.c_str());
    throw PrivateFileError(ErrorCategory::kIoOrSize,
                           "Cannot persist private file");
  }
  const int directory =
      open(path.parent_path().c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
  const bool durable = directory >= 0 && fsync(directory) == 0;
  if (directory >= 0) close(directory);
  Require(durable, "Cannot persist private directory entry");
#endif
}

namespace {
#ifdef _WIN32
FileHandle OpenPrivatePath(const std::filesystem::path& path, DWORD access) {
  // Keep the object open without FILE_SHARE_DELETE so validation and legacy
  // owner repair cannot operate on a replacement at the same path.
  HANDLE file = CreateFileW(
      path.c_str(), access, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
      OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS,
      nullptr);
  if (file == INVALID_HANDLE_VALUE) {
    throw std::system_error(static_cast<int>(GetLastError()),
                            std::system_category(), "Cannot open private path");
  }
  return {file, CloseHandle};
}

FileHandle OpenCheckedPrivatePath(const std::filesystem::path& path,
                                  bool directory,
                                  bool* needs_hardening = nullptr) {
  if (needs_hardening) {
    *needs_hardening = false;
  }
  auto file = OpenPrivatePath(
      path, directory ? READ_CONTROL : (GENERIC_READ | READ_CONTROL));
  BY_HANDLE_FILE_INFORMATION info{};
  Require(GetFileInformationByHandle(file.get(), &info) != FALSE,
          "Cannot inspect private path metadata");

  auto user = CurrentUser();
  auto sid = reinterpret_cast<TOKEN_USER*>(user.data())->User.Sid;
  const auto target_snapshot =
      BuildWindowsSecuritySnapshot(file.get(), info, sid);

  auto evaluation = EvaluateWindowsPrivatePathPolicy(target_snapshot, directory,
                                                     std::nullopt);
  if (!directory &&
      evaluation.verdict == WindowsPrivatePathVerdict::kRejectInsecureParent) {
    const auto parent_snapshot =
        InspectVerifiedParentDirectorySnapshot(path, file.get(), sid);
    evaluation = EvaluateWindowsPrivatePathPolicy(target_snapshot, directory,
                                                  parent_snapshot);
  }

  if (!evaluation.allowed()) {
    throw PrivateFileError(evaluation.error_category(), evaluation.reason());
  }

  if (evaluation.verdict ==
      WindowsPrivatePathVerdict::kLegacyProtectedAdminOwner) {
    auto writable = OpenPrivatePath(path, WRITE_OWNER);
    BY_HANDLE_FILE_INFORMATION current{};
    Require(GetFileInformationByHandle(writable.get(), &current) != FALSE &&
                current.dwVolumeSerialNumber == info.dwVolumeSerialNumber &&
                current.nFileIndexHigh == info.nFileIndexHigh &&
                current.nFileIndexLow == info.nFileIndexLow &&
                SetSecurityInfo(writable.get(), SE_FILE_OBJECT,
                                OWNER_SECURITY_INFORMATION, sid, nullptr,
                                nullptr, nullptr) == ERROR_SUCCESS,
            "Cannot repair private file owner",
            ErrorCategory::kPermissionOrOwnership);
  } else if (evaluation.needs_hardening() && needs_hardening != nullptr) {
    *needs_hardening = true;
  }
  return file;
}

void CreatePrivateDirectory(const std::filesystem::path& path,
                            bool protect_existing) {
  if (!std::filesystem::exists(path)) {
    auto descriptor = PrivateSecurityDescriptor(true);
    SECURITY_ATTRIBUTES security{sizeof(security), descriptor.get(), FALSE};
    const bool ok = CreateDirectoryW(path.c_str(), &security) != FALSE;
    Require(ok, "Cannot create private directory");
  }
  if (protect_existing) {
    // The cache may predate identity storage and inherit a normal profile ACL.
    // Elevated older builds may have used Administrators as the owner. The
    // private-path check below repairs that owner after applying the user ACL.
    auto file = OpenPrivatePath(path, READ_CONTROL | WRITE_DAC);
    BY_HANDLE_FILE_INFORMATION info{};
    Require(GetFileInformationByHandle(file.get(), &info) != FALSE &&
                (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0 &&
                (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0,
            "Invalid cache directory", ErrorCategory::kReparsePointOrType);
    PSID owner = nullptr;
    PSECURITY_DESCRIPTOR original = nullptr;
    Require(GetSecurityInfo(file.get(), SE_FILE_OBJECT,
                            OWNER_SECURITY_INFORMATION, &owner, nullptr,
                            nullptr, nullptr, &original) == ERROR_SUCCESS,
            "Cannot read cache directory owner");
    LocalAllocGuard original_guard(original, LocalFree);
    auto user = CurrentUser();
    Require(owner != nullptr &&
                (EqualSid(owner,
                          reinterpret_cast<TOKEN_USER*>(user.data())->User.Sid) !=
                     FALSE ||
                 IsWellKnownSid(owner, WinBuiltinAdministratorsSid) != FALSE),
            "Cache directory belongs to another user",
            ErrorCategory::kPermissionOrOwnership);
    auto descriptor = PrivateSecurityDescriptor(true);
    BOOL present = FALSE;
    BOOL defaulted = FALSE;
    PACL acl = nullptr;
    Require(GetSecurityDescriptorDacl(descriptor.get(), &present, &acl,
                                      &defaulted) != FALSE &&
                present != FALSE &&
                SetSecurityInfo(
                    file.get(), SE_FILE_OBJECT,
                    DACL_SECURITY_INFORMATION |
                        PROTECTED_DACL_SECURITY_INFORMATION,
                    nullptr, nullptr, acl, nullptr) == ERROR_SUCCESS,
            "Cannot protect cache directory",
            ErrorCategory::kPermissionOrOwnership);
  }
  OpenCheckedPrivatePath(path, true);
}
#endif
}  // namespace

std::string Read(const std::filesystem::path& path, bool* needs_hardening) {
  if (needs_hardening) {
    *needs_hardening = false;
  }
#ifdef _WIN32
  auto file = OpenCheckedPrivatePath(path, false, needs_hardening);
  LARGE_INTEGER size{};
  Require(GetFileSizeEx(file.get(), &size) != FALSE && size.QuadPart >= 0 &&
              static_cast<uint64_t>(size.QuadPart) <= kMaxPrivateFileBytes,
          "Invalid private file size");
  std::string contents(static_cast<size_t>(size.QuadPart), '\0');
  DWORD read = 0;
  if (!contents.empty() &&
      ReadFile(file.get(), contents.data(), static_cast<DWORD>(contents.size()),
               &read, nullptr) == FALSE) {
    throw std::system_error(static_cast<int>(GetLastError()),
                            std::system_category(), "Cannot read private file");
  }
  Require(read == static_cast<DWORD>(contents.size()),
          "Incomplete private file");
  return contents;
#else
  struct stat status {};
  if (lstat(path.c_str(), &status) != 0) {
    throw std::system_error(errno, std::generic_category(),
                            "Cannot inspect private file");
  }
  Require(S_ISREG(status.st_mode),
          "private file security check rejected non-regular file or symlink",
          ErrorCategory::kReparsePointOrType);
  Require(status.st_uid == getuid() && (status.st_mode & 0077) == 0,
          "private file security check rejected owner or mode (must be owned by this user with mode 0600)",
          ErrorCategory::kPermissionOrOwnership);
  Require(status.st_size >= 0 &&
              static_cast<uint64_t>(status.st_size) <= kMaxPrivateFileBytes,
          "private file too large");

  const int fd = open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
  if (fd < 0) {
    throw std::system_error(errno, std::generic_category(),
                            "Cannot open private file");
  }
  struct stat opened {};
  if (fstat(fd, &opened) != 0) {
    const int err = errno;
    close(fd);
    throw std::system_error(err, std::generic_category(),
                            "Cannot inspect opened private file");
  }
  if (opened.st_dev != status.st_dev || opened.st_ino != status.st_ino ||
      !S_ISREG(opened.st_mode)) {
    close(fd);
    throw PrivateFileError(
        ErrorCategory::kReparsePointOrType,
        "private file security check rejected replaced or non-regular file");
  }
  if (opened.st_uid != getuid() || (opened.st_mode & 0077) != 0) {
    close(fd);
    throw PrivateFileError(
        ErrorCategory::kPermissionOrOwnership,
        "private file security check rejected owner or mode (must be owned by this user with mode 0600)");
  }
  if (opened.st_size < 0 ||
      static_cast<uint64_t>(opened.st_size) > kMaxPrivateFileBytes) {
    close(fd);
    throw PrivateFileError(ErrorCategory::kIoOrSize, "private file too large");
  }

  std::string contents;
  contents.reserve(static_cast<size_t>(opened.st_size));
  char buffer[4096];
  while (true) {
    const ssize_t count = read(fd, buffer, sizeof(buffer));
    if (count < 0) {
      if (errno == EINTR) continue;
      const int err = errno;
      close(fd);
      throw std::system_error(err, std::generic_category(),
                              "Cannot read private file");
    }
    if (count == 0) break;
    if (contents.size() + static_cast<size_t>(count) > kMaxPrivateFileBytes) {
      close(fd);
      throw PrivateFileError(ErrorCategory::kIoOrSize, "private file too large");
    }
    contents.append(buffer, static_cast<size_t>(count));
  }
  close(fd);
  return contents;
#endif
}

void EnsureDirectory(const std::filesystem::path& directory,
                     bool protect_existing) {
  const auto parent = directory.parent_path();
  if (!parent.empty()) {
    std::filesystem::create_directories(parent);
  }
#ifdef _WIN32
  CreatePrivateDirectory(directory, protect_existing);
#else
  (void)protect_existing;
  std::filesystem::create_directories(directory);
  struct stat status {};
  if (lstat(directory.c_str(), &status) != 0) {
    throw std::system_error(errno, std::generic_category(),
                            "Cannot inspect private directory");
  }
  Require(S_ISDIR(status.st_mode), "Invalid private directory type",
          ErrorCategory::kReparsePointOrType);
  Require(status.st_uid == getuid(), "Invalid private directory owner",
          ErrorCategory::kPermissionOrOwnership);
  Require(chmod(directory.c_str(), 0700) == 0,
          "Cannot protect private directory",
          ErrorCategory::kPermissionOrOwnership);
#endif
}
}  // namespace crossdesk::private_file
