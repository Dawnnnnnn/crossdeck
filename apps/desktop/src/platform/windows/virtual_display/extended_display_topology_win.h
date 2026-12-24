/*
 * Copyright (c) 2026 CrossDeck Contributors, All Rights Reserved.
 */

#ifndef CROSSDESK_EXTENDED_DISPLAY_TOPOLOGY_WIN_H_
#define CROSSDESK_EXTENDED_DISPLAY_TOPOLOGY_WIN_H_

// Cross-platform pure algorithm layer (DisplayRect,
// ComputeExtendedDisplayPosition, ExtendedDisplayRecoveryRecord and JSON
// serialization/parsing) lives in extended_display_protocol.h so Linux/macOS
// and wire_test can compile and test it directly.
#include <extended_display_protocol.h>

#if defined(_WIN32) && !defined(CROSSDESK_EXTENDED_TOPOLOGY_PURE_ONLY)

// clang-format off
#include <Windows.h>
#include <Aclapi.h>
#include <ShlObj.h>
#include <sddl.h>
// clang-format on

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cwchar>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <random>
#include <string>
#include <vector>

#include "../windows_thread_dpi.h"
#include "usbmmidd_policy.h"

namespace crossdesk {

struct ExtendedDisplayTargetInfo {
  LONG adapter_luid_high = 0;
  DWORD adapter_luid_low = 0;
  UINT32 target_id = 0;

  constexpr bool Valid() const noexcept {
    return adapter_luid_high != 0 || adapter_luid_low != 0 || target_id != 0;
  }
};

struct ExtendedDisplayPlacementResult {
  std::wstring device_name;
  HMONITOR monitor = nullptr;
  RECT bounds{0, 0, 0, 0};
  int applied_width = 0;
  int applied_height = 0;
  int applied_refresh_rate = 0;
  int applied_dpi_percent = 0;
};

// Optional DPI callbacks injected by callers (e.g. usbmmidd_virtual_display.cpp
// via display_dpi_win.h) so this header remains free of circular includes.
struct ExtendedDisplayDpiOps {
  std::function<int(const std::wstring& device_name, int dpi_percent)> apply;
  std::function<int(const std::wstring& device_name)> query;
};

// Optional I/O hooks for persisting extended_display_recovery.json. Callers
// linked with private_file (such as CrossDeck GUI runtime) may bind
// private_file::Write/Read directly; otherwise the built-in Win32
// protected-DACL atomic file implementation is used.
struct ExtendedDisplayRecoveryIo {
  std::function<bool(const std::filesystem::path&, const std::string&)> write;
  std::function<std::optional<std::string>(const std::filesystem::path&)> read;
  std::function<void(const std::filesystem::path&)> remove;
};

#ifdef _PRIVATE_FILE_H_
inline ExtendedDisplayRecoveryIo MakePrivateFileExtendedRecoveryIo() {
  ExtendedDisplayRecoveryIo io;
  io.write = [](const std::filesystem::path& path,
                const std::string& content) -> bool {
    try {
      const auto parent = path.parent_path();
      if (!parent.empty()) {
        private_file::EnsureDirectory(parent, true);
      }
      private_file::Write(path, content);
      return true;
    } catch (...) {
      return false;
    }
  };
  io.read = [](const std::filesystem::path& path)
      -> std::optional<std::string> {
    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) return std::nullopt;
    try {
      return private_file::Read(path);
    } catch (...) {
      return std::nullopt;
    }
  };
  io.remove = [](const std::filesystem::path& path) {
    std::error_code ec;
    std::filesystem::remove(path, ec);
  };
  return io;
}
#endif  // _PRIVATE_FILE_H_

namespace extended_topology_detail {

inline void SetTopologyError(std::string* error, const std::string& message) {
  if (error != nullptr) *error = message;
}

inline std::vector<BYTE> QueryCurrentProcessUserToken() {
  HANDLE token = nullptr;
  if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token) ||
      token == nullptr) {
    return {};
  }
  DWORD size = 0;
  GetTokenInformation(token, TokenUser, nullptr, 0, &size);
  std::vector<BYTE> buffer(size);
  const bool ok =
      size > 0 && GetTokenInformation(token, TokenUser, buffer.data(), size,
                                      &size) != FALSE;
  CloseHandle(token);
  if (!ok) return {};
  return buffer;
}

inline PSECURITY_DESCRIPTOR BuildPrivateUserSecurityDescriptor(bool directory) {
  const auto user = QueryCurrentProcessUserToken();
  if (user.empty()) return nullptr;
  const auto* token_user = reinterpret_cast<const TOKEN_USER*>(user.data());
  if (token_user->User.Sid == nullptr) return nullptr;
  LPWSTR sid = nullptr;
  if (!ConvertSidToStringSidW(token_user->User.Sid, &sid) || sid == nullptr) {
    return nullptr;
  }
  const std::wstring sddl = L"O:" + std::wstring(sid) + L"D:P(A;" +
                            (directory ? L"OICI" : L"") + L";FA;;;" + sid +
                            L")";
  LocalFree(sid);
  PSECURITY_DESCRIPTOR descriptor = nullptr;
  if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
          sddl.c_str(), SDDL_REVISION_1, &descriptor, nullptr)) {
    return nullptr;
  }
  return descriptor;
}

inline bool EnsurePrivateRecoveryDirectory(
    const std::filesystem::path& directory) {
  if (directory.empty()) return false;
  std::error_code ec;
  const auto parent = directory.parent_path();
  if (!parent.empty()) {
    std::filesystem::create_directories(parent, ec);
  }
  if (!std::filesystem::exists(directory, ec)) {
    PSECURITY_DESCRIPTOR descriptor = BuildPrivateUserSecurityDescriptor(true);
    if (descriptor == nullptr) return false;
    SECURITY_ATTRIBUTES sa{sizeof(sa), descriptor, FALSE};
    const BOOL created = CreateDirectoryW(directory.c_str(), &sa);
    const DWORD err = GetLastError();
    LocalFree(descriptor);
    if (!created && err != ERROR_ALREADY_EXISTS) return false;
  }
  HANDLE dir = CreateFileW(
      directory.c_str(), READ_CONTROL, FILE_SHARE_READ | FILE_SHARE_WRITE,
      nullptr, OPEN_EXISTING,
      FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, nullptr);
  if (dir == INVALID_HANDLE_VALUE) return false;
  BY_HANDLE_FILE_INFORMATION info{};
  const bool valid =
      GetFileInformationByHandle(dir, &info) != FALSE &&
      (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0 &&
      (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0;
  CloseHandle(dir);
  return valid;
}

inline std::wstring RandomRecoveryTempSuffix() {
  static std::atomic<uint64_t> counter{0};
  const uint64_t seq = counter.fetch_add(1, std::memory_order_relaxed);
  uint64_t rnd = GetTickCount64();
  try {
    std::random_device rd;
    rnd = (static_cast<uint64_t>(rd()) << 32) ^ static_cast<uint64_t>(rd());
  } catch (...) {
  }
  return std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(seq) +
         L"-" + std::to_wstring(rnd);
}

inline bool WritePrivateExtendedRecoveryFile(
    const std::filesystem::path& path, const std::string& content) {
  if (path.empty() || content.size() > kMaxExtendedDisplayRecoveryJsonBytes) {
    return false;
  }
  if (!EnsurePrivateRecoveryDirectory(path.parent_path())) return false;

  const auto temporary =
      path.parent_path() / (L".extdisp-rec-" + RandomRecoveryTempSuffix());
  PSECURITY_DESCRIPTOR descriptor = BuildPrivateUserSecurityDescriptor(false);
  if (descriptor == nullptr) return false;
  SECURITY_ATTRIBUTES sa{sizeof(sa), descriptor, FALSE};
  HANDLE file = CreateFileW(temporary.c_str(), GENERIC_WRITE, 0, &sa,
                            CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
  LocalFree(descriptor);
  if (file == INVALID_HANDLE_VALUE) return false;

  DWORD written = 0;
  const bool wrote =
      WriteFile(file, content.data(), static_cast<DWORD>(content.size()),
                &written, nullptr) != FALSE &&
      written == content.size() && FlushFileBuffers(file) != FALSE;
  CloseHandle(file);
  if (!wrote) {
    DeleteFileW(temporary.c_str());
    return false;
  }
  if (!MoveFileExW(temporary.c_str(), path.c_str(),
                   MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
    DeleteFileW(temporary.c_str());
    return false;
  }
  return true;
}

inline std::optional<std::string> ReadPrivateExtendedRecoveryFile(
    const std::filesystem::path& path) {
  if (path.empty()) return std::nullopt;
  HANDLE file = CreateFileW(
      path.c_str(), GENERIC_READ | READ_CONTROL,
      FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
      FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
  if (file == INVALID_HANDLE_VALUE) return std::nullopt;

  struct ScopedHandle {
    HANDLE value = INVALID_HANDLE_VALUE;
    explicit ScopedHandle(HANDLE h) : value(h) {}
    ~ScopedHandle() {
      if (value != nullptr && value != INVALID_HANDLE_VALUE) CloseHandle(value);
    }
    ScopedHandle(const ScopedHandle&) = delete;
    ScopedHandle& operator=(const ScopedHandle&) = delete;
  };
  struct ScopedLocal {
    HLOCAL value = nullptr;
    explicit ScopedLocal(HLOCAL p) : value(p) {}
    ~ScopedLocal() {
      if (value != nullptr) LocalFree(value);
    }
    ScopedLocal(const ScopedLocal&) = delete;
    ScopedLocal& operator=(const ScopedLocal&) = delete;
  };

  ScopedHandle file_guard(file);
  BY_HANDLE_FILE_INFORMATION info{};
  if (!GetFileInformationByHandle(file, &info) ||
      (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0 ||
      (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0 ||
      info.nNumberOfLinks != 1) {
    return std::nullopt;
  }

  const auto user = QueryCurrentProcessUserToken();
  if (user.empty()) return std::nullopt;
  PSID user_sid = reinterpret_cast<const TOKEN_USER*>(user.data())->User.Sid;
  PSID owner = nullptr;
  PACL acl = nullptr;
  PSECURITY_DESCRIPTOR sd = nullptr;
  if (GetSecurityInfo(file, SE_FILE_OBJECT,
                      OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION,
                      &owner, nullptr, &acl, nullptr, &sd) != ERROR_SUCCESS) {
    return std::nullopt;
  }
  ScopedLocal sd_guard(sd);
  if (owner == nullptr || acl == nullptr || acl->AceCount == 0) {
    return std::nullopt;
  }
  const bool owner_ok =
      EqualSid(owner, user_sid) != FALSE ||
      IsWellKnownSid(owner, WinBuiltinAdministratorsSid) != FALSE;
  if (!owner_ok) return std::nullopt;
  for (DWORD i = 0; i < acl->AceCount; ++i) {
    void* raw = nullptr;
    if (!GetAce(acl, i, &raw)) return std::nullopt;
    const auto* ace = static_cast<ACCESS_ALLOWED_ACE*>(raw);
    if (ace->Header.AceType != ACCESS_ALLOWED_ACE_TYPE) return std::nullopt;
    PSID ace_sid = const_cast<DWORD*>(&ace->SidStart);
    if (!EqualSid(ace_sid, user_sid) &&
        !IsWellKnownSid(ace_sid, WinLocalSystemSid)) {
      return std::nullopt;
    }
  }

  LARGE_INTEGER size{};
  if (!GetFileSizeEx(file, &size) || size.QuadPart <= 0 ||
      size.QuadPart >
          static_cast<LONGLONG>(kMaxExtendedDisplayRecoveryJsonBytes)) {
    return std::nullopt;
  }
  std::string content(static_cast<std::size_t>(size.QuadPart), '\0');
  DWORD read_bytes = 0;
  if (!ReadFile(file, content.data(), static_cast<DWORD>(content.size()),
                &read_bytes, nullptr) ||
      read_bytes != content.size()) {
    return std::nullopt;
  }
  return content;
}

inline void RemovePrivateExtendedRecoveryFile(
    const std::filesystem::path& path) {
  if (path.empty()) return;
  DeleteFileW(path.c_str());
}

inline bool QueryDisplayConfigSafe(UINT32 flags,
                                   std::vector<DISPLAYCONFIG_PATH_INFO>& paths,
                                   std::vector<DISPLAYCONFIG_MODE_INFO>& modes) {
  for (int retry = 0; retry < 4; ++retry) {
    UINT32 path_count = 0;
    UINT32 mode_count = 0;
    if (GetDisplayConfigBufferSizes(flags, &path_count, &mode_count) !=
        ERROR_SUCCESS) {
      return false;
    }
    paths.resize((std::max)(path_count, 1u));
    modes.resize((std::max)(mode_count, 1u));
    DISPLAYCONFIG_TOPOLOGY_ID topology{};
    const LONG result = QueryDisplayConfig(
        flags, &path_count, paths.data(), &mode_count, modes.data(),
        (flags & QDC_DATABASE_CURRENT) ? &topology : nullptr);
    if (result == ERROR_INSUFFICIENT_BUFFER) continue;
    if (result != ERROR_SUCCESS) return false;
    paths.resize(path_count);
    modes.resize(mode_count);
    return true;
  }
  return false;
}

inline bool MatchesTargetInfo(const DISPLAYCONFIG_PATH_TARGET_INFO& target,
                              const ExtendedDisplayTargetInfo& expected) {
  return target.adapterId.HighPart == expected.adapter_luid_high &&
         target.adapterId.LowPart == expected.adapter_luid_low &&
         target.id == expected.target_id;
}

inline bool QuerySourceGdiName(const DISPLAYCONFIG_PATH_SOURCE_INFO& source,
                               std::wstring* out) {
  if (out == nullptr) return false;
  DISPLAYCONFIG_SOURCE_DEVICE_NAME name{};
  name.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
  name.header.size = sizeof(name);
  name.header.adapterId = source.adapterId;
  name.header.id = source.id;
  if (DisplayConfigGetDeviceInfo(&name.header) != ERROR_SUCCESS) return false;
  if (name.viewGdiDeviceName[0] == L'\0') return false;
  *out = name.viewGdiDeviceName;
  return true;
}

inline bool IsAttachedUsbmmiddNonPrimaryDevice(const std::wstring& device_name,
                                               bool* is_primary_out = nullptr) {
  if (is_primary_out != nullptr) *is_primary_out = false;
  if (device_name.empty()) return false;
  for (DWORD index = 0; index < 256; ++index) {
    DISPLAY_DEVICEW adapter{};
    adapter.cb = sizeof(adapter);
    if (!EnumDisplayDevicesW(nullptr, index, &adapter, 0)) break;
    if (_wcsicmp(adapter.DeviceName, device_name.c_str()) != 0) continue;
    const bool attached =
        (adapter.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP) != 0;
    const bool primary =
        (adapter.StateFlags & DISPLAY_DEVICE_PRIMARY_DEVICE) != 0;
    if (is_primary_out != nullptr) *is_primary_out = primary;
    return attached && !primary &&
           IsUsbmmiddAdapter(adapter.DeviceString, adapter.DeviceID);
  }
  return false;
}

inline bool IsAttachedManagedVirtualNonPrimaryDevice(
    const std::wstring& device_name, bool* is_primary_out = nullptr) {
  if (is_primary_out != nullptr) *is_primary_out = false;
  if (device_name.empty()) return false;
  for (DWORD index = 0; index < 256; ++index) {
    DISPLAY_DEVICEW adapter{};
    adapter.cb = sizeof(adapter);
    if (!EnumDisplayDevicesW(nullptr, index, &adapter, 0)) break;
    if (_wcsicmp(adapter.DeviceName, device_name.c_str()) != 0) continue;
    const bool attached =
        (adapter.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP) != 0;
    const bool primary =
        (adapter.StateFlags & DISPLAY_DEVICE_PRIMARY_DEVICE) != 0;
    if (is_primary_out != nullptr) *is_primary_out = primary;
    return attached && !primary &&
           IsManagedVirtualDisplayAdapter(adapter.DeviceString,
                                          adapter.DeviceID);
  }
  return false;
}

inline bool InspectActiveTargetState(
    const ExtendedDisplayTargetInfo& target_info,
    const std::wstring& hint_device_name, std::wstring* resolved_device_out,
    bool* is_active_out, bool* is_cloned_out) {
  if (resolved_device_out != nullptr) resolved_device_out->clear();
  if (is_active_out != nullptr) *is_active_out = false;
  if (is_cloned_out != nullptr) *is_cloned_out = false;

  std::vector<DISPLAYCONFIG_PATH_INFO> paths;
  std::vector<DISPLAYCONFIG_MODE_INFO> modes;
  if (!QueryDisplayConfigSafe(QDC_ONLY_ACTIVE_PATHS | QDC_VIRTUAL_MODE_AWARE,
                              paths, modes)) {
    return false;
  }

  for (const auto& path : paths) {
    if (!(path.flags & DISPLAYCONFIG_PATH_ACTIVE) ||
        !path.targetInfo.targetAvailable) {
      continue;
    }
    std::wstring gdi_name;
    const bool got_name = QuerySourceGdiName(path.sourceInfo, &gdi_name);
    bool matched = false;
    if (target_info.Valid()) {
      matched = MatchesTargetInfo(path.targetInfo, target_info);
    } else if (got_name && !hint_device_name.empty()) {
      matched = _wcsicmp(gdi_name.c_str(), hint_device_name.c_str()) == 0;
    }
    if (!matched) continue;

    if (is_active_out != nullptr) *is_active_out = true;
    const auto shared = std::count_if(
        paths.begin(), paths.end(), [&](const DISPLAYCONFIG_PATH_INFO& other) {
          return (other.flags & DISPLAYCONFIG_PATH_ACTIVE) != 0 &&
                 other.sourceInfo.id == path.sourceInfo.id &&
                 other.sourceInfo.adapterId.LowPart ==
                     path.sourceInfo.adapterId.LowPart &&
                 other.sourceInfo.adapterId.HighPart ==
                     path.sourceInfo.adapterId.HighPart;
        });
    if (is_cloned_out != nullptr) *is_cloned_out = (shared > 1);
    if (got_name && resolved_device_out != nullptr) {
      *resolved_device_out = gdi_name;
    }
    return true;
  }
  return true;
}

inline bool ChooseExtendedDevMode(const std::wstring& device_name,
                                  int requested_width, int requested_height,
                                  int requested_refresh_rate,
                                  DEVMODEW* chosen_mode_out) {
  if (chosen_mode_out == nullptr || device_name.empty()) return false;
  std::vector<DEVMODEW> all_modes;
  std::vector<VirtualDisplayMode> unique_sizes;
  for (DWORD idx = 0; idx < 16384; ++idx) {
    DEVMODEW dm{};
    dm.dmSize = sizeof(dm);
    if (!EnumDisplaySettingsExW(device_name.c_str(), idx, &dm, 0)) break;
    if (dm.dmBitsPerPel != 32 || (dm.dmDisplayFlags & DM_INTERLACED) != 0 ||
        dm.dmPelsWidth == 0 || dm.dmPelsHeight == 0) {
      continue;
    }
    all_modes.push_back(dm);
    const VirtualDisplayMode size{static_cast<int>(dm.dmPelsWidth),
                                  static_cast<int>(dm.dmPelsHeight)};
    if (std::find(unique_sizes.begin(), unique_sizes.end(), size) ==
        unique_sizes.end()) {
      unique_sizes.push_back(size);
    }
  }
  VirtualDisplayMode chosen_size{};
  if (!ChooseVirtualDisplayMode(unique_sizes,
                                {requested_width, requested_height},
                                &chosen_size)) {
    return false;
  }

  const int target_hz =
      NormalizeExtendedDisplayRefreshRate(requested_refresh_rate);
  const DEVMODEW* best = nullptr;
  int best_hz_diff = (std::numeric_limits<int>::max)();
  for (const auto& dm : all_modes) {
    if (static_cast<int>(dm.dmPelsWidth) != chosen_size.width ||
        static_cast<int>(dm.dmPelsHeight) != chosen_size.height) {
      continue;
    }
    const int hz = static_cast<int>(dm.dmDisplayFrequency);
    const int diff = std::abs(hz - target_hz);
    if (best == nullptr || diff < best_hz_diff ||
        (diff == best_hz_diff && hz > static_cast<int>(best->dmDisplayFrequency))) {
      best = &dm;
      best_hz_diff = diff;
    }
  }
  if (best == nullptr) return false;
  *chosen_mode_out = *best;
  return true;
}

inline bool ApplyExtendedModeViaCcd(
    const ExtendedDisplayTargetInfo& target_info,
    const std::wstring& device_name, const DisplayRect& desired_rect,
    int width, int height, DWORD refresh_hz) {
  std::vector<DISPLAYCONFIG_PATH_INFO> paths;
  std::vector<DISPLAYCONFIG_MODE_INFO> modes;
  if (!QueryDisplayConfigSafe(QDC_ONLY_ACTIVE_PATHS | QDC_VIRTUAL_MODE_AWARE,
                              paths, modes)) {
    return false;
  }

  auto find_target_path = [&]() -> DISPLAYCONFIG_PATH_INFO* {
    for (auto& path : paths) {
      if (!(path.flags & DISPLAYCONFIG_PATH_ACTIVE) ||
          !path.targetInfo.targetAvailable) {
        continue;
      }
      if (target_info.Valid()) {
        if (MatchesTargetInfo(path.targetInfo, target_info)) return &path;
      } else {
        std::wstring gdi_name;
        if (QuerySourceGdiName(path.sourceInfo, &gdi_name) &&
            _wcsicmp(gdi_name.c_str(), device_name.c_str()) == 0) {
          return &path;
        }
      }
    }
    return nullptr;
  };

  DISPLAYCONFIG_PATH_INFO* target_path = find_target_path();
  if (target_path == nullptr) return false;

  // Never mutate a cloned source that could affect a physical monitor.
  const auto shared_count = std::count_if(
      paths.begin(), paths.end(), [&](const DISPLAYCONFIG_PATH_INFO& other) {
        return (other.flags & DISPLAYCONFIG_PATH_ACTIVE) != 0 &&
               other.sourceInfo.id == target_path->sourceInfo.id &&
               other.sourceInfo.adapterId.LowPart ==
                   target_path->sourceInfo.adapterId.LowPart &&
               other.sourceInfo.adapterId.HighPart ==
                   target_path->sourceInfo.adapterId.HighPart;
      });
  if (shared_count != 1) return false;

  const bool virtual_mode_aware =
      (target_path->flags & DISPLAYCONFIG_PATH_SUPPORT_VIRTUAL_MODE) != 0;
  const UINT32 src_idx = virtual_mode_aware
                             ? target_path->sourceInfo.sourceModeInfoIdx
                             : target_path->sourceInfo.modeInfoIdx;
  if (src_idx >= modes.size() ||
      modes[src_idx].infoType != DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE) {
    return false;
  }

  // Update ONLY this virtual display's source geometry; never alter physical
  // displays or persist into the Windows CCD database (no SDC_SAVE_TO_DATABASE).
  modes[src_idx].sourceMode.width = static_cast<UINT32>(width);
  modes[src_idx].sourceMode.height = static_cast<UINT32>(height);
  modes[src_idx].sourceMode.pixelFormat = DISPLAYCONFIG_PIXELFORMAT_32BPP;
  modes[src_idx].sourceMode.position.x = static_cast<LONG>(desired_rect.left);
  modes[src_idx].sourceMode.position.y = static_cast<LONG>(desired_rect.top);

  if (virtual_mode_aware) {
    target_path->targetInfo.targetModeInfoIdx =
        DISPLAYCONFIG_PATH_TARGET_MODE_IDX_INVALID;
    target_path->targetInfo.desktopModeInfoIdx =
        DISPLAYCONFIG_PATH_DESKTOP_IMAGE_IDX_INVALID;
  } else {
    target_path->targetInfo.modeInfoIdx = DISPLAYCONFIG_PATH_MODE_IDX_INVALID;
  }

  constexpr UINT32 kNonPersistentCcdFlags =
      SDC_APPLY | SDC_USE_SUPPLIED_DISPLAY_CONFIG | SDC_VIRTUAL_MODE_AWARE |
      SDC_ALLOW_CHANGES;

  if (refresh_hz > 0) {
    const DISPLAYCONFIG_RATIONAL saved_rate = target_path->targetInfo.refreshRate;
    target_path->targetInfo.refreshRate.Numerator = refresh_hz;
    target_path->targetInfo.refreshRate.Denominator = 1;
    if (SetDisplayConfig(static_cast<UINT32>(paths.size()), paths.data(),
                         static_cast<UINT32>(modes.size()), modes.data(),
                         kNonPersistentCcdFlags) == ERROR_SUCCESS) {
      return true;
    }
    target_path->targetInfo.refreshRate = saved_rate;
  }

  return SetDisplayConfig(static_cast<UINT32>(paths.size()), paths.data(),
                          static_cast<UINT32>(modes.size()), modes.data(),
                          kNonPersistentCcdFlags) == ERROR_SUCCESS;
}

inline bool ApplyExtendedModeViaGdiDynamic(const std::wstring& device_name,
                                           const DisplayRect& desired_rect,
                                           const DEVMODEW& chosen_mode) {
  // Never pass CDS_UPDATEREGISTRY or CDS_SET_PRIMARY; apply dynamically only.
  DEVMODEW dm = chosen_mode;
  dm.dmSize = sizeof(dm);
  dm.dmPosition.x = static_cast<LONG>(desired_rect.left);
  dm.dmPosition.y = static_cast<LONG>(desired_rect.top);
  dm.dmPelsWidth = chosen_mode.dmPelsWidth;
  dm.dmPelsHeight = chosen_mode.dmPelsHeight;
  dm.dmBitsPerPel = 32;
  dm.dmFields = DM_POSITION | DM_PELSWIDTH | DM_PELSHEIGHT | DM_BITSPERPEL;
  if (chosen_mode.dmDisplayFrequency > 0) {
    dm.dmDisplayFrequency = chosen_mode.dmDisplayFrequency;
    dm.dmFields |= DM_DISPLAYFREQUENCY;
  }

  LONG test = ChangeDisplaySettingsExW(device_name.c_str(), &dm, nullptr,
                                       CDS_TEST, nullptr);
  if (test != DISP_CHANGE_SUCCESSFUL && (dm.dmFields & DM_DISPLAYFREQUENCY)) {
    dm.dmFields &= ~DM_DISPLAYFREQUENCY;
    test = ChangeDisplaySettingsExW(device_name.c_str(), &dm, nullptr, CDS_TEST,
                                    nullptr);
  }
  if (test != DISP_CHANGE_SUCCESSFUL) return false;

  const LONG apply =
      ChangeDisplaySettingsExW(device_name.c_str(), &dm, nullptr, 0, nullptr);
  return apply == DISP_CHANGE_SUCCESSFUL;
}

}  // namespace extended_topology_detail

inline std::filesystem::path DefaultExtendedDisplayRecoveryPath(
    const wchar_t* filename = L"extended_display_recovery.json") {
  wchar_t local_app_data[MAX_PATH] = {0};
  if (FAILED(SHGetFolderPathW(nullptr, CSIDL_LOCAL_APPDATA, nullptr,
                              SHGFP_TYPE_CURRENT, local_app_data)) ||
      local_app_data[0] == L'\0') {
    return {};
  }
  return std::filesystem::path(local_app_data) / L"CrossDeck" / L"cache" /
         (filename != nullptr ? filename : L"extended_display_recovery.json");
}

inline bool WriteExtendedDisplayRecoveryRecord(
    const std::filesystem::path& path,
    const ExtendedDisplayRecoveryRecord& record,
    const ExtendedDisplayRecoveryIo& io = {}) {
  const std::filesystem::path target =
      path.empty() ? DefaultExtendedDisplayRecoveryPath() : path;
  if (target.empty()) return false;
  const std::string payload = SerializeExtendedDisplayRecoveryRecord(record);
  if (io.write) return io.write(target, payload);
  return extended_topology_detail::WritePrivateExtendedRecoveryFile(target,
                                                                    payload);
}

inline bool ReadExtendedDisplayRecoveryRecord(
    const std::filesystem::path& path, ExtendedDisplayRecoveryRecord* out,
    bool* file_present_out = nullptr,
    const ExtendedDisplayRecoveryIo& io = {}) {
  if (file_present_out != nullptr) *file_present_out = false;
  if (out == nullptr) return false;
  const std::filesystem::path target =
      path.empty() ? DefaultExtendedDisplayRecoveryPath() : path;
  if (target.empty()) return false;
  std::error_code ec;
  if (!std::filesystem::exists(target, ec)) return false;
  if (file_present_out != nullptr) *file_present_out = true;
  const std::optional<std::string> raw =
      io.read ? io.read(target)
              : extended_topology_detail::ReadPrivateExtendedRecoveryFile(
                    target);
  if (!raw.has_value()) return false;
  return ParseExtendedDisplayRecoveryRecord(*raw, out);
}

inline void RemoveExtendedDisplayRecoveryRecord(
    const std::filesystem::path& path,
    const ExtendedDisplayRecoveryIo& io = {}) {
  const std::filesystem::path target =
      path.empty() ? DefaultExtendedDisplayRecoveryPath() : path;
  if (target.empty()) return;
  if (io.remove) {
    io.remove(target);
    return;
  }
  extended_topology_detail::RemovePrivateExtendedRecoveryFile(target);
}

inline std::vector<DisplayRect> EnumerateExtendedDesktopDisplays(
    const std::wstring& exclude_device_name = {}) {
  ScopedWindowsPhysicalCoordinates physical_coords;
  std::vector<DisplayRect> displays;
  for (DWORD index = 0; index < 256; ++index) {
    DISPLAY_DEVICEW adapter{};
    adapter.cb = sizeof(adapter);
    if (!EnumDisplayDevicesW(nullptr, index, &adapter, 0)) break;
    if (!(adapter.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP) ||
        (adapter.StateFlags &
         (DISPLAY_DEVICE_MIRRORING_DRIVER | DISPLAY_DEVICE_REMOTE)) != 0) {
      continue;
    }
    if (!exclude_device_name.empty() &&
        _wcsicmp(adapter.DeviceName, exclude_device_name.c_str()) == 0) {
      continue;
    }
    DEVMODEW dm{};
    dm.dmSize = sizeof(dm);
    if (!EnumDisplaySettingsExW(adapter.DeviceName, ENUM_CURRENT_SETTINGS, &dm,
                                0) ||
        dm.dmPelsWidth == 0 || dm.dmPelsHeight == 0) {
      continue;
    }
    DisplayRect rect{};
    rect.left = static_cast<int>(dm.dmPosition.x);
    rect.top = static_cast<int>(dm.dmPosition.y);
    rect.right = rect.left + static_cast<int>(dm.dmPelsWidth);
    rect.bottom = rect.top + static_cast<int>(dm.dmPelsHeight);
    rect.is_primary = (adapter.StateFlags & DISPLAY_DEVICE_PRIMARY_DEVICE) != 0;
    if (rect.Valid()) displays.push_back(rect);
  }
  return displays;
}

inline bool QueryExtendedDisplayMonitorAndBounds(
    const std::wstring& device_name, HMONITOR* monitor_out, RECT* bounds_out,
    DEVMODEW* mode_out = nullptr) {
  ScopedWindowsPhysicalCoordinates physical_coords;
  if (monitor_out != nullptr) *monitor_out = nullptr;
  if (bounds_out != nullptr) *bounds_out = RECT{0, 0, 0, 0};
  if (device_name.empty()) return false;

  struct EnumContext {
    const std::wstring* target_name = nullptr;
    HMONITOR found_monitor = nullptr;
    RECT found_bounds{0, 0, 0, 0};

    static BOOL CALLBACK Callback(HMONITOR hmon, HDC, LPRECT, LPARAM lparam) {
      auto* state = reinterpret_cast<EnumContext*>(lparam);
      MONITORINFOEXW info{};
      info.cbSize = sizeof(info);
      if (GetMonitorInfoW(hmon, &info) &&
          _wcsicmp(info.szDevice, state->target_name->c_str()) == 0) {
        state->found_monitor = hmon;
        state->found_bounds = info.rcMonitor;
        return FALSE;
      }
      return TRUE;
    }
  } ctx{&device_name, nullptr, RECT{0, 0, 0, 0}};

  EnumDisplayMonitors(nullptr, nullptr, &EnumContext::Callback,
                      reinterpret_cast<LPARAM>(&ctx));

  DEVMODEW dm{};
  dm.dmSize = sizeof(dm);
  const bool got_dm = EnumDisplaySettingsExW(
      device_name.c_str(), ENUM_CURRENT_SETTINGS, &dm, 0) != FALSE;
  if (got_dm && mode_out != nullptr) *mode_out = dm;

  if (ctx.found_monitor != nullptr) {
    if (monitor_out != nullptr) *monitor_out = ctx.found_monitor;
    if (bounds_out != nullptr) *bounds_out = ctx.found_bounds;
    return true;
  }
  if (got_dm && dm.dmPelsWidth > 0 && dm.dmPelsHeight > 0) {
    if (bounds_out != nullptr) {
      bounds_out->left = dm.dmPosition.x;
      bounds_out->top = dm.dmPosition.y;
      bounds_out->right = dm.dmPosition.x + static_cast<LONG>(dm.dmPelsWidth);
      bounds_out->bottom = dm.dmPosition.y + static_cast<LONG>(dm.dmPelsHeight);
    }
    return true;
  }
  return false;
}

// Ensures the plugged usbmmidd virtual display is an independent extended
// display (breaking Clone / activating Inactive via non-persistent CCD extend),
// positions it without overlapping existing physical monitors, sets its
// non-persistent resolution and refresh rate without ever touching the primary
// display or Windows persistent display database, and reads back HMONITOR+RECT.
inline bool EnsureExtendedDisplayTopologyAndPlace(
    const std::wstring& device_name,
    const ExtendedDisplayTargetInfo& target_info,
    ExtendedDisplayPlacement placement, int width, int height,
    int refresh_rate, ExtendedDisplayPlacementResult* out_result,
    std::string* error = nullptr, bool has_custom_position = false,
    int custom_left = 0, int custom_top = 0, int dpi_percent = 0,
    const ExtendedDisplayDpiOps& dpi_ops = {}) {
  using namespace extended_topology_detail;

  ScopedWindowsPhysicalCoordinates physical_coords;
  if (out_result != nullptr) *out_result = {};
  if (device_name.empty() && !target_info.Valid()) {
    SetTopologyError(error, "extended_display_target_missing");
    return false;
  }

  int norm_w = width;
  int norm_h = height;
  NormalizeExtendedDisplayResolution(width, height, &norm_w, &norm_h);
  const int norm_hz = NormalizeExtendedDisplayRefreshRate(refresh_rate);

  std::wstring resolved_device;
  bool is_active = false;
  bool is_cloned = false;
  if (!InspectActiveTargetState(target_info, device_name, &resolved_device,
                                &is_active, &is_cloned)) {
    SetTopologyError(error, "display_config_query_failed");
    return false;
  }

  // Step 1: If Inactive or Cloned, switch to non-persistent EXTEND topology
  // (NEVER pass SDC_SAVE_TO_DATABASE).
  if (!is_active || is_cloned || resolved_device.empty()) {
    LONG cfg = SetDisplayConfig(
        0, nullptr, 0, nullptr,
        SDC_APPLY | SDC_TOPOLOGY_EXTEND | SDC_ALLOW_CHANGES);
    if (cfg == ERROR_INVALID_PARAMETER) {
      cfg = SetDisplayConfig(0, nullptr, 0, nullptr,
                             SDC_APPLY | SDC_TOPOLOGY_EXTEND);
    }
    if (cfg != ERROR_SUCCESS) {
      SetTopologyError(error,
                       "set_display_config_extend_failed:" + std::to_string(cfg));
      return false;
    }

    const ULONGLONG deadline = GetTickCount64() + 2500;
    while (true) {
      if (InspectActiveTargetState(target_info, device_name, &resolved_device,
                                   &is_active, &is_cloned) &&
          is_active && !is_cloned && !resolved_device.empty()) {
        break;
      }
      if (GetTickCount64() >= deadline) {
        SetTopologyError(error, is_cloned ? "extended_display_still_cloned"
                                          : "extended_display_not_active");
        return false;
      }
      Sleep(50);
    }
  }

  const std::vector<DisplayRect> existing =
      EnumerateExtendedDesktopDisplays(resolved_device);

  bool is_primary = false;
  if (!IsAttachedManagedVirtualNonPrimaryDevice(resolved_device, &is_primary)) {
    if (!(is_primary && existing.empty())) {
      SetTopologyError(error, is_primary ? "extended_display_is_primary"
                                         : "extended_display_not_usbmmidd");
      return false;
    }
  }

  // Step 2: Pick best supported mode and compute non-overlapping placement
  // relative to all other attached monitors.
  DEVMODEW chosen_mode{};
  if (!ChooseExtendedDevMode(resolved_device, norm_w, norm_h, norm_hz,
                             &chosen_mode)) {
    SetTopologyError(error, "extended_display_no_supported_mode");
    return false;
  }
  const int chosen_w = static_cast<int>(chosen_mode.dmPelsWidth);
  const int chosen_h = static_cast<int>(chosen_mode.dmPelsHeight);
  const DisplayRect desired = ResolveExtendedDisplayTargetPosition(
      existing, placement, chosen_w, chosen_h, has_custom_position, custom_left,
      custom_top);

  // Step 3: Apply non-persistent resolution, refresh rate and virtual desktop
  // position without altering physical displays or writing registry state.
  auto apply_desired_rect = [&](const DisplayRect& target_rect,
                                bool* topology_changed_out) -> bool {
    if (topology_changed_out != nullptr) *topology_changed_out = false;
    DEVMODEW current{};
    current.dmSize = sizeof(current);
    const bool have_current = EnumDisplaySettingsExW(
        resolved_device.c_str(), ENUM_CURRENT_SETTINGS, &current, 0) != FALSE;
    const bool already_matches =
        have_current && static_cast<int>(current.dmPelsWidth) == chosen_w &&
        static_cast<int>(current.dmPelsHeight) == chosen_h &&
        static_cast<int>(current.dmPosition.x) == target_rect.left &&
        static_cast<int>(current.dmPosition.y) == target_rect.top &&
        (chosen_mode.dmDisplayFrequency == 0 ||
         current.dmDisplayFrequency == chosen_mode.dmDisplayFrequency);
    if (already_matches) return true;

    const bool applied = ApplyExtendedModeViaCcd(
        target_info, resolved_device, target_rect, chosen_w, chosen_h,
        chosen_mode.dmDisplayFrequency);

    DEVMODEW verify{};
    verify.dmSize = sizeof(verify);
    const bool verified_after_ccd =
        applied &&
        EnumDisplaySettingsExW(resolved_device.c_str(), ENUM_CURRENT_SETTINGS,
                               &verify, 0) != FALSE &&
        static_cast<int>(verify.dmPelsWidth) == chosen_w &&
        static_cast<int>(verify.dmPelsHeight) == chosen_h &&
        static_cast<int>(verify.dmPosition.x) == target_rect.left &&
        static_cast<int>(verify.dmPosition.y) == target_rect.top;
    if (verified_after_ccd) return true;

    // Re-verify non-primary, uncloned managed virtual identity before dynamic GDI.
    bool still_active = false;
    bool still_cloned = true;
    std::wstring rechecked_dev;
    if (!InspectActiveTargetState(target_info, resolved_device, &rechecked_dev,
                                  &still_active, &still_cloned) ||
        !still_active || still_cloned ||
        (!IsAttachedManagedVirtualNonPrimaryDevice(resolved_device,
                                                   &is_primary) &&
         !(is_primary && existing.empty()))) {
      if (topology_changed_out != nullptr) *topology_changed_out = true;
      return false;
    }
    return ApplyExtendedModeViaGdiDynamic(resolved_device, target_rect,
                                          chosen_mode);
  };

  bool topology_changed = false;
  bool mode_applied = apply_desired_rect(desired, &topology_changed);
  if (!mode_applied && !topology_changed && has_custom_position) {
    // If Windows rejected the historical custom coordinates, degrade cleanly to
    // standard edge placement so provisioning never fails on stale coordinates.
    const DisplayRect fallback_desired =
        ComputeExtendedDisplayPosition(existing, placement, chosen_w, chosen_h);
    if (fallback_desired != desired) {
      mode_applied = apply_desired_rect(fallback_desired, &topology_changed);
    }
  }
  if (!mode_applied) {
    SetTopologyError(error, topology_changed
                                ? "extended_display_topology_changed"
                                : "extended_display_mode_apply_failed");
    return false;
  }

  // Step 3.5: Apply optional per-monitor DPI scaling for the virtual display.
  const int norm_dpi = NormalizeExtendedDisplayDpiPercent(dpi_percent);
  int applied_dpi = 0;
  if (norm_dpi > 0 && dpi_ops.apply) {
    applied_dpi = dpi_ops.apply(resolved_device, norm_dpi);
  }

  // Step 4: Read back live physical HMONITOR, RECT, DEVMODE, and DPI scale.
  HMONITOR monitor = nullptr;
  RECT bounds{0, 0, 0, 0};
  DEVMODEW applied_dm{};
  const ULONGLONG settle_deadline = GetTickCount64() + 600;
  while (true) {
    if (QueryExtendedDisplayMonitorAndBounds(resolved_device, &monitor, &bounds,
                                             &applied_dm) &&
        monitor != nullptr && bounds.right > bounds.left &&
        bounds.bottom > bounds.top) {
      break;
    }
    if (GetTickCount64() >= settle_deadline) break;
    Sleep(50);
  }
  if (bounds.right <= bounds.left || bounds.bottom <= bounds.top) {
    SetTopologyError(error, "extended_display_bounds_unavailable");
    return false;
  }
  if (applied_dpi <= 0 && dpi_ops.query) {
    applied_dpi = dpi_ops.query(resolved_device);
  }

  if (out_result != nullptr) {
    out_result->device_name = resolved_device;
    out_result->monitor = monitor;
    out_result->bounds = bounds;
    out_result->applied_width =
        applied_dm.dmPelsWidth > 0
            ? static_cast<int>(applied_dm.dmPelsWidth)
            : static_cast<int>(bounds.right - bounds.left);
    out_result->applied_height =
        applied_dm.dmPelsHeight > 0
            ? static_cast<int>(applied_dm.dmPelsHeight)
            : static_cast<int>(bounds.bottom - bounds.top);
    out_result->applied_refresh_rate =
        applied_dm.dmDisplayFrequency > 0
            ? NormalizeExtendedDisplayRefreshRate(
                  static_cast<int>(applied_dm.dmDisplayFrequency))
            : norm_hz;
    out_result->applied_dpi_percent =
        IsValidExtendedDisplayStatusDpiPercent(applied_dpi) ? applied_dpi : 0;
  }
  return true;
}

}  // namespace crossdesk

#endif  // defined(_WIN32) && !defined(CROSSDESK_EXTENDED_TOPOLOGY_PURE_ONLY)

#endif  // CROSSDESK_EXTENDED_DISPLAY_TOPOLOGY_WIN_H_
