/*
 * @Author: DI JUNKUN
 * @Date: 2026-09-20
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#include "usbmmidd_virtual_display.h"

// clang-format off
#include <Windows.h>
#include <aclapi.h>
#include <bcrypt.h>
#include <initguid.h>  // defines GUID_DEVCLASS_DISPLAY in this unit
#include <sddl.h>
#include <SetupAPI.h>
#include <devguid.h>
// clang-format on

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iterator>
#include <mutex>
#include <nlohmann/json.hpp>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

#include "named_pipe_deadline.h"
#include "pipe_security.h"
#include "rd_log.h"
#include "session_helper_shared.h"
#include "../screen_capturer/display_dpi_win.h"
#include "../screen_capturer/display_presence.h"

namespace crossdesk {

namespace {

constexpr DWORD kInstallerPollIntervalMs = 250;
constexpr DWORD kDriverInstallTimeoutMs = 90 * 1000;
constexpr DWORD kInstallerCommandTimeoutMs = 20 * 1000;

std::string Narrow(const std::wstring& value) {
  if (value.empty()) return {};
  const int size = WideCharToMultiByte(CP_UTF8, 0, value.data(),
                                       static_cast<int>(value.size()), nullptr,
                                       0, nullptr, nullptr);
  std::string result(static_cast<size_t>((std::max)(size, 0)), '\0');
  if (size > 0) {
    WideCharToMultiByte(CP_UTF8, 0, value.data(),
                        static_cast<int>(value.size()), result.data(), size,
                        nullptr, nullptr);
  }
  return result;
}

void SetError(std::string* error, const std::string& message) {
  if (error != nullptr) *error = message;
}

std::filesystem::path CurrentExecutableDirectory() {
  wchar_t module_path[MAX_PATH] = {0};
  const DWORD length = GetModuleFileNameW(nullptr, module_path, MAX_PATH);
  if (length == 0 || length >= MAX_PATH) return {};
  return std::filesystem::path(module_path).parent_path();
}

struct UsbmmiddAdapter {
  std::wstring device_name;  // \\.\DISPLAYn
  bool attached_to_desktop = false;
};

std::vector<UsbmmiddAdapter> EnumerateUsbmmiddAdapters() {
  std::vector<UsbmmiddAdapter> adapters;
  for (DWORD index = 0;; ++index) {
    DISPLAY_DEVICEW device{sizeof(device)};
    if (!EnumDisplayDevicesW(nullptr, index, &device, 0)) break;
    if (!IsUsbmmiddAdapter(device.DeviceString, device.DeviceID)) continue;
    UsbmmiddAdapter adapter;
    adapter.device_name = device.DeviceName;
    adapter.attached_to_desktop =
        (device.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP) != 0;
    adapters.push_back(std::move(adapter));
  }
  return adapters;
}

std::vector<UsbmmiddAdapter> EnumerateCrossDeckVdaAdapters() {
  std::vector<UsbmmiddAdapter> adapters;
  for (DWORD index = 0;; ++index) {
    DISPLAY_DEVICEW device{sizeof(device)};
    if (!EnumDisplayDevicesW(nullptr, index, &device, 0)) break;
    if (!IsCrossDeckVdaAdapter(device.DeviceString, device.DeviceID)) continue;
    UsbmmiddAdapter adapter;
    adapter.device_name = device.DeviceName;
    adapter.attached_to_desktop =
        (device.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP) != 0;
    adapters.push_back(std::move(adapter));
  }
  return adapters;
}

std::vector<UsbmmiddAdapter> EnumerateManagedVirtualAdapters() {
  auto adapters = EnumerateCrossDeckVdaAdapters();
  auto legacy = EnumerateUsbmmiddAdapters();
  adapters.insert(adapters.end(), std::make_move_iterator(legacy.begin()),
                  std::make_move_iterator(legacy.end()));
  return adapters;
}

// Compile-time SHA-256 digests of the bundled usbmmidd_v2 driver package.
constexpr std::array<uint8_t, 32> kPinnedDeviceInstaller64Sha256 = {
    0xe9, 0xba, 0xa0, 0x2c, 0xda, 0xe9, 0x21, 0xac, 0xf0, 0xaa, 0xe4,
    0xd8, 0xe8, 0xc2, 0x9a, 0x4c, 0xdf, 0x40, 0x57, 0xab, 0x61, 0xf9,
    0xc6, 0x08, 0x62, 0xb7, 0xcc, 0x43, 0x9e, 0x27, 0x53, 0xf7};
constexpr std::array<uint8_t, 32> kPinnedDeviceInstaller32Sha256 = {
    0x91, 0x8b, 0xe9, 0x0c, 0xcc, 0xf7, 0x0c, 0xcd, 0x20, 0xd4, 0x2f,
    0x56, 0x47, 0x10, 0x33, 0x5f, 0x1b, 0x6a, 0x73, 0x22, 0xec, 0xef,
    0x8e, 0x43, 0x27, 0x37, 0xb6, 0xa4, 0xd2, 0x74, 0x3a, 0x6c};
constexpr std::array<uint8_t, 32> kPinnedUsbmmiddInfSha256 = {
    0xa8, 0x75, 0x0c, 0xa1, 0x5a, 0x86, 0x74, 0x2f, 0x30, 0x12, 0x88,
    0x6c, 0x99, 0x32, 0xbb, 0x97, 0x41, 0x58, 0xcd, 0x2d, 0x97, 0x79,
    0xcf, 0x89, 0x1c, 0x73, 0x0d, 0x97, 0x6a, 0x47, 0x72, 0x6a};
constexpr std::array<uint8_t, 32> kPinnedUsbmmiddCatSha256 = {
    0x47, 0x01, 0x49, 0xc4, 0xcf, 0x99, 0x70, 0xba, 0x59, 0x07, 0x0a,
    0xa7, 0xc9, 0x40, 0x9c, 0x9f, 0x63, 0xa1, 0x57, 0x27, 0xde, 0x99,
    0xba, 0xb5, 0x3e, 0x7e, 0x51, 0xf5, 0x53, 0x10, 0x77, 0x9f};
constexpr std::array<uint8_t, 32> kPinnedUsbmmiddDllX64Sha256 = {
    0xdc, 0x13, 0x5d, 0x67, 0x51, 0x27, 0x11, 0x39, 0x15, 0xa7, 0xe5,
    0xaa, 0x9f, 0xe5, 0x7c, 0x84, 0xed, 0xad, 0x6b, 0xe4, 0x1d, 0x08,
    0x90, 0xb2, 0x65, 0xef, 0x12, 0x4a, 0xb2, 0x6e, 0xa9, 0xe3};
constexpr std::array<uint8_t, 32> kPinnedUsbmmiddDllWin32Sha256 = {
    0x07, 0xce, 0xeb, 0xae, 0xcf, 0x20, 0x3f, 0xef, 0x39, 0x11, 0x75,
    0x76, 0xd8, 0xb4, 0x9d, 0x80, 0x3c, 0x0f, 0xb1, 0xf6, 0xc7, 0xaa,
    0x51, 0x75, 0xa6, 0xeb, 0xab, 0x11, 0x0d, 0x54, 0xfe, 0xd2};

bool IsNonReparseDirectory(const std::filesystem::path& path) {
  const DWORD attrs = GetFileAttributesW(path.c_str());
  if (attrs == INVALID_FILE_ATTRIBUTES) return false;
  if ((attrs & FILE_ATTRIBUTE_DIRECTORY) == 0u) return false;
  if ((attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0u) return false;
  return true;
}

bool IsNonReparseRegularFile(const std::filesystem::path& path) {
  const DWORD attrs = GetFileAttributesW(path.c_str());
  if (attrs == INVALID_FILE_ATTRIBUTES) return false;
  if ((attrs & FILE_ATTRIBUTE_DIRECTORY) != 0u) return false;
  if ((attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0u) return false;
  return true;
}

std::wstring GetFinalPathForHandle(HANDLE handle) {
  if (handle == INVALID_HANDLE_VALUE || handle == nullptr) return {};
  const DWORD required =
      GetFinalPathNameByHandleW(handle, nullptr, 0, FILE_NAME_NORMALIZED);
  if (required == 0u || required > 32768u) return {};
  std::wstring out(required, L'\0');
  const DWORD written = GetFinalPathNameByHandleW(handle, out.data(), required,
                                                  FILE_NAME_NORMALIZED);
  if (written == 0u || written >= required) return {};
  out.resize(written);
  return out;
}

std::wstring GetFinalPathForDirectory(const std::filesystem::path& dir) {
  HANDLE h = CreateFileW(
      dir.c_str(), FILE_READ_ATTRIBUTES,
      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
      OPEN_EXISTING,
      FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
  if (h == INVALID_HANDLE_VALUE) return {};
  BY_HANDLE_FILE_INFORMATION info{};
  std::wstring final_path;
  if (GetFileInformationByHandle(h, &info) &&
      (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0u &&
      (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0u) {
    final_path = GetFinalPathForHandle(h);
  }
  CloseHandle(h);
  return final_path;
}

bool ComputeHandleSha256(HANDLE file_handle, std::array<uint8_t, 32>* digest) {
  if (file_handle == INVALID_HANDLE_VALUE || digest == nullptr) return false;
  HMODULE bcrypt =
      LoadLibraryExW(L"bcrypt.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
  if (!bcrypt) return false;

  using OpenAlgFn = NTSTATUS(WINAPI*)(BCRYPT_ALG_HANDLE*, LPCWSTR, LPCWSTR,
                                      ULONG);
  using CloseAlgFn = NTSTATUS(WINAPI*)(BCRYPT_ALG_HANDLE, ULONG);
  using CreateHashFn = NTSTATUS(WINAPI*)(BCRYPT_ALG_HANDLE, BCRYPT_HASH_HANDLE*,
                                         PUCHAR, ULONG, PUCHAR, ULONG, ULONG);
  using HashDataFn = NTSTATUS(WINAPI*)(BCRYPT_HASH_HANDLE, PUCHAR, ULONG, ULONG);
  using FinishHashFn = NTSTATUS(WINAPI*)(BCRYPT_HASH_HANDLE, PUCHAR, ULONG,
                                         ULONG);
  using DestroyHashFn = NTSTATUS(WINAPI*)(BCRYPT_HASH_HANDLE);

  const auto open_alg = reinterpret_cast<OpenAlgFn>(
      GetProcAddress(bcrypt, "BCryptOpenAlgorithmProvider"));
  const auto close_alg = reinterpret_cast<CloseAlgFn>(
      GetProcAddress(bcrypt, "BCryptCloseAlgorithmProvider"));
  const auto create_hash =
      reinterpret_cast<CreateHashFn>(GetProcAddress(bcrypt, "BCryptCreateHash"));
  const auto hash_data =
      reinterpret_cast<HashDataFn>(GetProcAddress(bcrypt, "BCryptHashData"));
  const auto finish_hash =
      reinterpret_cast<FinishHashFn>(GetProcAddress(bcrypt, "BCryptFinishHash"));
  const auto destroy_hash = reinterpret_cast<DestroyHashFn>(
      GetProcAddress(bcrypt, "BCryptDestroyHash"));
  if (!open_alg || !close_alg || !create_hash || !hash_data || !finish_hash ||
      !destroy_hash) {
    FreeLibrary(bcrypt);
    return false;
  }

  BCRYPT_ALG_HANDLE alg = nullptr;
  BCRYPT_HASH_HANDLE hash = nullptr;
  bool ok = false;
  if (open_alg(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) >= 0 &&
      create_hash(alg, &hash, nullptr, 0, nullptr, 0, 0) >= 0) {
    LARGE_INTEGER zero{};
    if (SetFilePointerEx(file_handle, zero, nullptr, FILE_BEGIN)) {
      std::array<uint8_t, 16384> buffer{};
      DWORD read_bytes = 0;
      bool io_ok = true;
      while (ReadFile(file_handle, buffer.data(),
                      static_cast<DWORD>(buffer.size()), &read_bytes,
                      nullptr)) {
        if (read_bytes == 0u) break;
        if (hash_data(hash, buffer.data(), read_bytes, 0) < 0) {
          io_ok = false;
          break;
        }
      }
      if (io_ok && read_bytes == 0u) {
        ok = finish_hash(hash, digest->data(),
                         static_cast<ULONG>(digest->size()), 0) >= 0;
      }
    }
  }
  if (hash) destroy_hash(hash);
  if (alg) close_alg(alg, 0);
  FreeLibrary(bcrypt);
  return ok;
}

// Opens a bundled usbmmidd package file pinned with FILE_SHARE_READ only (so it
// cannot be modified or replaced while verified/executed), verifies it is not a
// reparse point, confirms its resolved path resides inside |expected_dir_final|,
// and validates its SHA-256 digest against the compile-time pinned hash.
HANDLE OpenAndVerifyPinnedUsbmmiddFile(
    const std::filesystem::path& file_path,
    const std::wstring& expected_dir_final,
    const std::array<uint8_t, 32>& expected_sha256) {
  if (expected_dir_final.empty()) return INVALID_HANDLE_VALUE;
  HANDLE h = CreateFileW(file_path.c_str(), GENERIC_READ, FILE_SHARE_READ,
                         nullptr, OPEN_EXISTING,
                         FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT,
                         nullptr);
  if (h == INVALID_HANDLE_VALUE) return INVALID_HANDLE_VALUE;

  BY_HANDLE_FILE_INFORMATION info{};
  const bool meta_ok =
      GetFileInformationByHandle(h, &info) &&
      (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0u &&
      (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0u;
  if (!meta_ok) {
    CloseHandle(h);
    return INVALID_HANDLE_VALUE;
  }

  const std::wstring file_final = GetFinalPathForHandle(h);
  std::wstring prefix = expected_dir_final;
  if (!prefix.empty() && prefix.back() != L'\\') prefix.push_back(L'\\');
  if (file_final.size() <= prefix.size() ||
      _wcsnicmp(file_final.c_str(), prefix.c_str(), prefix.size()) != 0) {
    CloseHandle(h);
    return INVALID_HANDLE_VALUE;
  }

  std::array<uint8_t, 32> actual{};
  if (!ComputeHandleSha256(h, &actual) || actual != expected_sha256) {
    CloseHandle(h);
    return INVALID_HANDLE_VALUE;
  }
  return h;
}

// Runs "<installer> <arguments>" hidden with the verified bundled package
// directory as the working directory. Rejects reparse points, rejects alternate
// untrusted directories, verifies compile-time SHA-256 digests, and holds
// FILE_SHARE_READ pinning handles until CreateProcessW(CREATE_SUSPENDED) maps
// the verified image.
bool RunUsbmmiddInstaller(const UsbmmiddPackage& package,
                          const std::wstring& arguments, DWORD timeout_ms,
                          std::string* error, bool* restart_required = nullptr) {
  if (!package.Available()) {
    SetError(error, "usbmmidd_package_missing");
    return false;
  }

  const std::filesystem::path exe_dir = CurrentExecutableDirectory();
  if (exe_dir.empty() || !IsNonReparseDirectory(exe_dir)) {
    SetError(error, "usbmmidd_untrusted_directory");
    return false;
  }
  const std::filesystem::path expected_dir = exe_dir / L"usbmmidd_v2";
  if (!IsNonReparseDirectory(expected_dir) ||
      !IsNonReparseDirectory(package.directory)) {
    SetError(error, "usbmmidd_reparse_point_rejected");
    return false;
  }
  const std::wstring expected_dir_final = GetFinalPathForDirectory(expected_dir);
  const std::wstring package_dir_final =
      GetFinalPathForDirectory(package.directory);
  if (expected_dir_final.empty() || package_dir_final.empty() ||
      _wcsicmp(expected_dir_final.c_str(), package_dir_final.c_str()) != 0) {
    SetError(error, "usbmmidd_untrusted_directory");
    return false;
  }

  const std::wstring installer_filename = package.installer.filename().wstring();
  const std::array<uint8_t, 32>* expected_installer_hash = nullptr;
  const std::filesystem::path* arch_dll_rel = nullptr;
  const std::array<uint8_t, 32>* expected_dll_hash = nullptr;
  const std::filesystem::path x64_dll_rel = L"x64\\usbmmIdd.dll";
  const std::filesystem::path win32_dll_rel = L"Win32\\usbmmIdd.dll";
  if (_wcsicmp(installer_filename.c_str(), L"deviceinstaller64.exe") == 0) {
    expected_installer_hash = &kPinnedDeviceInstaller64Sha256;
    arch_dll_rel = &x64_dll_rel;
    expected_dll_hash = &kPinnedUsbmmiddDllX64Sha256;
  } else if (_wcsicmp(installer_filename.c_str(), L"deviceinstaller.exe") == 0) {
    expected_installer_hash = &kPinnedDeviceInstaller32Sha256;
    arch_dll_rel = &win32_dll_rel;
    expected_dll_hash = &kPinnedUsbmmiddDllWin32Sha256;
  } else {
    SetError(error, "usbmmidd_untrusted_installer");
    return false;
  }

  std::vector<HANDLE> pinned_handles;
  auto close_pinned = [&]() {
    for (HANDLE h : pinned_handles) {
      if (h != INVALID_HANDLE_VALUE && h != nullptr) CloseHandle(h);
    }
    pinned_handles.clear();
  };

  HANDLE installer_pin = OpenAndVerifyPinnedUsbmmiddFile(
      package.installer, expected_dir_final, *expected_installer_hash);
  if (installer_pin == INVALID_HANDLE_VALUE) {
    LOG_ERROR("usbmmidd: installer integrity/SHA-256 verification failed");
    SetError(error, "usbmmidd_installer_integrity_failed");
    return false;
  }
  pinned_handles.push_back(installer_pin);

  // Driver installation also reads usbmmidd.inf, usbmmidd.cat and usbmmIdd.dll.
  if (arguments.rfind(L"install", 0) == 0) {
    const std::filesystem::path inf_path = package.directory / kUsbmmiddInfName;
    const std::filesystem::path cat_path = package.directory / L"usbmmidd.cat";
    const std::filesystem::path dll_path = package.directory / *arch_dll_rel;
    const std::filesystem::path dll_dir = dll_path.parent_path();
    if (!IsNonReparseDirectory(dll_dir)) {
      close_pinned();
      SetError(error, "usbmmidd_reparse_point_rejected");
      return false;
    }
    HANDLE inf_pin = OpenAndVerifyPinnedUsbmmiddFile(
        inf_path, expected_dir_final, kPinnedUsbmmiddInfSha256);
    HANDLE cat_pin = OpenAndVerifyPinnedUsbmmiddFile(
        cat_path, expected_dir_final, kPinnedUsbmmiddCatSha256);
    HANDLE dll_pin = OpenAndVerifyPinnedUsbmmiddFile(
        dll_path, expected_dir_final, *expected_dll_hash);
    if (inf_pin != INVALID_HANDLE_VALUE) pinned_handles.push_back(inf_pin);
    if (cat_pin != INVALID_HANDLE_VALUE) pinned_handles.push_back(cat_pin);
    if (dll_pin != INVALID_HANDLE_VALUE) pinned_handles.push_back(dll_pin);
    if (inf_pin == INVALID_HANDLE_VALUE || cat_pin == INVALID_HANDLE_VALUE ||
        dll_pin == INVALID_HANDLE_VALUE) {
      close_pinned();
      LOG_ERROR("usbmmidd: driver package integrity/SHA-256 verification failed");
      SetError(error, "usbmmidd_package_integrity_failed");
      return false;
    }
  }

  std::wstring command_line =
      L"\"" + package.installer.wstring() + L"\" " + arguments;
  STARTUPINFOW startup{};
  startup.cb = sizeof(startup);
  PROCESS_INFORMATION process{};
  const std::wstring working_directory = package.directory.wstring();
  if (!CreateProcessW(package.installer.c_str(), command_line.data(), nullptr,
                      nullptr, FALSE, CREATE_NO_WINDOW | CREATE_SUSPENDED,
                      nullptr, working_directory.c_str(), &startup, &process)) {
    const DWORD code = GetLastError();
    close_pinned();
    // 740 (ERROR_ELEVATION_REQUIRED) is the non-elevated GUI fallback path.
    SetError(error, "usbmmidd_installer_launch_failed:" + std::to_string(code));
    return false;
  }
  ResumeThread(process.hThread);
  CloseHandle(process.hThread);
  const DWORD wait = WaitForSingleObject(process.hProcess, timeout_ms);
  DWORD exit_code = 0;
  if (wait != WAIT_OBJECT_0) {
    TerminateProcess(process.hProcess, 1);
    CloseHandle(process.hProcess);
    close_pinned();
    SetError(error, wait == WAIT_TIMEOUT ? "usbmmidd_installer_timeout"
                                         : "usbmmidd_installer_wait_failed");
    return false;
  }
  GetExitCodeProcess(process.hProcess, &exit_code);
  CloseHandle(process.hProcess);
  close_pinned();
  if (restart_required && exit_code == 1) {
    *restart_required = true;  // DevCon installed the driver and needs a reboot.
    return true;
  }
  if (exit_code != 0) {
    SetError(error, "usbmmidd_installer_exit:" + std::to_string(exit_code));
    return false;
  }
  return true;
}

// Waits until |predicate| holds or the deadline passes.
template <typename Predicate>
bool WaitUntil(DWORD timeout_ms, Predicate predicate) {
  const ULONGLONG deadline = GetTickCount64() + timeout_ms;
  while (true) {
    if (predicate()) return true;
    const ULONGLONG now = GetTickCount64();
    if (now >= deadline) return false;
    Sleep(static_cast<DWORD>(
        (std::min)(static_cast<ULONGLONG>(kInstallerPollIntervalMs),
                   deadline - now)));
  }
}

// The uninstaller removes the driver only when CrossDesk installed it, so a
// driver the user set up for other software is left alone. The helper runs as
// SYSTEM and the in-process path is elevated, so HKLM is writable here; a
// failure only costs a stale device node after uninstall.
void MarkUsbmmiddDriverInstalledByCrossDesk() {
  HKEY key = nullptr;
  const LONG open = RegCreateKeyExW(
      HKEY_LOCAL_MACHINE, kUsbmmiddInstallMarkerKey, 0, nullptr, 0,
      KEY_SET_VALUE | KEY_WOW64_64KEY, nullptr, &key, nullptr);
  if (open != ERROR_SUCCESS) {
    LOG_WARN("usbmmidd: failed to record the driver install marker, error={}",
             open);
    return;
  }
  // A fresh install can replace a pending removal (2) in the uninstaller's view.
  const DWORD value = 1;
  const LONG set = RegSetValueExW(key, kUsbmmiddInstallMarkerValue, 0, REG_DWORD,
                                  reinterpret_cast<const BYTE*>(&value),
                                  sizeof(value));
  RegCloseKey(key);
  if (set != ERROR_SUCCESS) {
    LOG_WARN("usbmmidd: failed to record the driver install marker, error={}",
             set);
  }
}

bool DeviceHasUsbmmiddHardwareId(HDEVINFO device_info,
                                 SP_DEVINFO_DATA* device_data, bool exact = false) {
  DWORD required = 0;
  SetupDiGetDeviceRegistryPropertyW(device_info, device_data, SPDRP_HARDWAREID,
                                    nullptr, nullptr, 0, &required);
  if (required == 0) return false;
  std::vector<wchar_t> buffer(required / sizeof(wchar_t) + 2, L'\0');
  if (!SetupDiGetDeviceRegistryPropertyW(
          device_info, device_data, SPDRP_HARDWAREID, nullptr,
          reinterpret_cast<BYTE*>(buffer.data()),
          static_cast<DWORD>(buffer.size() * sizeof(wchar_t)), nullptr)) {
    return false;
  }
  // REG_MULTI_SZ: hardware ids separated by NUL, terminated by a double NUL.
  for (const wchar_t* id = buffer.data(); *id != L'\0'; id += wcslen(id) + 1) {
    if (exact ? _wcsicmp(id, kUsbmmiddHardwareId) == 0
              : ContainsCaseInsensitive(id, kUsbmmiddHardwareId)) return true;
  }
  return false;
}

bool DeviceHasCrossDeckVdaHardwareIdLocal(HDEVINFO device_info,
                                          SP_DEVINFO_DATA* device_data) {
  DWORD required = 0;
  SetupDiGetDeviceRegistryPropertyW(device_info, device_data, SPDRP_HARDWAREID,
                                    nullptr, nullptr, 0, &required);
  if (required == 0) return false;
  std::vector<wchar_t> buffer(required / sizeof(wchar_t) + 2, L'\0');
  if (!SetupDiGetDeviceRegistryPropertyW(
          device_info, device_data, SPDRP_HARDWAREID, nullptr,
          reinterpret_cast<BYTE*>(buffer.data()),
          static_cast<DWORD>(buffer.size() * sizeof(wchar_t)), nullptr)) {
    return false;
  }
  for (const wchar_t* id = buffer.data(); *id != L'\0'; id += wcslen(id) + 1) {
    if (_wcsicmp(id, vda::kCrossDeckVdaHardwareId) == 0) return true;
  }
  return false;
}

std::vector<VirtualDisplayMode> EnumerateModes(const std::wstring& device) {
  std::vector<VirtualDisplayMode> modes;
  for (DWORD index = 0;; ++index) {
    DEVMODEW mode{};
    mode.dmSize = sizeof(mode);
    if (!EnumDisplaySettingsExW(device.c_str(), index, &mode, 0)) break;
    if (mode.dmBitsPerPel != 32) continue;
    const VirtualDisplayMode candidate{static_cast<int>(mode.dmPelsWidth),
                                       static_cast<int>(mode.dmPelsHeight)};
    if (std::find(modes.begin(), modes.end(), candidate) == modes.end()) {
      modes.push_back(candidate);
    }
  }
  return modes;
}

bool ValidDisplayMode(VirtualDisplayMode mode) {
  return mode.width > 0 && mode.height > 0 && mode.width <= 16384 &&
         mode.height <= 16384;
}

// One atomic registry value keeps the mode and its observation time together.
// HKCU works for a normal GUI; HKLM makes the same record available before
// login to the SYSTEM host. Pick the newest, not an arbitrarily preferred hive.
struct RememberedDisplayMode {
  VirtualDisplayMode mode;
  ULONGLONG observed_at = 0;
};
constexpr wchar_t kRememberedModeValue[] = L"LastAttachedDisplayModeV2";
std::mutex remembered_mode_mutex;
RememberedDisplayMode last_observed_mode;

RememberedDisplayMode ReadRememberedMode(HKEY root) {
  RememberedDisplayMode saved;
  DWORD size = sizeof(saved);
  if (RegGetValueW(root, kUsbmmiddInstallMarkerKey, kRememberedModeValue,
                   RRF_RT_REG_BINARY | RRF_SUBKEY_WOW6464KEY, nullptr, &saved,
                   &size) == ERROR_SUCCESS && size == sizeof(saved) &&
      ValidDisplayMode(saved.mode)) return saved;
  // Migrate the packed value written by earlier versions.
  DWORD packed = 0;
  size = sizeof(packed);
  if (RegGetValueW(root, kUsbmmiddInstallMarkerKey, L"LastAttachedDisplayMode",
                   RRF_RT_REG_DWORD | RRF_SUBKEY_WOW6464KEY, nullptr, &packed,
                   &size) == ERROR_SUCCESS) {
    VirtualDisplayMode mode{static_cast<int>(packed >> 16),
                            static_cast<int>(packed & 0xffff)};
    if (ValidDisplayMode(mode)) return {mode, 0};
  }
  return {};
}

void SaveRememberedMode(HKEY root, const RememberedDisplayMode& record) {
  HKEY key = nullptr;
  if (RegCreateKeyExW(root, kUsbmmiddInstallMarkerKey, 0, nullptr, 0,
                      KEY_SET_VALUE | KEY_WOW64_64KEY, nullptr, &key,
                      nullptr) != ERROR_SUCCESS) return;
  RegSetValueExW(key, kRememberedModeValue, 0, REG_BINARY,
                 reinterpret_cast<const BYTE*>(&record), sizeof(record));
  RegCloseKey(key);
}

struct PhysicalDisplayTarget {
  std::wstring device;
  std::wstring monitor_path;
  DISPLAYCONFIG_PATH_TARGET_INFO target;
  bool cloned = false;
};

std::vector<PhysicalDisplayTarget> ActivePhysicalDisplays(bool* queried) {
  *queried = false;
  for (int attempt = 0; attempt < 4; ++attempt) {
    UINT32 path_count = 0, mode_count = 0;
    if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &path_count,
                                    &mode_count) != ERROR_SUCCESS) break;
    // Once CCD is accessible, a racing/failed topology query is inconclusive.
    // Do not fall back to stale EnumDisplayDevices children in that window.
    *queried = true;
    std::vector<DISPLAYCONFIG_PATH_INFO> paths((std::max)(path_count, 1u));
    std::vector<DISPLAYCONFIG_MODE_INFO> modes((std::max)(mode_count, 1u));
    const LONG result = QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &path_count,
        paths.data(), &mode_count, modes.data(), nullptr);
    if (result == ERROR_INSUFFICIENT_BUFFER) continue;
    if (result != ERROR_SUCCESS) break;
    std::vector<PhysicalDisplayTarget> displays;
    for (UINT32 i = 0; i < path_count; ++i) {
      const auto& path = paths[i];
      if (!(path.flags & DISPLAYCONFIG_PATH_ACTIVE) ||
          !path.targetInfo.targetAvailable ||
          path.targetInfo.outputTechnology == DISPLAYCONFIG_OUTPUT_TECHNOLOGY_INDIRECT_WIRED ||
          path.targetInfo.outputTechnology == DISPLAYCONFIG_OUTPUT_TECHNOLOGY_INDIRECT_VIRTUAL ||
          IsManagedVirtualDisplayTarget(path.targetInfo))
        continue;
      DISPLAYCONFIG_TARGET_DEVICE_NAME target{};
      target.header = {DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME, sizeof(target),
                       path.targetInfo.adapterId, path.targetInfo.id};
      if (DisplayConfigGetDeviceInfo(&target.header) != ERROR_SUCCESS ||
          !HasDisplayTargetIdentity(target)) continue;
      DISPLAYCONFIG_SOURCE_DEVICE_NAME source{};
      source.header = {DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME, sizeof(source),
                       path.sourceInfo.adapterId, path.sourceInfo.id};
      if (DisplayConfigGetDeviceInfo(&source.header) != ERROR_SUCCESS) continue;
      const bool cloned = std::count_if(paths.begin(), paths.begin() + path_count,
          [&](const DISPLAYCONFIG_PATH_INFO& other) {
            return (other.flags & DISPLAYCONFIG_PATH_ACTIVE) &&
                other.sourceInfo.id == path.sourceInfo.id &&
                other.sourceInfo.adapterId.LowPart == path.sourceInfo.adapterId.LowPart &&
                other.sourceInfo.adapterId.HighPart == path.sourceInfo.adapterId.HighPart;
          }) > 1;
      displays.push_back({source.viewGdiDeviceName, target.monitorDevicePath,
                          path.targetInfo, cloned});
    }
    return displays;
  }
  return {};
}

}  // namespace

VirtualDisplayMode QueryAttachedPhysicalDisplayMode(std::wstring* device_name) {
  if (device_name) device_name->clear();
  VirtualDisplayMode attached;
  // RDP creates a display mode for that client, not the console's next boot.
  if (!GetSystemMetrics(SM_REMOTESESSION)) {
    bool queried = false;
    const auto sources = ActivePhysicalDisplays(&queried);
    for (DWORD index = 0;; ++index) {
      DISPLAY_DEVICEW adapter{sizeof(adapter)};
      if (!EnumDisplayDevicesW(nullptr, index, &adapter, 0)) break;
      if (!(adapter.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP) ||
          (adapter.StateFlags & (DISPLAY_DEVICE_MIRRORING_DRIVER |
                                 DISPLAY_DEVICE_REMOTE)) ||
          IsManagedVirtualDisplayAdapter(adapter.DeviceString, adapter.DeviceID)) continue;
      // A converter can retain an active EnumDisplayDevices monitor after its
      // real target disappears. Require the corresponding available CCD path
      // when CCD is accessible; an IDD path must not validate a phantom GPU.
      if (queried && std::none_of(sources.begin(), sources.end(),
          [&](const PhysicalDisplayTarget& source) {
            return _wcsicmp(source.device.c_str(), adapter.DeviceName) == 0;
          })) continue;
      bool present = false;
      for (DWORD child = 0; !present; ++child) {
        DISPLAY_DEVICEW monitor{sizeof(monitor)};
        if (!EnumDisplayDevicesW(adapter.DeviceName, child, &monitor, 0)) break;
        present = (monitor.StateFlags & DISPLAY_DEVICE_ACTIVE) != 0 &&
                  monitor.DeviceID[0] != L'\0' &&
                  !ContainsCaseInsensitive(monitor.DeviceID, L"Default_Monitor");
      }
      DEVMODEW mode{};
      mode.dmSize = sizeof(mode);
      if (!present || !EnumDisplaySettingsExW(adapter.DeviceName, ENUM_CURRENT_SETTINGS, &mode, 0))
        continue;
      const VirtualDisplayMode current{static_cast<int>(mode.dmPelsWidth),
                                       static_cast<int>(mode.dmPelsHeight)};
      if (!ValidDisplayMode(current)) continue;
      if (!ValidDisplayMode(attached) ||
          (adapter.StateFlags & DISPLAY_DEVICE_PRIMARY_DEVICE)) {
        attached = current;
        if (device_name) *device_name = adapter.DeviceName;
      }
      if (adapter.StateFlags & DISPLAY_DEVICE_PRIMARY_DEVICE) break;
    }
  }
  return attached;
}

bool RestoreAttachedPhysicalDisplayModes(std::string* error) {
  if (GetSystemMetrics(SM_REMOTESESSION) || CountManagedVirtualMonitors() != 0) {
    SetError(error, "physical_display_topology_not_ready");
    return false;
  }
  bool queried = false;
  const auto displays = ActivePhysicalDisplays(&queried);
  if (displays.empty()) {
    SetError(error, "physical_display_not_ready");
    return false;
  }
  bool restored = true;
  for (const auto& display : displays) {
    // One source mode affects every cloned target. Do not force a native 4K
    // mode onto another real/third-party screen sharing a 1080p clone source.
    if (display.cloned) {
      LOG_INFO("Physical display '{}': keeping the shared clone mode", Narrow(display.device));
      continue;
    }
    DISPLAYCONFIG_TARGET_PREFERRED_MODE preferred{};
    preferred.header = {DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_PREFERRED_MODE,
        sizeof(preferred), display.target.adapterId, display.target.id};
    const LONG preferred_error = DisplayConfigGetDeviceInfo(&preferred.header);
    DEVMODEW mode{};
    mode.dmSize = sizeof(mode);
    if (preferred_error != ERROR_SUCCESS ||
        !ValidDisplayMode({static_cast<int>(preferred.width), static_cast<int>(preferred.height)}) ||
        !EnumDisplaySettingsExW(display.device.c_str(), ENUM_CURRENT_SETTINGS, &mode, 0)) {
      SetError(error, "physical_display_preferred_mode_unavailable:" + std::to_string(preferred_error));
      restored = false;
      continue;
    }
    DWORD width = preferred.width, height = preferred.height;
    if (mode.dmDisplayOrientation == DMDO_90 || mode.dmDisplayOrientation == DMDO_270)
      std::swap(width, height);
    if (mode.dmPelsWidth == width && mode.dmPelsHeight == height) continue;
    const DWORD old_width = mode.dmPelsWidth, old_height = mode.dmPelsHeight;
    mode.dmPelsWidth = width;
    mode.dmPelsHeight = height;
    // Do not reuse the phantom's timing, change the primary screen/position,
    // or write this temporary recovery into the user's persistent settings.
    mode.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_BITSPERPEL | DM_DISPLAYORIENTATION;
    LONG result = ChangeDisplaySettingsExW(display.device.c_str(), &mode, nullptr, CDS_TEST, nullptr);
    if (result == DISP_CHANGE_SUCCESSFUL) {
      // Display numbers may be recycled during hotplug. Validate the target
      // identity again after CDS_TEST before changing this source's mode.
      const auto current = ActivePhysicalDisplays(&queried);
      const bool same_target = std::any_of(current.begin(), current.end(),
          [&](const PhysicalDisplayTarget& target) {
            return !target.cloned && target.device == display.device &&
                target.monitor_path == display.monitor_path &&
                target.target.id == display.target.id &&
                target.target.adapterId.LowPart == display.target.adapterId.LowPart &&
                target.target.adapterId.HighPart == display.target.adapterId.HighPart;
          });
      if (!same_target || CountManagedVirtualMonitors() != 0) {
        SetError(error, "physical_display_changed_during_restore");
        restored = false;
        continue;
      }
      result = ChangeDisplaySettingsExW(display.device.c_str(), &mode, nullptr, 0, nullptr);
    }
    if (result != DISP_CHANGE_SUCCESSFUL) {
      SetError(error, "physical_display_mode_change_failed:" + std::to_string(result));
      restored = false;
      continue;
    }
    DEVMODEW applied{};
    applied.dmSize = sizeof(applied);
    if (!EnumDisplaySettingsExW(display.device.c_str(), ENUM_CURRENT_SETTINGS, &applied, 0) ||
        applied.dmPelsWidth != width || applied.dmPelsHeight != height) {
      SetError(error, "physical_display_mode_not_applied");
      restored = false;
      continue;
    }
    LOG_INFO("Physical display '{}' restored from {}x{} to preferred {}x{}",
             Narrow(display.device), old_width, old_height, width, height);
  }
  return restored;
}

VirtualDisplayMode ResolveVirtualDisplayMode(bool remember_attached) {
  std::lock_guard lock(remembered_mode_mutex);
  RememberedDisplayMode saved = last_observed_mode;
  for (HKEY root : {HKEY_LOCAL_MACHINE, HKEY_CURRENT_USER}) {
    const auto record = ReadRememberedMode(root);
    if (ValidDisplayMode(record.mode) &&
        (!ValidDisplayMode(saved.mode) || record.observed_at > saved.observed_at))
      saved = record;
  }
  // A reattached physical screen may temporarily clone the fallback monitor.
  // Do not let that temporary desktop mode replace the original observation.
  const auto attached = remember_attached && CountManagedVirtualMonitors() == 0
                            ? QueryAttachedPhysicalDisplayMode()
                            : VirtualDisplayMode{};
  if (ValidDisplayMode(attached)) {
    if (attached != saved.mode) {
      FILETIME now{};
      GetSystemTimeAsFileTime(&now);
      saved = {attached, (static_cast<ULONGLONG>(now.dwHighDateTime) << 32) |
                             now.dwLowDateTime};
      LOG_INFO("Remembered attached display mode: {}x{}", attached.width,
               attached.height);
    }
    // Also propagate a record first observed by another process/hive. Avoid
    // repeated writes on the display probe's steady-state path.
    for (HKEY root : {HKEY_CURRENT_USER, HKEY_LOCAL_MACHINE}) {
      const auto record = ReadRememberedMode(root);
      if (record.mode != saved.mode || record.observed_at != saved.observed_at)
        SaveRememberedMode(root, saved);
    }
  }
  last_observed_mode = saved;  // Still usable when neither hive is writable.
  return ValidDisplayMode(saved.mode) ? saved.mode : kDefaultVirtualDisplayMode;
}

UsbmmiddPackage LocateUsbmmiddPackage() {
  UsbmmiddPackage package;
  const std::filesystem::path base = CurrentExecutableDirectory();
  if (base.empty() || !IsNonReparseDirectory(base)) return package;
  // A 32-bit CrossDesk process can run on a 64-bit Windows installation.
  SYSTEM_INFO system{};
  GetNativeSystemInfo(&system);
  const auto installer_name =
      system.wProcessorArchitecture == PROCESSOR_ARCHITECTURE_INTEL
          ? L"deviceinstaller.exe"
          : L"deviceinstaller64.exe";
  // Only accept the canonical bundled usbmmidd_v2 directory next to our own
  // executable (never blindly search alternate writable directories) and reject
  // symlinks / junctions / reparse points.
  const std::filesystem::path directory = base / kUsbmmiddPackageDirectories[0];
  if (!IsNonReparseDirectory(directory)) return package;
  const std::filesystem::path installer = directory / installer_name;
  if (!IsNonReparseRegularFile(installer)) return package;
  package.directory = directory;
  package.installer = installer;
  const std::filesystem::path inf = directory / kUsbmmiddInfName;
  if (IsNonReparseRegularFile(inf)) package.inf = inf;
  return package;
}

bool ReadWindowsDisplayConfig(UINT32 flags, std::vector<DISPLAYCONFIG_PATH_INFO>& paths,
                              std::vector<DISPLAYCONFIG_MODE_INFO>& modes) {
  for (int retry = 0; retry < 4; ++retry) {
    UINT32 p = 0, m = 0;
    if (GetDisplayConfigBufferSizes(flags, &p, &m) != ERROR_SUCCESS) return false;
    paths.resize((std::max)(p, 1u));
    modes.resize((std::max)(m, 1u));
    DISPLAYCONFIG_TOPOLOGY_ID topology{};
    const LONG result = QueryDisplayConfig(flags, &p, paths.data(), &m, modes.data(),
                                            flags & QDC_DATABASE_CURRENT ? &topology : nullptr);
    if (result == ERROR_INSUFFICIENT_BUFFER) continue;
    if (result != ERROR_SUCCESS) return false;
    paths.resize(p);
    modes.resize(m);
    return true;
  }
  return false;
}

int CountUsbmmiddMonitors() {
  int count = 0;
  for (const auto& adapter : EnumerateUsbmmiddAdapters()) {
    if (adapter.attached_to_desktop) ++count;
  }
  return count;
}

std::wstring FindUsbmmiddDisplayDeviceName() {
  for (const auto& adapter : EnumerateUsbmmiddAdapters()) {
    if (adapter.attached_to_desktop) return adapter.device_name;
  }
  return {};
}

bool IsUsbmmiddDisplayDevice(const std::wstring& device_name) {
  for (const auto& adapter : EnumerateUsbmmiddAdapters()) {
    if (adapter.attached_to_desktop &&
        _wcsicmp(adapter.device_name.c_str(), device_name.c_str()) == 0)
      return true;
  }
  return false;
}

// Identify the TARGET adapter. A mirrored physical target can share a GDI
// source with the virtual monitor; a source name alone cannot isolate it.
bool IsUsbmmiddDisplayTarget(const DISPLAYCONFIG_PATH_TARGET_INFO& target) {
  DISPLAYCONFIG_ADAPTER_NAME adapter{};
  adapter.header = {DISPLAYCONFIG_DEVICE_INFO_GET_ADAPTER_NAME, sizeof(adapter), target.adapterId, 0};
  if (DisplayConfigGetDeviceInfo(&adapter.header)) return false;
  HDEVINFO set = SetupDiCreateDeviceInfoList(nullptr, nullptr);
  if (set == INVALID_HANDLE_VALUE) return false;
  SP_DEVICE_INTERFACE_DATA iface{sizeof(iface)};
  SP_DEVINFO_DATA device{sizeof(device)};
  bool found = false;
  if (SetupDiOpenDeviceInterfaceW(set, adapter.adapterDevicePath, 0, &iface)) {
    DWORD needed = 0;
    SetupDiGetDeviceInterfaceDetailW(set, &iface, nullptr, 0, &needed, nullptr);
    std::vector<BYTE> buffer(needed);
    if (needed >= sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W)) {
      auto detail = reinterpret_cast<SP_DEVICE_INTERFACE_DETAIL_DATA_W*>(buffer.data());
      detail->cbSize = sizeof(*detail);
      found = SetupDiGetDeviceInterfaceDetailW(set, &iface, detail, needed, nullptr, &device) &&
              DeviceHasUsbmmiddHardwareId(set, &device, true);
    }
  }
  SetupDiDestroyDeviceInfoList(set);
  return found;
}

int CountCrossDeckVdaMonitors() {
  int count = 0;
  for (const auto& adapter : EnumerateCrossDeckVdaAdapters()) {
    if (adapter.attached_to_desktop) ++count;
  }
  return count;
}

std::wstring FindCrossDeckVdaDisplayDeviceName() {
  for (const auto& adapter : EnumerateCrossDeckVdaAdapters()) {
    if (adapter.attached_to_desktop) return adapter.device_name;
  }
  return {};
}

bool IsCrossDeckVdaDisplayDevice(const std::wstring& device_name) {
  for (const auto& adapter : EnumerateCrossDeckVdaAdapters()) {
    if (adapter.attached_to_desktop &&
        _wcsicmp(adapter.device_name.c_str(), device_name.c_str()) == 0) {
      return true;
    }
  }
  return false;
}

bool IsCrossDeckVdaDisplayTarget(const DISPLAYCONFIG_PATH_TARGET_INFO& target) {
  DISPLAYCONFIG_ADAPTER_NAME adapter{};
  adapter.header = {DISPLAYCONFIG_DEVICE_INFO_GET_ADAPTER_NAME, sizeof(adapter),
                    target.adapterId, 0};
  if (DisplayConfigGetDeviceInfo(&adapter.header) != ERROR_SUCCESS) {
    return false;
  }
  if (IsCrossDeckVdaAdapterDevicePath(adapter.adapterDevicePath)) {
    return true;
  }
  HDEVINFO set = SetupDiCreateDeviceInfoList(nullptr, nullptr);
  if (set == INVALID_HANDLE_VALUE) return false;
  SP_DEVICE_INTERFACE_DATA iface{sizeof(iface)};
  SP_DEVINFO_DATA device{sizeof(device)};
  bool found = false;
  if (SetupDiOpenDeviceInterfaceW(set, adapter.adapterDevicePath, 0, &iface)) {
    DWORD needed = 0;
    SetupDiGetDeviceInterfaceDetailW(set, &iface, nullptr, 0, &needed, nullptr);
    std::vector<BYTE> buffer(needed);
    if (needed >= sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W)) {
      auto detail =
          reinterpret_cast<SP_DEVICE_INTERFACE_DETAIL_DATA_W*>(buffer.data());
      detail->cbSize = sizeof(*detail);
      found = SetupDiGetDeviceInterfaceDetailW(set, &iface, detail, needed,
                                               nullptr, &device) &&
              DeviceHasCrossDeckVdaHardwareIdLocal(set, &device);
    }
  }
  SetupDiDestroyDeviceInfoList(set);
  return found;
}

bool FindCrossDeckVdaDeviceNameForTarget(const LUID& adapter_luid,
                                         UINT32 target_id,
                                         std::wstring* device_out,
                                         bool* cloned_out) {
  if (device_out != nullptr) device_out->clear();
  if (cloned_out != nullptr) *cloned_out = false;
  std::vector<DISPLAYCONFIG_PATH_INFO> paths;
  std::vector<DISPLAYCONFIG_MODE_INFO> modes;
  if (!ReadWindowsDisplayConfig(QDC_ONLY_ACTIVE_PATHS | QDC_VIRTUAL_MODE_AWARE,
                                paths, modes)) {
    return false;
  }
  for (const auto& path : paths) {
    if (!(path.flags & DISPLAYCONFIG_PATH_ACTIVE) ||
        !path.targetInfo.targetAvailable) {
      continue;
    }
    if (path.targetInfo.adapterId.HighPart != adapter_luid.HighPart ||
        path.targetInfo.adapterId.LowPart != adapter_luid.LowPart ||
        path.targetInfo.id != target_id) {
      continue;
    }
    const auto shared_count = std::count_if(
        paths.begin(), paths.end(), [&](const DISPLAYCONFIG_PATH_INFO& other) {
          return (other.flags & DISPLAYCONFIG_PATH_ACTIVE) &&
                 other.sourceInfo.id == path.sourceInfo.id &&
                 other.sourceInfo.adapterId.LowPart ==
                     path.sourceInfo.adapterId.LowPart &&
                 other.sourceInfo.adapterId.HighPart ==
                     path.sourceInfo.adapterId.HighPart;
        });
    if (shared_count > 1) {
      if (cloned_out != nullptr) *cloned_out = true;
      return false;
    }
    DISPLAYCONFIG_SOURCE_DEVICE_NAME source{};
    source.header = {DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME, sizeof(source),
                     path.sourceInfo.adapterId, path.sourceInfo.id};
    if (DisplayConfigGetDeviceInfo(&source.header) != ERROR_SUCCESS) {
      return false;
    }
    const std::wstring gdi_name = source.viewGdiDeviceName;
    if (gdi_name.empty() || !IsCrossDeckVdaDisplayDevice(gdi_name)) {
      return false;
    }
    if (device_out != nullptr) *device_out = gdi_name;
    return true;
  }
  return false;
}

int CountManagedVirtualMonitors() {
  return CountCrossDeckVdaMonitors() + CountUsbmmiddMonitors();
}

std::wstring FindManagedVirtualDisplayDeviceName() {
  std::wstring vda_dev = FindCrossDeckVdaDisplayDeviceName();
  if (!vda_dev.empty()) return vda_dev;
  return FindUsbmmiddDisplayDeviceName();
}

bool IsManagedVirtualDisplayDevice(const std::wstring& device_name) {
  return IsCrossDeckVdaDisplayDevice(device_name) ||
         IsUsbmmiddDisplayDevice(device_name);
}

bool IsManagedVirtualDisplayTarget(
    const DISPLAYCONFIG_PATH_TARGET_INFO& target) {
  return IsCrossDeckVdaDisplayTarget(target) || IsUsbmmiddDisplayTarget(target);
}

DWORD InstallPreferredVirtualDisplayDriver(
    std::string* error, VirtualDisplayBackendKind* installed_kind_out) {
  if (installed_kind_out != nullptr) {
    *installed_kind_out = VirtualDisplayBackendKind::kNone;
  }
  if (!IsCrossDeckVdaPolicyBlocked() &&
      vda::IsCurrentSystemEligibleForCrossDeckVda()) {
    const vda::CrossDeckVdaPackage vda_pkg = vda::LocateCrossDeckVdaPackage();
    if (vda_pkg.Available()) {
      const vda::CrossDeckVdaInstallResult vda_res =
          vda::InstallCrossDeckVdaDriver(vda_pkg);
      if (vda_res.status == vda::CrossDeckVdaInstallStatus::kSuccess) {
        ClearCrossDeckVdaPolicyBlocked();
        if (installed_kind_out != nullptr) {
          *installed_kind_out = VirtualDisplayBackendKind::kCrossDeckVda;
        }
        return ERROR_SUCCESS;
      }
      if (vda_res.status == vda::CrossDeckVdaInstallStatus::kRebootRequired) {
        if (installed_kind_out != nullptr) {
          *installed_kind_out = VirtualDisplayBackendKind::kCrossDeckVda;
        }
        SetError(error, vda_res.error.empty() ? "vda_driver_restart_required"
                                              : vda_res.error);
        return ERROR_SUCCESS_REBOOT_REQUIRED;
      }
      if (vda_res.status == vda::CrossDeckVdaInstallStatus::kCertTampered) {
        SetError(error, vda_res.error.empty() ? "vda_cert_thumbprint_mismatch"
                                              : vda_res.error);
        return ERROR_INVALID_DATA;
      }
      if (vda_res.status ==
          vda::CrossDeckVdaInstallStatus::kElevationRequired) {
        SetError(error, "vda_elevation_required");
        return ERROR_ELEVATION_REQUIRED;
      }
      if (vda_res.status == vda::CrossDeckVdaInstallStatus::kBlockedByPolicy) {
        MarkCrossDeckVdaPolicyBlocked();
      }
      LOG_WARN("CrossDeckVda: install returned '{}' (status={}); falling back "
               "to usbmmidd_v2",
               vda_res.error, static_cast<int>(vda_res.status));
    } else {
      LOG_INFO("CrossDeckVda: package not bundled; falling back to usbmmidd_v2");
    }
  }

  const UsbmmiddPackage usb_pkg = LocateUsbmmiddPackage();
  const DWORD usb_rc = InstallUsbmmiddDriver(usb_pkg, error);
  if ((usb_rc == ERROR_SUCCESS || usb_rc == ERROR_SUCCESS_REBOOT_REQUIRED) &&
      installed_kind_out != nullptr) {
    *installed_kind_out = VirtualDisplayBackendKind::kUsbmmidd;
  }
  return usb_rc;
}

bool IsUsbmmiddDriverInstalled() {
  const HDEVINFO device_info = SetupDiGetClassDevsW(
      &GUID_DEVCLASS_DISPLAY, nullptr, nullptr, DIGCF_PRESENT);
  if (device_info == INVALID_HANDLE_VALUE) {
    // Fall back to the adapter list; it misses an installed-but-idle driver.
    return !EnumerateUsbmmiddAdapters().empty();
  }
  bool installed = false;
  SP_DEVINFO_DATA device_data{};
  device_data.cbSize = sizeof(device_data);
  for (DWORD index = 0;
       !installed && SetupDiEnumDeviceInfo(device_info, index, &device_data);
       ++index) {
    installed = DeviceHasUsbmmiddHardwareId(device_info, &device_data);
  }
  SetupDiDestroyDeviceInfoList(device_info);
  return installed || !EnumerateUsbmmiddAdapters().empty();
}

UsbmmiddStatus QueryUsbmmiddStatus() {
  UsbmmiddStatus status;
  const UsbmmiddPackage package = LocateUsbmmiddPackage();
  status.package_available = package.Available();
  status.package_directory = Narrow(package.directory.wstring());
  status.driver_installed = IsUsbmmiddDriverInstalled();
  status.plugged_monitors = CountUsbmmiddMonitors();
  return status;
}

DWORD InstallUsbmmiddDriver(const UsbmmiddPackage& package, std::string* error) {
  if (IsUsbmmiddDriverInstalled()) return ERROR_SUCCESS;
  if (package.inf.empty()) {
    SetError(error, "usbmmidd_inf_missing");
    return ERROR_FILE_NOT_FOUND;
  }
  LOG_INFO("usbmmidd: installing driver from '{}'",
           Narrow(package.directory.wstring()));
  const std::wstring arguments = L"install \"" + package.inf.wstring() +
                                 L"\" " + kUsbmmiddHardwareId;
  bool restart_required = false;
  if (!RunUsbmmiddInstaller(package, arguments, kDriverInstallTimeoutMs,
                            error, &restart_required)) {
    return ERROR_INSTALL_FAILURE;
  }
  if (restart_required) {
    MarkUsbmmiddDriverInstalledByCrossDesk();
    SetError(error, "usbmmidd_driver_restart_required");
    return ERROR_SUCCESS_REBOOT_REQUIRED;
  }
  if (!WaitUntil(5000, IsUsbmmiddDriverInstalled)) {
    SetError(error, "usbmmidd_driver_not_present_after_install");
    return ERROR_INSTALL_FAILURE;
  }
  MarkUsbmmiddDriverInstalledByCrossDesk();
  return ERROR_SUCCESS;
}

namespace {
using TargetSet = std::set<UsbmmiddPlug::Target>;

// One connected target can have several possible source paths. An inactive
// target still occupies a connector in the driver until it is unplugged.
std::optional<TargetSet> ConnectedUsbmmiddTargets() {
  std::vector<DISPLAYCONFIG_PATH_INFO> paths;
  std::vector<DISPLAYCONFIG_MODE_INFO> modes;
  // Track the same target adapter as the privacy guard, including in clone mode.
  if (!ReadWindowsDisplayConfig(QDC_ALL_PATHS | QDC_VIRTUAL_MODE_AWARE, paths, modes))
    return std::nullopt;
  TargetSet targets;
  for (const auto& path : paths) {
    const auto& target = path.targetInfo;
    if (target.targetAvailable && IsUsbmmiddDisplayTarget(target))
      targets.emplace(target.adapterId.HighPart, target.adapterId.LowPart, target.id);
  }
  return targets;
}

// usbmmidd reads numbered REG_SZ values when enableidd plugs a connector.
// Keep a free slot just for that operation, including the wait for arrival.
struct TemporaryMonitorMode {
  HANDLE mutex = nullptr;
  bool locked = false;
  HKEY key = nullptr;
  std::wstring slot, value;

  LONG Read(const wchar_t* name, wchar_t (&buffer)[32]) const {
    DWORD size = sizeof(buffer);
    return RegGetValueW(key, nullptr, name, RRF_RT_REG_SZ, nullptr, buffer, &size);
  }

  LONG Prepare(VirtualDisplayMode mode) {
    if (!ValidDisplayMode(mode)) return ERROR_INVALID_PARAMETER;
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
            L"D:P(A;;GA;;;SY)(A;;GA;;;BA)", SDDL_REVISION_1, &sd, nullptr)) {
      return static_cast<LONG>(GetLastError());
    }
    SECURITY_ATTRIBUTES sa{sizeof(sa), sd, FALSE};
    mutex = CreateMutexW(&sa, FALSE, L"Global\\CrossDeck.UsbmmiddModeTable");
    LocalFree(sd);
    if (!mutex) return static_cast<LONG>(GetLastError());
    PSID owner_sid = nullptr;
    PSECURITY_DESCRIPTOR owner_sd = nullptr;
    const DWORD sec_rc = GetSecurityInfo(mutex, SE_KERNEL_OBJECT,
                                         OWNER_SECURITY_INFORMATION, &owner_sid,
                                         nullptr, nullptr, nullptr, &owner_sd);
    const bool owner_ok =
        sec_rc == ERROR_SUCCESS && owner_sid != nullptr &&
        (IsWellKnownSid(owner_sid, WinLocalSystemSid) != FALSE ||
         IsWellKnownSid(owner_sid, WinBuiltinAdministratorsSid) != FALSE);
    if (owner_sd != nullptr) LocalFree(owner_sd);
    if (!owner_ok) {
      CloseHandle(mutex);
      mutex = nullptr;
      return ERROR_ACCESS_DENIED;
    }
    const DWORD wait = WaitForSingleObject(mutex, 2000);
    locked = wait == WAIT_OBJECT_0 || wait == WAIT_ABANDONED;
    if (!locked) return wait == WAIT_FAILED ? GetLastError() : ERROR_BUSY;
    constexpr wchar_t modes_key[] =
        L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion\\WUDF\\Services\\usbmmIdd\\Parameters\\Monitors";
    LONG result = RegOpenKeyExW(HKEY_LOCAL_MACHINE, modes_key, 0,
                                KEY_QUERY_VALUE | KEY_SET_VALUE | KEY_WOW64_64KEY, &key);
    if (result != ERROR_SUCCESS) return result;
    value = std::to_wstring(mode.width) + L"," + std::to_wstring(mode.height);
    std::wstring free_slot;
    for (int i = 0; i < 10; ++i) {
      const auto name = std::to_wstring(i);
      wchar_t current[32]{};
      result = Read(name.c_str(), current);
      if (result == ERROR_SUCCESS && value == current) return ERROR_SUCCESS;
      if (result == ERROR_FILE_NOT_FOUND && free_slot.empty()) free_slot = name;
    }
    if (free_slot.empty()) return ERROR_NO_MORE_ITEMS;
    result = RegSetValueExW(key, free_slot.c_str(), 0, REG_SZ,
                            reinterpret_cast<const BYTE*>(value.c_str()),
                            static_cast<DWORD>((value.size() + 1) * sizeof(wchar_t)));
    if (result == ERROR_SUCCESS) slot = free_slot;
    return result;
  }

  ~TemporaryMonitorMode() {
    wchar_t current[32]{};
    if (!slot.empty() && Read(slot.c_str(), current) == ERROR_SUCCESS && value == current) {
      const LONG result = RegDeleteValueW(key, slot.c_str());
      if (result != ERROR_SUCCESS) LOG_WARN("usbmmidd: cannot clear temporary mode, error={}", result);
    }
    if (key) RegCloseKey(key);
    if (locked) ReleaseMutex(mutex);
    if (mutex) CloseHandle(mutex);
  }
};

// Finds the active GDI device name for a specific usbmmidd CCD target and
// rejects any target sharing its source with another active display (clone).
bool FindUnclonedUsbmmiddDeviceForTarget(const UsbmmiddPlug::Target& target,
                                         std::wstring* device_out,
                                         bool* cloned_out) {
  if (device_out) device_out->clear();
  if (cloned_out) *cloned_out = false;
  std::vector<DISPLAYCONFIG_PATH_INFO> paths;
  std::vector<DISPLAYCONFIG_MODE_INFO> modes;
  if (!ReadWindowsDisplayConfig(QDC_ONLY_ACTIVE_PATHS | QDC_VIRTUAL_MODE_AWARE,
                                paths, modes)) {
    return false;
  }
  for (const auto& path : paths) {
    if (!(path.flags & DISPLAYCONFIG_PATH_ACTIVE) ||
        !path.targetInfo.targetAvailable) {
      continue;
    }
    const UsbmmiddPlug::Target candidate(path.targetInfo.adapterId.HighPart,
                                         path.targetInfo.adapterId.LowPart,
                                         path.targetInfo.id);
    if (candidate != target) continue;
    const auto shared_count = std::count_if(
        paths.begin(), paths.end(), [&](const DISPLAYCONFIG_PATH_INFO& other) {
          return (other.flags & DISPLAYCONFIG_PATH_ACTIVE) &&
                 other.sourceInfo.id == path.sourceInfo.id &&
                 other.sourceInfo.adapterId.LowPart ==
                     path.sourceInfo.adapterId.LowPart &&
                 other.sourceInfo.adapterId.HighPart ==
                     path.sourceInfo.adapterId.HighPart;
        });
    if (shared_count > 1) {
      if (cloned_out) *cloned_out = true;
      return false;
    }
    DISPLAYCONFIG_SOURCE_DEVICE_NAME source{};
    source.header = {DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME, sizeof(source),
                     path.sourceInfo.adapterId, path.sourceInfo.id};
    if (DisplayConfigGetDeviceInfo(&source.header) != ERROR_SUCCESS) {
      return false;
    }
    const std::wstring gdi_name = source.viewGdiDeviceName;
    if (gdi_name.empty() || !IsUsbmmiddDisplayDevice(gdi_name)) return false;
    if (device_out) *device_out = gdi_name;
    return true;
  }
  return false;
}

bool IsManagedVirtualDeviceClonedWithPhysical(const std::wstring& device_name) {
  std::vector<DISPLAYCONFIG_PATH_INFO> paths;
  std::vector<DISPLAYCONFIG_MODE_INFO> modes;
  if (!ReadWindowsDisplayConfig(QDC_ONLY_ACTIVE_PATHS | QDC_VIRTUAL_MODE_AWARE,
                                paths, modes)) {
    return true;  // Fail closed when display topology cannot be inspected.
  }
  bool matched = false;
  for (const auto& path : paths) {
    if (!(path.flags & DISPLAYCONFIG_PATH_ACTIVE) ||
        !path.targetInfo.targetAvailable) {
      continue;
    }
    DISPLAYCONFIG_SOURCE_DEVICE_NAME source{};
    source.header = {DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME, sizeof(source),
                     path.sourceInfo.adapterId, path.sourceInfo.id};
    if (DisplayConfigGetDeviceInfo(&source.header) != ERROR_SUCCESS) continue;
    if (_wcsicmp(source.viewGdiDeviceName, device_name.c_str()) != 0) continue;
    matched = true;
    if (!IsManagedVirtualDisplayTarget(path.targetInfo)) return true;
  }
  return !matched;
}

template <typename Arrived>
bool PlugAndWait(const UsbmmiddPackage& package, DWORD timeout_ms, int before,
                 Arrived arrived, std::string* error, int* plugged = nullptr) {
  if (before >= kUsbmmiddMaxMonitors) {
    SetError(error, "usbmmidd_monitor_limit");
    return false;
  }
  if (!RunUsbmmiddInstaller(package, L"enableidd 1",
                            kInstallerCommandTimeoutMs, error)) {
    return false;
  }
  if (plugged) *plugged = 1;  // Even if the subsequent display query times out.
  if (!WaitUntil(timeout_ms, arrived)) {
    SetError(error, "usbmmidd_monitor_not_attached");
    return false;
  }
  return true;
}

}  // namespace

int CountConnectedUsbmmiddTargets() {
  const auto targets = ConnectedUsbmmiddTargets();
  return targets ? static_cast<int>(targets->size()) : -1;
}

bool PlugUsbmmiddMonitor(const UsbmmiddPackage& package, DWORD timeout_ms,
                         std::string* error) {
  const int before = CountUsbmmiddMonitors();
  return PlugAndWait(package, timeout_ms, before,
                     [before] { return CountUsbmmiddMonitors() > before; }, error);
}

bool UnplugUsbmmiddMonitor(const UsbmmiddPackage& package, DWORD timeout_ms,
                           std::string* error) {
  auto count_monitors = CountConnectedUsbmmiddTargets;
  int before = count_monitors();
  if (before <= 0) {  // Keep the GDI fallback for headless and legacy drivers.
    count_monitors = CountUsbmmiddMonitors;
    before = count_monitors();
  }
  if (before == 0) return true;
  if (!RunUsbmmiddInstaller(package, L"enableidd 0", kInstallerCommandTimeoutMs, error))
    return false;
  if (!WaitUntil(timeout_ms, [=] {
        const int remaining = count_monitors();
        return remaining >= 0 && remaining < before;
      })) {
    SetError(error, "usbmmidd_monitor_still_attached");
    return false;
  }
  return true;
}

bool ChooseUsbmmiddDisplayMode(const std::wstring& device,
                              VirtualDisplayMode requested, VirtualDisplayMode* chosen) {
  return ChooseVirtualDisplayMode(EnumerateModes(device), requested, chosen);
}

bool ChooseManagedVirtualDisplayMode(const std::wstring& device,
                                     VirtualDisplayMode requested,
                                     VirtualDisplayMode* chosen) {
  return ChooseVirtualDisplayMode(EnumerateModes(device), requested, chosen);
}

bool UsbmmiddDeviceSupportsMode(const std::wstring& device_name, int width,
                                int height) {
  if (device_name.empty() || width <= 0 || height <= 0) return false;
  const auto modes = EnumerateModes(device_name);
  const VirtualDisplayMode wanted{width, height};
  return std::find(modes.begin(), modes.end(), wanted) != modes.end();
}

bool ApplyManagedVirtualDisplayMode(VirtualDisplayMode requested,
                                    std::string* error) {
  std::wstring device;
  for (const auto& adapter : EnumerateManagedVirtualAdapters()) {
    if (adapter.attached_to_desktop) {
      device = adapter.device_name;
      break;
    }
  }
  if (device.empty()) {
    SetError(error, "virtual_monitor_not_attached");
    return false;
  }
  // Recheck immediately before changing a mode: a physical monitor can return
  // while the driver is being installed/plugged. A cloned topology could resize
  // that monitor too; the capture owner will retire its fallback instead.
  if (ValidDisplayMode(QueryAttachedPhysicalDisplayMode())) {
    SetError(error, "physical_display_present");
    return false;
  }
  VirtualDisplayMode chosen;
  if (!ChooseManagedVirtualDisplayMode(device, requested, &chosen)) {
    SetError(error, "virtual_display_no_modes");
    return false;
  }
  DEVMODEW current{};
  current.dmSize = sizeof(current);
  if (EnumDisplaySettingsExW(device.c_str(), ENUM_CURRENT_SETTINGS, &current,
                             0) &&
      static_cast<int>(current.dmPelsWidth) == chosen.width &&
      static_cast<int>(current.dmPelsHeight) == chosen.height) {
    return true;
  }
  DEVMODEW mode{};
  mode.dmSize = sizeof(mode);
  mode.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_BITSPERPEL;
  mode.dmPelsWidth = static_cast<DWORD>(chosen.width);
  mode.dmPelsHeight = static_cast<DWORD>(chosen.height);
  mode.dmBitsPerPel = 32;
  const LONG result = ChangeDisplaySettingsExW(device.c_str(), &mode, nullptr,
                                               0, nullptr);
  if (result != DISP_CHANGE_SUCCESSFUL) {
    SetError(error, "virtual_display_mode_change_failed:" + std::to_string(result));
    return false;
  }
  LOG_INFO("virtual display: '{}' set to {}x{} (requested {}x{})",
           Narrow(device), chosen.width, chosen.height, requested.width,
           requested.height);
  return true;
}

bool ApplyUsbmmiddDisplayMode(VirtualDisplayMode requested,
                              std::string* error) {
  return ApplyManagedVirtualDisplayMode(requested, error);
}

bool ApplyManagedVirtualDisplayModeOnDevice(
    const std::wstring& device_name, VirtualDisplayMode requested,
    VirtualDisplayMode* applied_mode_out, std::string* error) {
  if (applied_mode_out) *applied_mode_out = {};
  if (device_name.empty() || !IsManagedVirtualDisplayDevice(device_name)) {
    SetError(error, "usbmmidd_monitor_not_attached");
    return false;
  }
  if (IsManagedVirtualDeviceClonedWithPhysical(device_name)) {
    SetError(error, "usbmmidd_target_cloned");
    return false;
  }
  VirtualDisplayMode chosen;
  if (!ChooseManagedVirtualDisplayMode(device_name, requested, &chosen)) {
    SetError(error, "usbmmidd_no_display_modes");
    return false;
  }
  DEVMODEW current{};
  current.dmSize = sizeof(current);
  if (EnumDisplaySettingsExW(device_name.c_str(), ENUM_CURRENT_SETTINGS,
                             &current, 0) &&
      static_cast<int>(current.dmPelsWidth) == chosen.width &&
      static_cast<int>(current.dmPelsHeight) == chosen.height) {
    if (applied_mode_out) *applied_mode_out = chosen;
    return true;
  }
  DEVMODEW mode{};
  mode.dmSize = sizeof(mode);
  mode.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_BITSPERPEL;
  mode.dmPelsWidth = static_cast<DWORD>(chosen.width);
  mode.dmPelsHeight = static_cast<DWORD>(chosen.height);
  mode.dmBitsPerPel = 32;
  if (current.dmFields & DM_POSITION) {
    mode.dmPosition = current.dmPosition;
    mode.dmFields |= DM_POSITION;
  }
  if (current.dmFields & DM_DISPLAYORIENTATION) {
    mode.dmDisplayOrientation = current.dmDisplayOrientation;
    mode.dmFields |= DM_DISPLAYORIENTATION;
  }
  // Test first and apply dynamically (dwFlags = 0); never persist in registry.
  const LONG test =
      ChangeDisplaySettingsExW(device_name.c_str(), &mode, nullptr, CDS_TEST,
                               nullptr);
  if (test != DISP_CHANGE_SUCCESSFUL) {
    SetError(error, "usbmmidd_mode_test_failed:" + std::to_string(test));
    return false;
  }
  const LONG result =
      ChangeDisplaySettingsExW(device_name.c_str(), &mode, nullptr, 0, nullptr);
  if (result != DISP_CHANGE_SUCCESSFUL) {
    SetError(error, "usbmmidd_mode_change_failed:" + std::to_string(result));
    return false;
  }
  DEVMODEW applied{};
  applied.dmSize = sizeof(applied);
  if (!EnumDisplaySettingsExW(device_name.c_str(), ENUM_CURRENT_SETTINGS,
                              &applied, 0) ||
      static_cast<int>(applied.dmPelsWidth) != chosen.width ||
      static_cast<int>(applied.dmPelsHeight) != chosen.height) {
    SetError(error, "usbmmidd_mode_verify_failed");
    return false;
  }
  if (applied_mode_out) *applied_mode_out = chosen;
  LOG_INFO("virtual display: adaptive '{}' set to {}x{} (requested {}x{})",
           Narrow(device_name), chosen.width, chosen.height, requested.width,
           requested.height);
  return true;
}

bool ApplyUsbmmiddDisplayModeOnDevice(const std::wstring& device_name,
                                      VirtualDisplayMode requested,
                                      VirtualDisplayMode* applied_mode_out,
                                      std::string* error) {
  return ApplyManagedVirtualDisplayModeOnDevice(device_name, requested,
                                                applied_mode_out, error);
}

bool ProvisionUsbmmiddDisplay(VirtualDisplayMode mode, int* plugged,
                              std::string* error, UsbmmiddPlug* owner, bool for_privacy) {
  if (plugged != nullptr) *plugged = 0;
  const UsbmmiddPackage package = LocateUsbmmiddPackage();
  if (!package.Available()) {
    SetError(error, "usbmmidd_package_missing");
    return false;
  }
  if (InstallUsbmmiddDriver(package, error) != ERROR_SUCCESS) return false;
  if ((for_privacy && !owner) || (owner && owner->previous)) {
    SetError(error, "usbmmidd_release_pending");
    return false;
  }
  // A sized privacy request means the guard already tried any existing
  // target at this size. The next connector reads the mode table at arrival.
  TemporaryMonitorMode custom_mode;
  bool mode_available = false;
  if (for_privacy && ValidDisplayMode(mode)) {
    const LONG result = custom_mode.Prepare(mode);
    mode_available = result == ERROR_SUCCESS;
    if (!mode_available)
      LOG_WARN("usbmmidd: cannot register privacy mode {}x{}, Windows error={}",
               mode.width, mode.height, result);
  }
  const auto previous = owner ? ConnectedUsbmmiddTargets() : std::nullopt;
  if (for_privacy && !previous) {
    SetError(error, "usbmmidd_display_query_failed");
    return false;
  }
  const int before = for_privacy ? static_cast<int>(previous->size()) : CountUsbmmiddMonitors();
  if (before == 0 || (mode_available && before < kUsbmmiddMaxMonitors)) {
    const auto arrived = [&] {
      if (previous && !owner->added) {
        const auto connected = ConnectedUsbmmiddTargets();
        if (connected && connected->size() == previous->size() + 1 &&
            std::includes(connected->begin(), connected->end(), previous->begin(), previous->end())) {
          owner->previous = *previous;
          owner->added = *std::find_if(connected->begin(), connected->end(),
              [&](const auto& target) { return previous->count(target) == 0; });
        } else if (for_privacy) {
          owner->previous = *previous;
          return false;
        }
      }
      // Legacy headless desktops can expose a GDI output before CCD can
      // identify the connector. Keep that capture path usable.
      return for_privacy || CountUsbmmiddMonitors() > before;
    };
    if (!PlugAndWait(package, 10000, before, arrived, error, plugged)) return false;
  }
  // The privacy guard selects the resolution when it isolates the target.
  if (for_privacy) return true;
  std::string mode_error;
  if (!ApplyUsbmmiddDisplayMode(mode, &mode_error)) {
    LOG_WARN("usbmmidd: keeping the driver default mode, error={}", mode_error);
  }
  return true;
}

bool ProvisionAdaptiveUsbmmiddDisplay(VirtualDisplayMode mode, int* plugged,
                                      std::wstring* device_name_out,
                                      VirtualDisplayMode* applied_mode_out,
                                      std::string* error, UsbmmiddPlug* owner,
                                      bool allow_driver_install) {
  if (plugged != nullptr) *plugged = 0;
  if (device_name_out != nullptr) device_name_out->clear();
  if (applied_mode_out != nullptr) *applied_mode_out = {};
  if (!ValidDisplayMode(mode)) {
    SetError(error, "invalid_virtual_display_mode");
    return false;
  }
  if (!owner || owner->previous) {
    SetError(error, "usbmmidd_release_pending");
    return false;
  }
  const UsbmmiddPackage package = LocateUsbmmiddPackage();
  if (!package.Available()) {
    SetError(error, "usbmmidd_package_missing");
    return false;
  }
  if (!IsUsbmmiddDriverInstalled()) {
    if (!allow_driver_install) {
      SetError(error, "usbmmidd_driver_not_installed");
      return false;
    }
    if (InstallUsbmmiddDriver(package, error) != ERROR_SUCCESS) return false;
  }

  const auto previous = ConnectedUsbmmiddTargets();
  if (!previous) {
    SetError(error, "usbmmidd_display_query_failed");
    return false;
  }
  const int before = static_cast<int>(previous->size());
  if (before >= kUsbmmiddMaxMonitors) {
    SetError(error, "usbmmidd_monitor_limit");
    return false;
  }

  // Register a temporary mode entry (e.g., 2880x1800 / 3024x1964) while
  // plugging the connector; RAII restores the mode table on scope exit.
  TemporaryMonitorMode custom_mode;
  const LONG mode_reg = custom_mode.Prepare(mode);
  if (mode_reg != ERROR_SUCCESS) {
    LOG_WARN("usbmmidd: adaptive custom mode {}x{} table registration "
             "returned error={}, continuing with driver table",
             mode.width, mode.height, mode_reg);
  }

  int local_plugged = 0;
  auto rollback = [&]() {
    if (local_plugged > 0) {
      std::string release_err;
      if (ReleaseUsbmmiddDisplays(local_plugged, &release_err, owner)) {
        local_plugged = 0;
      } else {
        LOG_WARN("usbmmidd: adaptive rollback failed, error={}", release_err);
      }
    }
    if (plugged) *plugged = local_plugged;
  };

  const auto arrived = [&] {
    if (!owner->added) {
      const auto connected = ConnectedUsbmmiddTargets();
      if (connected && connected->size() == previous->size() + 1 &&
          std::includes(connected->begin(), connected->end(), previous->begin(),
                        previous->end())) {
        owner->previous = *previous;
        owner->added = *std::find_if(
            connected->begin(), connected->end(),
            [&](const auto& target) { return previous->count(target) == 0; });
        return true;
      }
      owner->previous = *previous;
      return false;
    }
    return true;
  };
  if (!PlugAndWait(package, 10000, before, arrived, error, &local_plugged)) {
    rollback();
    return false;
  }

  std::wstring device_name;
  bool cloned = false;
  bool extend_requested = false;
  const auto wait_started = std::chrono::steady_clock::now();
  if (!owner->added ||
      !WaitUntil(3500, [&] {
        if (FindUnclonedUsbmmiddDeviceForTarget(*owner->added, &device_name,
                                                &cloned)) {
          return true;
        }
        const auto elapsed_ms =
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - wait_started)
                .count();
        if (!extend_requested && (cloned || elapsed_ms >= 1000)) {
          extend_requested = true;
          LOG_INFO("usbmmidd: adaptive target {} after {}ms; issuing "
                   "non-persistent SDC_TOPOLOGY_EXTEND",
                   cloned ? "cloned" : "inactive", elapsed_ms);
          // Break clone/inactive defaults without persisting into CCD database.
          const LONG ext_rc = SetDisplayConfig(
              0, nullptr, 0, nullptr,
              SDC_APPLY | SDC_TOPOLOGY_EXTEND | SDC_ALLOW_CHANGES);
          if (ext_rc != ERROR_SUCCESS) {
            SetDisplayConfig(0, nullptr, 0, nullptr,
                             SDC_APPLY | SDC_TOPOLOGY_EXTEND);
          }
        }
        return false;
      })) {
    SetError(error, cloned ? "usbmmidd_target_cloned"
                           : "usbmmidd_device_not_active");
    rollback();
    return false;
  }

  VirtualDisplayMode applied{};
  if (!ApplyUsbmmiddDisplayModeOnDevice(device_name, mode, &applied, error)) {
    rollback();
    return false;
  }

  if (plugged) *plugged = local_plugged;
  if (device_name_out) *device_name_out = std::move(device_name);
  if (applied_mode_out) *applied_mode_out = applied;
  return true;
}

bool ReleaseUsbmmiddDisplays(int count, std::string* error, UsbmmiddPlug* owner) {
  if (count <= 0) return true;
  const UsbmmiddPackage package = LocateUsbmmiddPackage();
  if (owner && owner->previous) {
    // enableidd 0 removes the most recently plugged connector. An unrelated
    // arrival must not be popped to reach ours, nor may we pop a borrowed IDD.
    auto connected = ConnectedUsbmmiddTargets();
    if (!connected) { SetError(error, "usbmmidd_display_query_failed"); return false; }
    if ((owner->added && !connected->count(*owner->added)) || *connected == *owner->previous) {
      *owner = {};
      return true;
    }
    if (count != 1 || !owner->added || !connected->erase(*owner->added) ||
        *connected != *owner->previous) {
      SetError(error, "usbmmidd_target_order_changed");
      return false;
    }
  } else if (owner && (CountConnectedUsbmmiddTargets() > count || CountUsbmmiddMonitors() > count)) {
    // A legacy driver may not expose CCD identities when the monitor is
    // plugged. Only release by count while the driver stack is unambiguous.
    SetError(error, "usbmmidd_target_order_unknown");
    return false;
  }
  for (int index = 0; index < count; ++index) {
    if (!UnplugUsbmmiddMonitor(package, 10000, error)) return false;
  }
  if (owner) *owner = {};
  return true;
}

namespace {

bool HasLocalProvisioningPrivileges() {
  BYTE admin_sid[SECURITY_MAX_SID_SIZE]{};
  DWORD size = sizeof(admin_sid);
  BOOL member = FALSE;
  if (CreateWellKnownSid(WinBuiltinAdministratorsSid, nullptr, admin_sid,
                         &size) &&
      CheckTokenMembership(nullptr, admin_sid, &member) && member) {
    return true;
  }
  BYTE system_sid[SECURITY_MAX_SID_SIZE]{};
  size = sizeof(system_sid);
  member = FALSE;
  return CreateWellKnownSid(WinLocalSystemSid, nullptr, system_sid, &size) &&
         CheckTokenMembership(nullptr, system_sid, &member) && member;
}

std::wstring CurrentSessionHelperPipeName() {
  DWORD session_id = 0xFFFFFFFF;
  if (!ProcessIdToSessionId(GetCurrentProcessId(), &session_id)) return {};
  std::vector<uint8_t> raw;
  std::string err;
  DWORD code = ERROR_SUCCESS;
  if (QueryNamedPipeWithDeadline(L"\\\\.\\pipe\\CrossDeckService", "status",
                                 300, &raw, &err, &code) &&
      IsJsonNestingWithinLimit(std::string_view(
          reinterpret_cast<const char*>(raw.data()), raw.size()))) {
    const auto st =
        nlohmann::json::parse(raw.begin(), raw.end(), nullptr, false);
    if (st.is_object() && st.value("ok", false)) {
      const std::string pipe_utf8 =
          st.value("session_helper_pipe_name", std::string());
      if (!pipe_utf8.empty()) {
        const int needed = MultiByteToWideChar(
            CP_UTF8, MB_ERR_INVALID_CHARS, pipe_utf8.c_str(),
            static_cast<int>(pipe_utf8.size()), nullptr, 0);
        if (needed > 0) {
          std::wstring pipe_w(static_cast<size_t>(needed), L'\0');
          if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
                                  pipe_utf8.c_str(),
                                  static_cast<int>(pipe_utf8.size()),
                                  pipe_w.data(), needed) == needed &&
              pipe_w.rfind(kCrossDeskSessionHelperPipePrefix, 0) == 0) {
            return pipe_w;
          }
        }
      }
    }
  }
  return GetCrossDeskSessionHelperPipeName(session_id);
}

struct ExtendedHelperStatus {
  bool ok = false;
  bool package_available = false;
  bool driver_installed = false;
  int plugged_monitors = 0;
  bool busy = false;
  int extended_plugged = 0;
  uint32_t extended_owner_pid = 0;
  ExtendedDisplayTargetInfo extended_target;
  std::string last_action;
  std::string last_error;
  std::string transport_error;
  DWORD transport_error_code = ERROR_SUCCESS;
};

bool QuerySessionHelperPipe(const std::wstring& pipe,
                            const std::string& command, DWORD timeout_ms,
                            nlohmann::json* response_json, std::string* error,
                            DWORD* error_code_out = nullptr) {
  if (error_code_out) *error_code_out = ERROR_SUCCESS;
  std::vector<uint8_t> raw;
  std::string pipe_error;
  DWORD code = ERROR_SUCCESS;
  if (!QueryNamedPipeWithDeadline(pipe, command, timeout_ms, &raw, &pipe_error,
                                  &code)) {
    if (error_code_out) *error_code_out = code;
    SetError(error, pipe_error + ":" + std::to_string(code));
    return false;
  }
  if (!IsJsonNestingWithinLimit(
          std::string_view(reinterpret_cast<const char*>(raw.data()),
                           raw.size()))) {
    SetError(error, "invalid_helper_json_depth");
    return false;
  }
  auto parsed = nlohmann::json::parse(raw.begin(), raw.end(), nullptr, false);
  if (parsed.is_discarded() || !parsed.is_object()) {
    SetError(error, "invalid_helper_json");
    return false;
  }
  if (!parsed.contains("ok") || !parsed["ok"].is_boolean() ||
      !parsed["ok"].get<bool>()) {
    if (error_code_out && parsed.contains("code") &&
        parsed["code"].is_number_integer()) {
      *error_code_out = static_cast<DWORD>(parsed["code"].get<int64_t>());
    }
    if (parsed.contains("error") && parsed["error"].is_string()) {
      SetError(error, parsed["error"].get<std::string>());
    } else {
      SetError(error, "helper_error");
    }
    return false;
  }
  if (response_json) *response_json = std::move(parsed);
  return true;
}

ExtendedHelperStatus QueryExtendedHelperStatus(const std::wstring& pipe) {
  ExtendedHelperStatus st;
  nlohmann::json json;
  if (!QuerySessionHelperPipe(pipe, kCrossDeskVirtualDisplayStatusCommand, 500,
                              &json, &st.transport_error,
                              &st.transport_error_code)) {
    return st;
  }
  auto read_bool = [&](const char* key) -> bool {
    const auto it = json.find(key);
    return it != json.end() && it->is_boolean() && it->get<bool>();
  };
  auto read_int64 = [&](const char* key) -> int64_t {
    const auto it = json.find(key);
    if (it == json.end() || !it->is_number_integer()) return 0;
    return it->get<int64_t>();
  };
  auto read_uint64 = [&](const char* key) -> uint64_t {
    const auto it = json.find(key);
    if (it == json.end() || !it->is_number_integer()) return 0;
    if (it->is_number_unsigned()) return it->get<uint64_t>();
    const int64_t signed_val = it->get<int64_t>();
    return signed_val >= 0 ? static_cast<uint64_t>(signed_val) : 0;
  };
  auto read_str = [&](const char* key) -> std::string {
    const auto it = json.find(key);
    return (it != json.end() && it->is_string()) ? it->get<std::string>()
                                                 : std::string();
  };
  st.ok = true;
  st.package_available = read_bool("package_available");
  st.driver_installed = read_bool("driver_installed");
  st.plugged_monitors = static_cast<int>(read_int64("plugged_monitors"));
  st.busy = read_bool("busy");
  st.extended_plugged = static_cast<int>(read_int64("extended_plugged"));
  st.extended_owner_pid = static_cast<uint32_t>(read_uint64("extended_owner_pid"));
  st.extended_target.adapter_luid_high =
      static_cast<LONG>(read_int64("extended_target_luid_high"));
  st.extended_target.adapter_luid_low =
      static_cast<DWORD>(read_uint64("extended_target_luid_low"));
  st.extended_target.target_id =
      static_cast<UINT32>(read_uint64("extended_target_id"));
  st.last_action = read_str("last_action");
  st.last_error = read_str("last_error");
  return st;
}

bool WaitForExtendedHelperJob(const std::wstring& pipe, DWORD timeout_ms,
                              ExtendedHelperStatus* final_status,
                              std::string* error) {
  const ULONGLONG deadline = GetTickCount64() + timeout_ms;
  while (true) {
    ExtendedHelperStatus st = QueryExtendedHelperStatus(pipe);
    if (final_status) *final_status = st;
    if (!st.ok) {
      SetError(error, st.transport_error);
      return false;
    }
    if (!st.busy) {
      if (!st.last_error.empty()) {
        SetError(error, st.last_error);
        return false;
      }
      return true;
    }
    if (GetTickCount64() >= deadline) {
      SetError(error, "helper_job_timeout");
      return false;
    }
    Sleep(200);
  }
}

bool IsElevationRelatedHelperError(const std::string& err, DWORD code) {
  return code == ERROR_ACCESS_DENIED ||
         err == "virtual_display_client_not_allowed" ||
         err == "client_not_authorized" || err == "access_denied" ||
         err.rfind("pipe_unavailable:", 0) == 0 ||
         err.rfind("usbmmidd_installer_launch_failed:740", 0) == 0;
}

bool IsWindowsProcessStillAlive(DWORD pid) {
  if (pid == 0 || pid == GetCurrentProcessId()) return false;
  HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
  if (proc == nullptr) {
    const DWORD err = GetLastError();
    // ERROR_ACCESS_DENIED means the PID exists under a higher privilege token.
    return err == ERROR_ACCESS_DENIED;
  }
  DWORD exit_code = 0;
  const BOOL queried = GetExitCodeProcess(proc, &exit_code);
  CloseHandle(proc);
  return queried != FALSE && exit_code == STILL_ACTIVE;
}

ExtendedDisplayTargetInfo TargetInfoFromPlug(const UsbmmiddPlug& plug) {
  ExtendedDisplayTargetInfo info;
  if (plug.added) {
    info.adapter_luid_high = std::get<0>(*plug.added);
    info.adapter_luid_low = std::get<1>(*plug.added);
    info.target_id = std::get<2>(*plug.added);
  }
  return info;
}

int SanitizeObservedDpiPercent(int raw_dpi) {
  if (raw_dpi <= 0) return 0;
  if (IsValidExtendedDisplayStatusDpiPercent(raw_dpi)) return raw_dpi;
  return NormalizeExtendedDisplayDpiPercent(raw_dpi);
}

WindowsDpiApi MakeExtendedDisplayWindowsDpiApi() {
  WindowsDpiApi api = MakeDefaultWindowsDpiApi();
  auto default_key = api.query_device_key;
  api.query_device_key = [default_key](const std::wstring& device_name,
                                       std::string& key) -> bool {
    if (default_key && default_key(device_name, key) && !key.empty()) {
      return true;
    }
    if (!device_name.empty() && IsManagedVirtualDisplayDevice(device_name)) {
      key = WideToUtf8(device_name) +
            (IsCrossDeckVdaDisplayDevice(device_name) ? "|crossdeck_vda"
                                                      : "|usbmmidd");
      return true;
    }
    return false;
  };
  return api;
}

ExtendedDisplayPlacement ResolveEffectivePlacement(
    const std::wstring& device_name, const RECT& bounds,
    ExtendedDisplayPlacement requested, bool has_custom_position) {
  if (!has_custom_position) return requested;
  const auto others = EnumerateExtendedDesktopDisplays(device_name);
  const DisplayRect vrect{static_cast<int>(bounds.left),
                          static_cast<int>(bounds.top),
                          static_cast<int>(bounds.right),
                          static_cast<int>(bounds.bottom), false};
  return InferExtendedDisplayPlacement(others, vrect, requested);
}

}  // namespace

int QueryExtendedDisplayDpiPercent(const std::wstring& device_name) {
  if (device_name.empty()) return 0;
  const WindowsDpiApi api = MakeExtendedDisplayWindowsDpiApi();
  WindowsDpiScaleInfo info{};
  QueryWindowsDpiForDevice(device_name, api, info);
  if (info.current_percent > 0) {
    return SanitizeObservedDpiPercent(info.current_percent);
  }
  if (api.query_effective_dpi) {
    const int approx =
        EffectiveDpiToApproximatePercent(api.query_effective_dpi(device_name));
    return SanitizeObservedDpiPercent(approx);
  }
  return 0;
}

int ApplyExtendedDisplayDpiPercent(const std::wstring& device_name,
                                   int dpi_percent, bool* applied_out,
                                   std::string* reason) {
  if (applied_out != nullptr) *applied_out = false;
  if (reason != nullptr) reason->clear();
  if (device_name.empty()) {
    SetError(reason, "device_name_empty");
    return 0;
  }
  const int target_dpi = NormalizeExtendedDisplayDpiPercent(dpi_percent);
  if (target_dpi <= 0) {
    const int live = QueryExtendedDisplayDpiPercent(device_name);
    if (applied_out != nullptr) *applied_out = true;
    return live;
  }

  const WindowsDpiApi api = MakeExtendedDisplayWindowsDpiApi();
  WindowsDpiScaleInfo info{};
  int effective_target = target_dpi;
  if (QueryWindowsDpiForDevice(device_name, api, info) && info.supported &&
      !info.supported_scales.empty()) {
    int best = info.supported_scales.front();
    int best_diff = std::abs(best - target_dpi);
    for (int candidate : info.supported_scales) {
      const int diff = std::abs(candidate - target_dpi);
      if (diff < best_diff) {
        best = candidate;
        best_diff = diff;
      }
    }
    effective_target = best;
  }

  const WindowsDpiApplyResult res =
      ApplyWindowsDpiForDevice(device_name, "", effective_target, api);
  if (res.accepted) {
    if (applied_out != nullptr) *applied_out = true;
    const int live = QueryExtendedDisplayDpiPercent(device_name);
    return live > 0 ? live : SanitizeObservedDpiPercent(res.applied_percent);
  }

  SetError(reason, res.reason.empty() ? "dpi_apply_failed" : res.reason);
  LOG_WARN("usbmmidd: failed to apply extended display DPI {}% (effective "
           "{}%) on '{}': {} (err={})",
           target_dpi, effective_target, Narrow(device_name), res.reason,
           res.platform_error);
  return QueryExtendedDisplayDpiPercent(device_name);
}

ExtendedDisplayDpiOps MakeDefaultExtendedDisplayDpiOps() {
  ExtendedDisplayDpiOps ops;
  ops.apply = [](const std::wstring& device_name, int dpi_percent) {
    return ApplyExtendedDisplayDpiPercent(device_name, dpi_percent);
  };
  ops.query = [](const std::wstring& device_name) {
    return QueryExtendedDisplayDpiPercent(device_name);
  };
  return ops;
}

bool ProvisionExtendedUsbmmiddMonitorRaw(
    VirtualDisplayMode mode, int* plugged, UsbmmiddPlug* owner,
    ExtendedDisplayTargetInfo* target_out, std::string* error,
    bool allow_driver_install) {
  if (plugged != nullptr) *plugged = 0;
  if (target_out != nullptr) *target_out = {};
  if (!ValidDisplayMode(mode)) {
    SetError(error, "invalid_virtual_display_mode");
    return false;
  }
  if (!owner || owner->previous) {
    SetError(error, "usbmmidd_release_pending");
    return false;
  }
  const UsbmmiddPackage package = LocateUsbmmiddPackage();
  if (!package.Available()) {
    SetError(error, "usbmmidd_package_missing");
    return false;
  }
  if (!IsUsbmmiddDriverInstalled()) {
    if (!allow_driver_install) {
      SetError(error, "usbmmidd_driver_not_installed");
      return false;
    }
    const DWORD install_res = InstallUsbmmiddDriver(package, error);
    if (install_res != ERROR_SUCCESS) return false;
  }

  const auto previous = ConnectedUsbmmiddTargets();
  if (!previous) {
    SetError(error, "usbmmidd_display_query_failed");
    return false;
  }
  const int before = static_cast<int>(previous->size());
  if (before >= kUsbmmiddMaxMonitors) {
    SetError(error, "usbmmidd_monitor_limit");
    return false;
  }

  TemporaryMonitorMode custom_mode;
  const LONG mode_reg = custom_mode.Prepare(mode);
  if (mode_reg != ERROR_SUCCESS) {
    LOG_WARN("usbmmidd: extended custom mode {}x{} table registration "
             "returned error={}, continuing with driver table",
             mode.width, mode.height, mode_reg);
  }

  int local_plugged = 0;
  const auto arrived = [&] {
    if (!owner->added) {
      const auto connected = ConnectedUsbmmiddTargets();
      if (connected && connected->size() == previous->size() + 1 &&
          std::includes(connected->begin(), connected->end(), previous->begin(),
                        previous->end())) {
        owner->previous = *previous;
        owner->added = *std::find_if(
            connected->begin(), connected->end(),
            [&](const auto& target) { return previous->count(target) == 0; });
        return true;
      }
      owner->previous = *previous;
      return false;
    }
    return true;
  };
  if (!PlugAndWait(package, 10000, before, arrived, error, &local_plugged)) {
    if (local_plugged > 0) {
      std::string release_err;
      if (ReleaseUsbmmiddDisplays(local_plugged, &release_err, owner)) {
        local_plugged = 0;
      } else {
        LOG_WARN("usbmmidd: extended plug rollback failed, error={}",
                 release_err);
      }
    }
    if (plugged) *plugged = local_plugged;
    return false;
  }

  if (plugged) *plugged = local_plugged;
  if (target_out) *target_out = TargetInfoFromPlug(*owner);
  return true;
}

ExtendedDisplayHostReadiness QueryExtendedDisplayHostReadiness() {
  ExtendedDisplayHostReadiness readiness;
  readiness.supported = true;
  readiness.max_extended_displays = kDefaultHostExtendedDisplayMaxCount;
  readiness.has_local_privileges = HasLocalProvisioningPrivileges();

  const bool vda_eligible =
      !IsCrossDeckVdaPolicyBlocked() &&
      vda::IsCurrentSystemEligibleForCrossDeckVda();
  const bool vda_package =
      vda_eligible && vda::LocateCrossDeckVdaPackage().Available();
  const bool vda_ready = vda_eligible && vda::ProbeCrossDeckVdaInterface();

  const UsbmmiddStatus local = QueryUsbmmiddStatus();
  readiness.package_available = vda_ready || vda_package || local.package_available;
  readiness.driver_installed = vda_ready || local.driver_installed;
  readiness.active_usbmmidd_monitors = CountManagedVirtualMonitors();

  if (!readiness.has_local_privileges) {
    const std::wstring pipe = CurrentSessionHelperPipeName();
    if (!pipe.empty()) {
      const ExtendedHelperStatus helper = QueryExtendedHelperStatus(pipe);
      if (helper.ok) {
        readiness.helper_available = true;
        readiness.package_available =
            readiness.package_available || helper.package_available;
        readiness.driver_installed =
            readiness.driver_installed || helper.driver_installed;
      }
    }
  }

  const bool has_privilege_path =
      readiness.has_local_privileges || readiness.helper_available;
  readiness.can_install_driver =
      readiness.package_available && has_privilege_path;
  // CrossDeckVda device ACL grants GRGW to Interactive Users (IU), so once
  // installed and healthy, non-elevated CrossDeck.exe can provision directly!
  readiness.can_provision_now =
      vda_ready || (readiness.package_available && readiness.driver_installed &&
                    has_privilege_path);
  return readiness;
}

ExtendedDisplayDriverInstallResult EnsureUsbmmiddDriverInstalled() {
  ExtendedDisplayDriverInstallResult result;
  if (IsCrossDeckVdaReadyForUse()) {
    result.ok = true;
    return result;
  }
  const bool vda_pkg_avail =
      !IsCrossDeckVdaPolicyBlocked() &&
      vda::IsCurrentSystemEligibleForCrossDeckVda() &&
      vda::LocateCrossDeckVdaPackage().Available();
  const UsbmmiddPackage package = LocateUsbmmiddPackage();
  if (!vda_pkg_avail && IsUsbmmiddDriverInstalled()) {
    result.ok = true;
    return result;
  }
  if (!vda_pkg_avail && !package.Available()) {
    result.package_missing = true;
    result.error = "usbmmidd_package_missing";
    return result;
  }
  if (HasLocalProvisioningPrivileges()) {
    std::string err;
    VirtualDisplayBackendKind installed_kind = VirtualDisplayBackendKind::kNone;
    const DWORD rc = InstallPreferredVirtualDisplayDriver(&err, &installed_kind);
    if (rc == ERROR_SUCCESS) {
      result.ok = true;
      return result;
    }
    if (rc == ERROR_SUCCESS_REBOOT_REQUIRED) {
      result.reboot_required = true;
      result.error = kExtendedDisplayReasonRebootRequired;
      return result;
    }
    result.error = err.empty() ? "virtual_display_driver_install_failed" : err;
    return result;
  }

  const std::wstring pipe = CurrentSessionHelperPipeName();
  if (pipe.empty()) {
    result.requires_elevation = true;
    result.error = kExtendedDisplayReasonRequiresElevation;
    return result;
  }
  ExtendedHelperStatus status = QueryExtendedHelperStatus(pipe);
  if (!status.ok) {
    result.requires_elevation = true;
    result.error = kExtendedDisplayReasonRequiresElevation;
    return result;
  }
  if (status.driver_installed && (!vda_pkg_avail || IsCrossDeckVdaReadyForUse())) {
    result.ok = true;
    result.via_helper = true;
    return result;
  }
  if (status.busy) {
    std::string wait_err;
    if (!WaitForExtendedHelperJob(pipe, 15000, &status, &wait_err)) {
      result.error = wait_err;
      return result;
    }
  }
  nlohmann::json reply;
  std::string cmd_err;
  DWORD cmd_code = ERROR_SUCCESS;
  if (!QuerySessionHelperPipe(pipe, kCrossDeskVirtualDisplayInstallDriverCommand,
                              2000, &reply, &cmd_err, &cmd_code)) {
    if (IsElevationRelatedHelperError(cmd_err, cmd_code)) {
      result.requires_elevation = true;
      result.error = kExtendedDisplayReasonRequiresElevation;
    } else {
      result.error = cmd_err;
    }
    return result;
  }
  result.via_helper = true;
  std::string job_err;
  if (!WaitForExtendedHelperJob(pipe, 120000, &status, &job_err)) {
    if (job_err == "usbmmidd_driver_restart_required" ||
        job_err == "vda_driver_restart_required") {
      result.reboot_required = true;
      result.error = kExtendedDisplayReasonRebootRequired;
    } else {
      result.error = job_err;
    }
    return result;
  }
  result.ok = true;
  return result;
}

ExtendedDisplayProvisionOutcome ProvisionExtendedUsbmmiddDisplay(
    const ExtendedDisplayProvisionRequest& request) {
  ExtendedDisplayProvisionOutcome outcome;
  int norm_w = request.width;
  int norm_h = request.height;
  NormalizeExtendedDisplayResolution(request.width, request.height, &norm_w,
                                     &norm_h);
  const int norm_hz = NormalizeExtendedDisplayRefreshRate(request.refresh_rate);
  const VirtualDisplayMode requested_mode{norm_w, norm_h};

  const std::filesystem::path recovery_path =
      request.recovery_file_path.empty() ? DefaultExtendedDisplayRecoveryPath()
                                         : request.recovery_file_path;
  outcome.handle.recovery_file_path = recovery_path;
  outcome.handle.recovery_io = request.recovery_io;

  auto finalize_extended_placement = [&]() -> bool {
    ExtendedDisplayPlacementResult placed{};
    std::string topology_err;
    const int norm_dpi = NormalizeExtendedDisplayDpiPercent(request.dpi_percent);
    if (!EnsureExtendedDisplayTopologyAndPlace(
            outcome.handle.device_name, outcome.handle.target, request.placement,
            norm_w, norm_h, norm_hz, &placed, &topology_err,
            request.has_custom_position, request.custom_left, request.custom_top,
            norm_dpi, MakeDefaultExtendedDisplayDpiOps())) {
      LOG_WARN("virtual display: extended topology/placement failed ({}), "
               "rolling back",
               topology_err);
      outcome.handle.active = true;
      std::string rollback_err;
      ReleaseExtendedUsbmmiddDisplay(&outcome.handle, &rollback_err);
      outcome.failure_state = ExtendedDisplayState::failed;
      outcome.reason = topology_err.empty()
                           ? kExtendedDisplayReasonTopologyFailed
                           : topology_err;
      return false;
    }
    outcome.handle.active = true;
    outcome.handle.device_name = std::move(placed.device_name);
    outcome.handle.monitor = placed.monitor;
    outcome.handle.bounds = placed.bounds;
    outcome.handle.placement = ResolveEffectivePlacement(
        outcome.handle.device_name, outcome.handle.bounds, request.placement,
        request.has_custom_position);
    outcome.handle.applied_width = placed.applied_width;
    outcome.handle.applied_height = placed.applied_height;
    outcome.handle.applied_refresh_rate = placed.applied_refresh_rate;
    outcome.handle.applied_dpi_percent = placed.applied_dpi_percent;
    outcome.ok = true;
    outcome.reason.clear();
    LOG_INFO("virtual display ({}): extended display ready on '{}' "
             "({}x{}@{} dpi={}% at [{},{},{},{}])",
             VirtualDisplayBackendName(outcome.handle.backend_kind),
             Narrow(outcome.handle.device_name), outcome.handle.applied_width,
             outcome.handle.applied_height, outcome.handle.applied_refresh_rate,
             outcome.handle.applied_dpi_percent, outcome.handle.bounds.left,
             outcome.handle.bounds.top, outcome.handle.bounds.right,
             outcome.handle.bounds.bottom);
    return true;
  };

  // Preferred path on x64 Win10 1903+: direct CrossDeckVda IOCTL (works from
  // non-elevated CrossDeck.exe, arbitrary WxH@Hz, zero LIFO races, instant
  // EvtFileClose cleanup on process crash).
  if (!IsCrossDeckVdaPolicyBlocked() &&
      vda::IsCurrentSystemEligibleForCrossDeckVda()) {
    bool vda_ready = vda::ProbeCrossDeckVdaInterface();
    if (!vda_ready && request.allow_driver_install &&
        vda::LocateCrossDeckVdaPackage().Available()) {
      const auto install_res = EnsureUsbmmiddDriverInstalled();
      if (install_res.reboot_required) {
        outcome.failure_state = ExtendedDisplayState::failed;
        outcome.reason = kExtendedDisplayReasonRebootRequired;
        return outcome;
      }
      vda_ready = vda::ProbeCrossDeckVdaInterface();
    }
    if (vda_ready) {
      auto lease = std::make_shared<vda::CrossDeckVdaMonitorLease>();
      std::string vda_err;
      if (lease->Acquire(vda::VdaMonitorRole::kExtended, norm_w, norm_h, norm_hz,
                         &vda_err)) {
        const LUID luid = lease->AdapterLuid();
        const uint32_t target_id = lease->TargetId();
        outcome.handle.backend_kind = VirtualDisplayBackendKind::kCrossDeckVda;
        outcome.handle.vda_lease = std::move(lease);
        outcome.handle.via_helper = false;
        outcome.handle.plugged_count = 1;
        outcome.handle.target.adapter_luid_high = luid.HighPart;
        outcome.handle.target.adapter_luid_low = luid.LowPart;
        outcome.handle.target.target_id = target_id;

        // Wait briefly for Windows CCD to publish the newly arrived target.
        WaitUntil(3500, [&] {
          std::vector<DISPLAYCONFIG_PATH_INFO> paths;
          std::vector<DISPLAYCONFIG_MODE_INFO> modes;
          if (!ReadWindowsDisplayConfig(QDC_ALL_PATHS | QDC_VIRTUAL_MODE_AWARE,
                                        paths, modes)) {
            return false;
          }
          for (const auto& path : paths) {
            if (path.targetInfo.targetAvailable &&
                path.targetInfo.adapterId.HighPart == luid.HighPart &&
                path.targetInfo.adapterId.LowPart == luid.LowPart &&
                path.targetInfo.id == target_id) {
              return true;
            }
          }
          return false;
        });

        finalize_extended_placement();
        return outcome;
      }
      LOG_WARN("CrossDeckVda: extended display IOCTL acquire failed ({}); "
               "attempting usbmmidd_v2 fallback",
               vda_err);
    }
  }

  // Fallback path: Amyuni usbmmidd_v2 (x86, Win10 < 1903, package missing, or
  // blocked by enterprise WDAC / code-signing policy).
  const UsbmmiddPackage package = LocateUsbmmiddPackage();
  if (!package.Available()) {
    outcome.failure_state = ExtendedDisplayState::driver_missing;
    outcome.reason = kExtendedDisplayReasonPackageMissing;
    return outcome;
  }

  const bool driver_ready = IsUsbmmiddDriverInstalled();
  if (!driver_ready && !request.allow_driver_install) {
    outcome.failure_state = ExtendedDisplayState::driver_missing;
    outcome.reason = kExtendedDisplayReasonDriverMissing;
    return outcome;
  }

  const bool has_local_priv = HasLocalProvisioningPrivileges();
  const uint32_t current_pid = static_cast<uint32_t>(GetCurrentProcessId());
  std::optional<TargetSet> pre_plug_targets = ConnectedUsbmmiddTargets();

  ExtendedDisplayRecoveryRecord recovery{};
  recovery.version = kExtendedDisplayRecoveryVersion;
  recovery.owner_pid = current_pid;
  recovery.plugged_count = 1;
  recovery.via_helper = !has_local_priv;

  auto write_recovery = [&]() {
    if (recovery_path.empty()) return;
    nlohmann::json payload = nlohmann::json::parse(
        SerializeExtendedDisplayRecoveryRecord(recovery), nullptr, false);
    if (!payload.is_object()) {
      LOG_WARN("usbmmidd: failed to encode extended display recovery payload");
      return;
    }
    if (pre_plug_targets.has_value()) {
      nlohmann::json prev_arr = nlohmann::json::array();
      for (const auto& t : *pre_plug_targets) {
        prev_arr.push_back({
            {"luid_high", static_cast<int32_t>(std::get<0>(t))},
            {"luid_low", static_cast<uint32_t>(std::get<1>(t))},
            {"target_id", static_cast<uint32_t>(std::get<2>(t))},
        });
      }
      payload["has_previous_targets"] = true;
      payload["previous_targets"] = std::move(prev_arr);
    }
    const std::string encoded = payload.dump();
    const bool ok =
        request.recovery_io.write
            ? request.recovery_io.write(recovery_path, encoded)
            : extended_topology_detail::WritePrivateExtendedRecoveryFile(
                  recovery_path, encoded);
    if (!ok) {
      LOG_WARN("usbmmidd: failed to persist extended display recovery file");
    }
  };
  auto clear_recovery = [&]() {
    if (!recovery_path.empty()) {
      RemoveExtendedDisplayRecoveryRecord(recovery_path, request.recovery_io);
    }
  };

  outcome.handle.backend_kind = VirtualDisplayBackendKind::kUsbmmidd;

  if (has_local_priv) {
    if (!driver_ready) {
      std::string install_err;
      const DWORD rc = InstallUsbmmiddDriver(package, &install_err);
      if (rc == ERROR_SUCCESS_REBOOT_REQUIRED) {
        outcome.failure_state = ExtendedDisplayState::failed;
        outcome.reason = kExtendedDisplayReasonRebootRequired;
        return outcome;
      }
      if (rc != ERROR_SUCCESS) {
        outcome.failure_state = ExtendedDisplayState::driver_missing;
        outcome.reason = install_err.empty()
                             ? kExtendedDisplayReasonDriverMissing
                             : install_err;
        return outcome;
      }
    }

    // Persist recovery record BEFORE plugging so a crash leaves a cleanup clue.
    write_recovery();

    std::string plug_err;
    if (!ProvisionExtendedUsbmmiddMonitorRaw(
            requested_mode, &outcome.handle.plugged_count,
            &outcome.handle.local_plug, &outcome.handle.target, &plug_err,
            /*allow_driver_install=*/false)) {
      clear_recovery();
      if (plug_err == "usbmmidd_driver_not_installed") {
        outcome.failure_state = ExtendedDisplayState::driver_missing;
        outcome.reason = kExtendedDisplayReasonDriverMissing;
      } else if (plug_err == "usbmmidd_monitor_limit") {
        outcome.failure_state = ExtendedDisplayState::failed;
        outcome.reason = kExtendedDisplayReasonLimitReached;
      } else {
        outcome.failure_state = ExtendedDisplayState::failed;
        outcome.reason = plug_err.empty()
                             ? kExtendedDisplayReasonProvisionFailed
                             : plug_err;
      }
      return outcome;
    }
    outcome.handle.via_helper = false;
  } else {
    const std::wstring pipe = CurrentSessionHelperPipeName();
    if (pipe.empty()) {
      outcome.failure_state = ExtendedDisplayState::requires_elevation;
      outcome.reason = kExtendedDisplayReasonRequiresElevation;
      return outcome;
    }
    ExtendedHelperStatus st = QueryExtendedHelperStatus(pipe);
    if (!st.ok) {
      outcome.failure_state = ExtendedDisplayState::requires_elevation;
      outcome.reason = kExtendedDisplayReasonRequiresElevation;
      return outcome;
    }
    if (!st.package_available) {
      outcome.failure_state = ExtendedDisplayState::driver_missing;
      outcome.reason = kExtendedDisplayReasonPackageMissing;
      return outcome;
    }
    if (!st.driver_installed) {
      if (!request.allow_driver_install) {
        outcome.failure_state = ExtendedDisplayState::driver_missing;
        outcome.reason = kExtendedDisplayReasonDriverMissing;
        return outcome;
      }
      const auto install_res = EnsureUsbmmiddDriverInstalled();
      if (!install_res.ok) {
        outcome.failure_state =
            install_res.requires_elevation
                ? ExtendedDisplayState::requires_elevation
                : (install_res.package_missing
                       ? ExtendedDisplayState::driver_missing
                       : ExtendedDisplayState::failed);
        outcome.reason = install_res.error.empty()
                             ? kExtendedDisplayReasonDriverMissing
                             : install_res.error;
        return outcome;
      }
    }
    if (st.busy) {
      std::string wait_err;
      if (!WaitForExtendedHelperJob(pipe, 15000, &st, &wait_err)) {
        outcome.failure_state = ExtendedDisplayState::failed;
        outcome.reason = kExtendedDisplayReasonBusy;
        return outcome;
      }
    }

    write_recovery();

    nlohmann::json reply;
    std::string cmd_err;
    DWORD cmd_code = ERROR_SUCCESS;
    const std::string plug_cmd =
        BuildExtendedDisplayPlugCommand(requested_mode, current_pid);
    if (!QuerySessionHelperPipe(pipe, plug_cmd, 2000, &reply, &cmd_err,
                                &cmd_code)) {
      clear_recovery();
      if (IsElevationRelatedHelperError(cmd_err, cmd_code)) {
        outcome.failure_state = ExtendedDisplayState::requires_elevation;
        outcome.reason = kExtendedDisplayReasonRequiresElevation;
      } else if (cmd_err == "privacy_display_active") {
        outcome.failure_state = ExtendedDisplayState::failed;
        outcome.reason = kExtendedDisplayReasonPrivacyActive;
      } else if (cmd_err == "virtual_display_busy") {
        outcome.failure_state = ExtendedDisplayState::failed;
        outcome.reason = kExtendedDisplayReasonBusy;
      } else {
        outcome.failure_state = ExtendedDisplayState::failed;
        outcome.reason = cmd_err.empty() ? kExtendedDisplayReasonProvisionFailed
                                         : cmd_err;
      }
      return outcome;
    }

    std::string job_err;
    if (!WaitForExtendedHelperJob(pipe, 25000, &st, &job_err)) {
      clear_recovery();
      if (job_err == "usbmmidd_driver_not_installed") {
        outcome.failure_state = ExtendedDisplayState::driver_missing;
        outcome.reason = kExtendedDisplayReasonDriverMissing;
      } else if (job_err == "usbmmidd_monitor_limit") {
        outcome.failure_state = ExtendedDisplayState::failed;
        outcome.reason = kExtendedDisplayReasonLimitReached;
      } else if (job_err == "privacy_display_active") {
        outcome.failure_state = ExtendedDisplayState::failed;
        outcome.reason = kExtendedDisplayReasonPrivacyActive;
      } else {
        outcome.failure_state = ExtendedDisplayState::failed;
        outcome.reason = job_err.empty() ? kExtendedDisplayReasonProvisionFailed
                                         : job_err;
      }
      return outcome;
    }

    outcome.handle.via_helper = true;
    outcome.handle.plugged_count =
        st.extended_plugged > 0 ? st.extended_plugged : 1;
    outcome.handle.target = st.extended_target;
  }

  // Update recovery file with confirmed CCD target identity and exact pre-plug
  // target set so crash recovery respects LIFO ordering and never unplugs a
  // pre-existing user virtual display.
  if (outcome.handle.local_plug.previous.has_value()) {
    pre_plug_targets = outcome.handle.local_plug.previous;
  }
  if (outcome.handle.target.Valid()) {
    recovery.target_luid_high =
        static_cast<int32_t>(outcome.handle.target.adapter_luid_high);
    recovery.target_luid_low =
        static_cast<uint32_t>(outcome.handle.target.adapter_luid_low);
    recovery.target_id = static_cast<uint32_t>(outcome.handle.target.target_id);
    write_recovery();
  }

  finalize_extended_placement();
  return outcome;
}

bool UpdateExtendedUsbmmiddLayout(ExtendedDisplayHandle* handle,
                                  ExtendedDisplayPlacement placement, int width,
                                  int height, int refresh_rate,
                                  std::string* error, int dpi_percent,
                                  bool has_custom_position, int custom_left,
                                  int custom_top) {
  if (handle == nullptr || !handle->active) {
    SetError(error, "extended_display_not_active");
    return false;
  }
  int norm_w = width;
  int norm_h = height;
  NormalizeExtendedDisplayResolution(width, height, &norm_w, &norm_h);
  const int norm_hz = NormalizeExtendedDisplayRefreshRate(refresh_rate);
  const int norm_dpi = NormalizeExtendedDisplayDpiPercent(dpi_percent);

  const bool is_vda =
      handle->backend_kind == VirtualDisplayBackendKind::kCrossDeckVda &&
      handle->vda_lease != nullptr && handle->vda_lease->Active();

  // Keep TemporaryMonitorMode alive across EnsureExtendedDisplayTopologyAndPlace
  // (and any usbmmidd replug) so the custom resolution entry is not deleted from
  // the registry before the driver enumerates modes.
  TemporaryMonitorMode custom_mode;

  if (is_vda) {
    // Hot-switch in place without replug whenever the driver mode table already
    // exposes the requested size (standard + initial preferred modes at
    // 30/60/90/120/144/240/360Hz). When switching to a new custom resolution,
    // first invoke IOCTL_UPDATE_VIRTUAL_DISPLAY_MODES (IddCxMonitorUpdateModes2)
    // for zero-unplug seamless resize; only recreate the lease if talking to an
    // older driver that does not implement dynamic mode updates.
    bool already_supported =
        !handle->device_name.empty() &&
        UsbmmiddDeviceSupportsMode(handle->device_name, norm_w, norm_h);
    if (!already_supported) {
      std::string update_err;
      if (!handle->device_name.empty() &&
          handle->vda_lease->UpdateModes(norm_w, norm_h, norm_hz,
                                         &update_err)) {
        already_supported = WaitUntil(800, [&] {
          return UsbmmiddDeviceSupportsMode(handle->device_name, norm_w,
                                            norm_h);
        });
      }
    }
    if (!already_supported) {
      std::string vda_err;
      if (handle->vda_lease->Acquire(vda::VdaMonitorRole::kExtended, norm_w,
                                     norm_h, norm_hz, &vda_err)) {
        const LUID luid = handle->vda_lease->AdapterLuid();
        const uint32_t target_id = handle->vda_lease->TargetId();
        handle->target.adapter_luid_high = luid.HighPart;
        handle->target.adapter_luid_low = luid.LowPart;
        handle->target.target_id = target_id;
        handle->device_name.clear();
        WaitUntil(3000, [&] {
          std::vector<DISPLAYCONFIG_PATH_INFO> paths;
          std::vector<DISPLAYCONFIG_MODE_INFO> modes;
          if (!ReadWindowsDisplayConfig(QDC_ALL_PATHS | QDC_VIRTUAL_MODE_AWARE,
                                        paths, modes)) {
            return false;
          }
          for (const auto& path : paths) {
            if (path.targetInfo.targetAvailable &&
                path.targetInfo.adapterId.HighPart == luid.HighPart &&
                path.targetInfo.adapterId.LowPart == luid.LowPart &&
                path.targetInfo.id == target_id) {
              return true;
            }
          }
          return false;
        });
      } else {
        // Acquire() released the previous monitor lease before trying to add
        // the new custom mode; never leave handle->active == true pointing at
        // a departed display.
        LOG_ERROR("CrossDeckVda: custom mode lease refresh failed ({}); "
                  "marking extended display inactive",
                  vda_err);
        handle->active = false;
        handle->device_name.clear();
        handle->target = {};
        handle->monitor = nullptr;
        handle->bounds = {0, 0, 0, 0};
        handle->applied_width = 0;
        handle->applied_height = 0;
        handle->applied_refresh_rate = 0;
        handle->applied_dpi_percent = 0;
        SetError(error, vda_err.empty() ? "vda_custom_mode_reacquire_failed"
                                        : vda_err);
        return false;
      }
    }
  } else {
    // Register a temporary mode entry when switching at runtime to a custom
    // resolution not currently exposed by the usbmmidd mode table. Because
    // usbmmidd reads Parameters\Monitors only at connector plug time, replug
    // the directly owned connector while |custom_mode| holds the entry.
    if (!handle->device_name.empty()) {
      const auto supported_modes = EnumerateModes(handle->device_name);
      const VirtualDisplayMode wanted{norm_w, norm_h};
      if (std::find(supported_modes.begin(), supported_modes.end(), wanted) ==
          supported_modes.end()) {
        const LONG mode_reg = custom_mode.Prepare(wanted);
        if (mode_reg != ERROR_SUCCESS) {
          LOG_WARN("usbmmidd: extended layout custom mode {}x{} table "
                   "registration returned error={}, continuing with driver table",
                   norm_w, norm_h, mode_reg);
        } else if (!handle->via_helper && handle->plugged_count > 0) {
          std::string replug_err;
          ReleaseUsbmmiddDisplays(handle->plugged_count, &replug_err,
                                  &handle->local_plug);
          handle->plugged_count = 0;
          handle->local_plug = {};
          handle->device_name.clear();
          handle->target = {};
          int new_plugged = 0;
          ExtendedDisplayTargetInfo new_target{};
          if (!ProvisionExtendedUsbmmiddMonitorRaw(
                  wanted, &new_plugged, &handle->local_plug, &new_target,
                  &replug_err, false)) {
            LOG_ERROR("usbmmidd: custom mode {}x{} replug failed ({}); "
                      "marking extended display inactive",
                      norm_w, norm_h, replug_err);
            handle->active = false;
            handle->monitor = nullptr;
            handle->bounds = {0, 0, 0, 0};
            SetError(error, replug_err.empty() ? "usbmmidd_custom_replug_failed"
                                               : replug_err);
            return false;
          }
          handle->plugged_count = new_plugged > 0 ? new_plugged : 1;
          handle->target = new_target;
        }
      }
    }
  }

  ExtendedDisplayPlacementResult placed{};
  if (!EnsureExtendedDisplayTopologyAndPlace(
          handle->device_name, handle->target, placement, norm_w, norm_h,
          norm_hz, &placed, error, has_custom_position, custom_left, custom_top,
          norm_dpi, MakeDefaultExtendedDisplayDpiOps())) {
    return false;
  }
  handle->device_name = std::move(placed.device_name);
  handle->monitor = placed.monitor;
  handle->bounds = placed.bounds;
  handle->placement = ResolveEffectivePlacement(
      handle->device_name, handle->bounds, placement, has_custom_position);
  handle->applied_width = placed.applied_width;
  handle->applied_height = placed.applied_height;
  handle->applied_refresh_rate = placed.applied_refresh_rate;
  handle->applied_dpi_percent = placed.applied_dpi_percent;
  return true;
}

ExtendedDisplayGeometryRefreshResult RefreshExtendedDisplayGeometry(
    ExtendedDisplayHandle* handle, bool query_dpi) {
  ExtendedDisplayGeometryRefreshResult result{};
  if (handle == nullptr || !handle->active) return result;

  ScopedWindowsPhysicalCoordinates physical_coords;
  std::wstring live_device = handle->device_name;
  HMONITOR monitor = nullptr;
  RECT bounds{0, 0, 0, 0};
  DEVMODEW dm{};

  bool queried = !live_device.empty() &&
                 QueryExtendedDisplayMonitorAndBounds(live_device, &monitor,
                                                      &bounds, &dm);
  if ((!queried || monitor == nullptr) && handle->target.Valid()) {
    std::wstring resolved_dev;
    bool is_active = false;
    bool is_cloned = false;
    if (extended_topology_detail::InspectActiveTargetState(
            handle->target, live_device, &resolved_dev, &is_active,
            &is_cloned) &&
        is_active && !is_cloned && !resolved_dev.empty()) {
      live_device = std::move(resolved_dev);
      queried = QueryExtendedDisplayMonitorAndBounds(live_device, &monitor,
                                                     &bounds, &dm);
    }
  }
  if (!queried || bounds.right <= bounds.left || bounds.bottom <= bounds.top) {
    return result;
  }

  const int new_w = dm.dmPelsWidth > 0
                        ? static_cast<int>(dm.dmPelsWidth)
                        : static_cast<int>(bounds.right - bounds.left);
  const int new_h = dm.dmPelsHeight > 0
                        ? static_cast<int>(dm.dmPelsHeight)
                        : static_cast<int>(bounds.bottom - bounds.top);
  if (new_w <= 0 || new_h <= 0) return result;

  const int new_hz =
      dm.dmDisplayFrequency > 0
          ? NormalizeExtendedDisplayRefreshRate(
                static_cast<int>(dm.dmDisplayFrequency))
          : (handle->applied_refresh_rate > 0
                 ? handle->applied_refresh_rate
                 : kDefaultExtendedDisplayRefreshRate);

  int new_dpi = handle->applied_dpi_percent;
  if (query_dpi) {
    const int observed_dpi = QueryExtendedDisplayDpiPercent(live_device);
    if (observed_dpi > 0) new_dpi = observed_dpi;
  }

  const bool device_changed =
      _wcsicmp(live_device.c_str(), handle->device_name.c_str()) != 0;
  const bool monitor_changed = (monitor != handle->monitor);
  const bool mode_changed = (new_w != handle->applied_width) ||
                            (new_h != handle->applied_height) ||
                            (new_hz != handle->applied_refresh_rate);
  const bool bounds_changed =
      (bounds.left != handle->bounds.left) ||
      (bounds.top != handle->bounds.top) ||
      (bounds.right != handle->bounds.right) ||
      (bounds.bottom != handle->bounds.bottom);
  const bool dpi_changed = (new_dpi != handle->applied_dpi_percent);

  ExtendedDisplayPlacement new_placement = handle->placement;
  if (device_changed || monitor_changed || mode_changed || bounds_changed) {
    const auto others = EnumerateExtendedDesktopDisplays(live_device);
    const DisplayRect vrect{static_cast<int>(bounds.left),
                            static_cast<int>(bounds.top),
                            static_cast<int>(bounds.right),
                            static_cast<int>(bounds.bottom), false};
    new_placement =
        InferExtendedDisplayPlacement(others, vrect, handle->placement);
  }
  const bool placement_changed = (new_placement != handle->placement);

  handle->device_name = live_device;
  handle->monitor = monitor;
  handle->bounds = bounds;
  handle->placement = new_placement;
  handle->applied_width = new_w;
  handle->applied_height = new_h;
  handle->applied_refresh_rate = new_hz;
  handle->applied_dpi_percent = new_dpi;

  result.ok = true;
  result.monitor_or_mode_changed =
      device_changed || monitor_changed || mode_changed;
  result.bounds_changed = bounds_changed;
  result.dpi_changed = dpi_changed;
  result.placement_changed = placement_changed;
  result.changed = result.monitor_or_mode_changed || result.bounds_changed ||
                   result.dpi_changed || result.placement_changed;
  result.device_name = handle->device_name;
  result.monitor = handle->monitor;
  result.bounds = handle->bounds;
  result.placement = handle->placement;
  result.applied_width = handle->applied_width;
  result.applied_height = handle->applied_height;
  result.applied_refresh_rate = handle->applied_refresh_rate;
  result.applied_dpi_percent = handle->applied_dpi_percent;
  return result;
}

bool ReleaseExtendedUsbmmiddDisplay(ExtendedDisplayHandle* handle,
                                    std::string* error) {
  if (handle == nullptr) return true;
  if (!handle->active && handle->plugged_count <= 0 &&
      handle->vda_lease == nullptr) {
    if (!handle->recovery_file_path.empty()) {
      RemoveExtendedDisplayRecoveryRecord(handle->recovery_file_path,
                                          handle->recovery_io);
    }
    return true;
  }

  bool ok = false;
  if (handle->vda_lease != nullptr) {
    handle->vda_lease->Release();
    handle->vda_lease.reset();
    ok = true;
  } else if (handle->via_helper) {
    const std::wstring pipe = CurrentSessionHelperPipeName();
    nlohmann::json reply;
    DWORD code = ERROR_SUCCESS;
    if (!pipe.empty() &&
        QuerySessionHelperPipe(pipe, kCrossDeskExtendedDisplayUnplugCommand,
                               2000, &reply, error, &code)) {
      ExtendedHelperStatus st;
      ok = WaitForExtendedHelperJob(pipe, 15000, &st, error);
    }
  } else {
    ok = ReleaseUsbmmiddDisplays(handle->plugged_count, error,
                                 &handle->local_plug);
  }

  if (ok) {
    if (!handle->recovery_file_path.empty()) {
      RemoveExtendedDisplayRecoveryRecord(handle->recovery_file_path,
                                          handle->recovery_io);
    }
    const auto released_backend = handle->backend_kind;
    handle->active = false;
    handle->via_helper = false;
    handle->backend_kind = VirtualDisplayBackendKind::kNone;
    handle->plugged_count = 0;
    handle->target = {};
    handle->device_name.clear();
    handle->monitor = nullptr;
    handle->bounds = RECT{0, 0, 0, 0};
    handle->applied_width = 0;
    handle->applied_height = 0;
    handle->applied_refresh_rate = 0;
    handle->applied_dpi_percent = 0;
    LOG_INFO("virtual display ({}): extended virtual display released",
             VirtualDisplayBackendName(released_backend));
  } else {
    LOG_WARN("virtual display: extended virtual display release failed, "
             "error={}",
             error ? *error : std::string("unknown"));
  }
  return ok;
}

ExtendedDisplayRecoveryCleanupResult CleanupStaleExtendedDisplayRecovery(
    const std::filesystem::path& recovery_file_path,
    const ExtendedDisplayRecoveryIo& recovery_io, bool allow_helper_pipe) {
  ExtendedDisplayRecoveryCleanupResult result;
  const std::filesystem::path path = recovery_file_path.empty()
                                         ? DefaultExtendedDisplayRecoveryPath()
                                         : recovery_file_path;
  if (path.empty()) return result;

  std::error_code exists_ec;
  if (!std::filesystem::exists(path, exists_ec)) return result;
  result.found_record = true;

  const std::optional<std::string> raw_record =
      recovery_io.read
          ? recovery_io.read(path)
          : extended_topology_detail::ReadPrivateExtendedRecoveryFile(path);
  ExtendedDisplayRecoveryRecord record{};
  const bool parsed = raw_record.has_value() &&
                      ParseExtendedDisplayRecoveryRecord(*raw_record, &record);
  if (!parsed) {
    LOG_WARN("usbmmidd: removing corrupt extended display recovery record");
    RemoveExtendedDisplayRecoveryRecord(path, recovery_io);
    result.error = "invalid_recovery_record";
    return result;
  }

  std::optional<TargetSet> persisted_previous_targets;
  if (raw_record.has_value() &&
      IsJsonNestingWithinLimit(*raw_record, 16)) {
    const auto parsed_json =
        nlohmann::json::parse(*raw_record, nullptr, false);
    if (parsed_json.is_object() &&
        parsed_json.value("has_previous_targets", false) &&
        parsed_json.contains("previous_targets") &&
        parsed_json["previous_targets"].is_array() &&
        parsed_json["previous_targets"].size() <= 16) {
      TargetSet prev_set;
      bool array_valid = true;
      for (const auto& item : parsed_json["previous_targets"]) {
        if (!item.is_object() || !item.contains("luid_high") ||
            !item.contains("luid_low") || !item.contains("target_id") ||
            !item["luid_high"].is_number_integer() ||
            !item["luid_low"].is_number_unsigned() ||
            !item["target_id"].is_number_unsigned()) {
          array_valid = false;
          break;
        }
        prev_set.emplace(
            static_cast<LONG>(item["luid_high"].get<int32_t>()),
            static_cast<DWORD>(item["luid_low"].get<uint32_t>()),
            static_cast<UINT32>(item["target_id"].get<uint32_t>()));
      }
      if (array_valid) {
        persisted_previous_targets = std::move(prev_set);
      }
    }
  }

  if (IsWindowsProcessStillAlive(static_cast<DWORD>(record.owner_pid))) {
    result.owner_still_alive = true;
    return result;
  }

  if (record.plugged_count <= 0) {
    RemoveExtendedDisplayRecoveryRecord(path, recovery_io);
    result.cleaned = true;
    return result;
  }

  if (record.via_helper && allow_helper_pipe) {
    const std::wstring pipe = CurrentSessionHelperPipeName();
    if (!pipe.empty()) {
      nlohmann::json reply;
      std::string err;
      DWORD code = ERROR_SUCCESS;
      if (QuerySessionHelperPipe(pipe, kCrossDeskExtendedDisplayUnplugCommand,
                                 2000, &reply, &err, &code)) {
        ExtendedHelperStatus st;
        if (WaitForExtendedHelperJob(pipe, 15000, &st, &err)) {
          RemoveExtendedDisplayRecoveryRecord(path, recovery_io);
          result.cleaned = true;
          LOG_INFO("usbmmidd: cleaned stale helper extended display from "
                   "exited pid={}",
                   record.owner_pid);
          return result;
        }
      }
    }
  }

  const auto connected = ConnectedUsbmmiddTargets();
  if (!connected) {
    result.error = "usbmmidd_display_query_failed";
    return result;
  }
  if (connected->empty()) {
    RemoveExtendedDisplayRecoveryRecord(path, recovery_io);
    result.cleaned = true;
    return result;
  }

  if (record.HasTarget()) {
    const UsbmmiddPlug::Target recorded_target(
        static_cast<LONG>(record.target_luid_high),
        static_cast<DWORD>(record.target_luid_low),
        static_cast<UINT32>(record.target_id));
    if (connected->count(recorded_target) == 0) {
      // Our crashed display is already gone; do not touch unrelated monitors.
      RemoveExtendedDisplayRecoveryRecord(path, recovery_io);
      result.cleaned = true;
      return result;
    }
    if (!HasLocalProvisioningPrivileges()) {
      result.error = kExtendedDisplayReasonRequiresElevation;
      return result;
    }
    UsbmmiddPlug recovered_owner;
    if (persisted_previous_targets.has_value()) {
      // Enforce true LIFO validation against the exact pre-plug target set
      // recorded before insertion; never fabricate previous from *connected.
      recovered_owner.previous = *persisted_previous_targets;
    } else if (connected->size() == 1) {
      // Legacy recovery record without previous_targets is unambiguous only
      // when our recorded target is the sole active usbmmidd display.
      recovered_owner.previous = TargetSet{};
    } else {
      LOG_WARN("usbmmidd: skipping stale extended display auto-unplug for "
               "exited pid={} because {} virtual monitors exist without "
               "persisted previous_targets",
               record.owner_pid, connected->size());
      RemoveExtendedDisplayRecoveryRecord(path, recovery_io);
      result.error = "usbmmidd_previous_targets_missing";
      return result;
    }
    recovered_owner.added = recorded_target;
    std::string release_err;
    if (ReleaseUsbmmiddDisplays(1, &release_err, &recovered_owner)) {
      RemoveExtendedDisplayRecoveryRecord(path, recovery_io);
      result.cleaned = true;
      LOG_INFO("usbmmidd: cleaned stale extended display target from exited "
               "pid={}",
               record.owner_pid);
      return result;
    }
    result.error = release_err;
    return result;
  }

  // Crash happened before target identity was recorded. Release only when the
  // plugged count matches unambiguously so user monitors are never disturbed.
  if (static_cast<int>(connected->size()) != record.plugged_count) {
    RemoveExtendedDisplayRecoveryRecord(path, recovery_io);
    result.error = "usbmmidd_target_order_unknown";
    return result;
  }
  if (!HasLocalProvisioningPrivileges()) {
    result.error = kExtendedDisplayReasonRequiresElevation;
    return result;
  }
  UsbmmiddPlug fallback_owner;
  std::string release_err;
  if (ReleaseUsbmmiddDisplays(record.plugged_count, &release_err,
                              &fallback_owner)) {
    RemoveExtendedDisplayRecoveryRecord(path, recovery_io);
    result.cleaned = true;
    LOG_INFO("usbmmidd: cleaned stale extended display from exited pid={}",
             record.owner_pid);
    return result;
  }
  result.error = release_err;
  return result;
}

}  // namespace crossdesk
