/*
 * @Author: DI JUNKUN
 * @Date: 2026-12-24
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef CROSSDESK_CROSSDECK_VDA_DRIVER_INSTALLER_H_
#define CROSSDESK_CROSSDECK_VDA_DRIVER_INSTALLER_H_

#include <array>
#include <cstdint>
#include <cstring>
#include <cwchar>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "crossdeck_vda_ioctl.h"

namespace crossdesk {
namespace vda {

enum class CrossDeckVdaInstallStatus {
  kSuccess = 0,
  kRebootRequired = 1,
  kPackageMissing = 2,
  kUnsupportedOsOrArch = 3,
  kElevationRequired = 4,
  kCertTampered = 5,
  kBlockedByPolicy = 6,
  kFailed = 7,
};

struct CrossDeckVdaInstallResult {
  CrossDeckVdaInstallStatus status = CrossDeckVdaInstallStatus::kFailed;
  uint32_t win32_error = 0u;
  bool should_fallback_to_usbmmidd = false;
  std::string error;

  bool Ok() const {
    return status == CrossDeckVdaInstallStatus::kSuccess ||
           status == CrossDeckVdaInstallStatus::kRebootRequired;
  }
};

struct CrossDeckVdaUninstallResult {
  bool ok = false;
  bool reboot_required = false;
  uint32_t win32_error = 0u;
  std::string error;
};

inline bool ShouldFallbackToUsbmmidd(CrossDeckVdaInstallStatus status) {
  switch (status) {
    case CrossDeckVdaInstallStatus::kPackageMissing:
    case CrossDeckVdaInstallStatus::kUnsupportedOsOrArch:
    case CrossDeckVdaInstallStatus::kBlockedByPolicy:
    case CrossDeckVdaInstallStatus::kFailed:
      return true;
    case CrossDeckVdaInstallStatus::kSuccess:
    case CrossDeckVdaInstallStatus::kRebootRequired:
    case CrossDeckVdaInstallStatus::kElevationRequired:
    case CrossDeckVdaInstallStatus::kCertTampered:
      return false;
  }
  return false;
}

struct CrossDeckVdaPackage {
  std::filesystem::path directory;
  std::filesystem::path dll;
  std::filesystem::path inf;
  std::filesystem::path cat;
  std::filesystem::path cer;

  bool Available() const {
    return !directory.empty() && !dll.empty() && !inf.empty() && !cat.empty() &&
           !cer.empty();
  }
};

}  // namespace vda
}  // namespace crossdesk

#if defined(_WIN32) && !defined(CROSSDESK_VDA_POLICY_ONLY)
// clang-format off
#include <Windows.h>
#include <SetupAPI.h>
#include <wincrypt.h>
// clang-format on

#include "crossdeck_vda_client.h"
#include "rd_log.h"
#include "usbmmidd_policy.h"

namespace crossdesk {
namespace vda {

namespace installer_detail {

// Explicit WINAPI typedefs for all dynamically loaded Win32 DLLs so MSVC
// x86/x64 /W4 /WX compiles cleanly with zero extra static link libraries.
using CertCreateCertificateContextFn = PCCERT_CONTEXT(WINAPI*)(
    DWORD dwCertEncodingType, const BYTE* pbCertEncoded, DWORD cbCertEncoded);
using CertFreeCertificateContextFn = BOOL(WINAPI*)(PCCERT_CONTEXT pCertContext);
using CertGetCertificateContextPropertyFn = BOOL(WINAPI*)(
    PCCERT_CONTEXT pCertContext, DWORD dwPropId, void* pvData, DWORD* pcbData);
using CertOpenStoreFn = HCERTSTORE(WINAPI*)(LPCSTR lpszStoreProvider,
                                            DWORD dwEncodingType,
                                            HCRYPTPROV_LEGACY hCryptProv,
                                            DWORD dwFlags, const void* pvPara);
using CertCloseStoreFn = BOOL(WINAPI*)(HCERTSTORE hCertStore, DWORD dwFlags);
using CertFindCertificateInStoreFn = PCCERT_CONTEXT(WINAPI*)(
    HCERTSTORE hCertStore, DWORD dwCertEncodingType, DWORD dwFindFlags,
    DWORD dwFindType, const void* pvFindPara, PCCERT_CONTEXT pPrevCertContext);
using CertAddEncodedCertificateToStoreFn = BOOL(WINAPI*)(
    HCERTSTORE hCertStore, DWORD dwCertEncodingType, const BYTE* pbCertEncoded,
    DWORD cbCertEncoded, DWORD dwAddDisposition,
    PCCERT_CONTEXT* ppCertContext);
using CertDeleteCertificateFromStoreFn =
    BOOL(WINAPI*)(PCCERT_CONTEXT pCertContext);

using DiInstallDriverWFn = BOOL(WINAPI*)(HWND hwndParent, LPCWSTR InfPath,
                                         DWORD Flags, PBOOL NeedReboot);
using DiUninstallDeviceFn = BOOL(WINAPI*)(HWND hwndParent, HDEVINFO DeviceInfoSet,
                                          PSP_DEVINFO_DATA DeviceInfoData,
                                          DWORD Flags, PBOOL NeedReboot);
using DiUninstallDriverWFn = BOOL(WINAPI*)(HWND hwndParent, LPCWSTR InfPath,
                                           DWORD Flags, PBOOL NeedReboot);
using UpdateDriverForPlugAndPlayDevicesWFn =
    BOOL(WINAPI*)(HWND hwndParent, LPCWSTR HardwareId, LPCWSTR FullInfPath,
                  DWORD InstallFlags, PBOOL bRebootRequired);

using CmGetDevNodeStatusFn = DWORD(WINAPI*)(PULONG pulStatus,
                                            PULONG pulProblemNumber,
                                            DWORD dnDevInst, ULONG ulFlags);

struct RtlOsVersionInfoW {
  ULONG dwOSVersionInfoSize;
  ULONG dwMajorVersion;
  ULONG dwMinorVersion;
  ULONG dwBuildNumber;
  ULONG dwPlatformId;
  WCHAR szCSDVersion[128];
};
using RtlGetVersionFn = LONG(WINAPI*)(RtlOsVersionInfoW* lpVersionInformation);

// Standard Newdev / CfgMgr32 constants (defined locally to avoid header pulls).
inline constexpr DWORD kDiirFlagForceInf = 0x00000002u;
inline constexpr DWORD kInstallFlagForce = 0x00000001u;
inline constexpr ULONG kDnStarted = 0x00000008u;
inline constexpr DWORD kCrSuccess = 0x00000000u;

struct DynamicWin32Apis {
  HMODULE crypt32 = nullptr;
  HMODULE newdev = nullptr;
  HMODULE cfgmgr32 = nullptr;

  CertCreateCertificateContextFn cert_create_context = nullptr;
  CertFreeCertificateContextFn cert_free_context = nullptr;
  CertGetCertificateContextPropertyFn cert_get_property = nullptr;
  CertOpenStoreFn cert_open_store = nullptr;
  CertCloseStoreFn cert_close_store = nullptr;
  CertFindCertificateInStoreFn cert_find_in_store = nullptr;
  CertAddEncodedCertificateToStoreFn cert_add_encoded = nullptr;
  CertDeleteCertificateFromStoreFn cert_delete_from_store = nullptr;

  DiInstallDriverWFn di_install_driver = nullptr;
  DiUninstallDeviceFn di_uninstall_device = nullptr;
  DiUninstallDriverWFn di_uninstall_driver = nullptr;
  UpdateDriverForPlugAndPlayDevicesWFn update_driver_pnp = nullptr;

  CmGetDevNodeStatusFn cm_get_devnode_status = nullptr;

  bool LoadCrypt32() {
    if (crypt32 == nullptr) {
      crypt32 =
          LoadLibraryExW(L"Crypt32.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    }
    if (crypt32 == nullptr) return false;
    cert_create_context = reinterpret_cast<CertCreateCertificateContextFn>(
        GetProcAddress(crypt32, "CertCreateCertificateContext"));
    cert_free_context = reinterpret_cast<CertFreeCertificateContextFn>(
        GetProcAddress(crypt32, "CertFreeCertificateContext"));
    cert_get_property = reinterpret_cast<CertGetCertificateContextPropertyFn>(
        GetProcAddress(crypt32, "CertGetCertificateContextProperty"));
    cert_open_store = reinterpret_cast<CertOpenStoreFn>(
        GetProcAddress(crypt32, "CertOpenStore"));
    cert_close_store = reinterpret_cast<CertCloseStoreFn>(
        GetProcAddress(crypt32, "CertCloseStore"));
    cert_find_in_store = reinterpret_cast<CertFindCertificateInStoreFn>(
        GetProcAddress(crypt32, "CertFindCertificateInStore"));
    cert_add_encoded = reinterpret_cast<CertAddEncodedCertificateToStoreFn>(
        GetProcAddress(crypt32, "CertAddEncodedCertificateToStore"));
    cert_delete_from_store = reinterpret_cast<CertDeleteCertificateFromStoreFn>(
        GetProcAddress(crypt32, "CertDeleteCertificateFromStore"));
    return cert_create_context != nullptr && cert_free_context != nullptr &&
           cert_get_property != nullptr && cert_open_store != nullptr &&
           cert_close_store != nullptr && cert_find_in_store != nullptr &&
           cert_add_encoded != nullptr && cert_delete_from_store != nullptr;
  }

  bool LoadNewdev() {
    if (newdev == nullptr) {
      newdev =
          LoadLibraryExW(L"Newdev.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    }
    if (newdev == nullptr) return false;
    di_install_driver = reinterpret_cast<DiInstallDriverWFn>(
        GetProcAddress(newdev, "DiInstallDriverW"));
    di_uninstall_device = reinterpret_cast<DiUninstallDeviceFn>(
        GetProcAddress(newdev, "DiUninstallDevice"));
    di_uninstall_driver = reinterpret_cast<DiUninstallDriverWFn>(
        GetProcAddress(newdev, "DiUninstallDriverW"));
    update_driver_pnp = reinterpret_cast<UpdateDriverForPlugAndPlayDevicesWFn>(
        GetProcAddress(newdev, "UpdateDriverForPlugAndPlayDevicesW"));
    return di_install_driver != nullptr && update_driver_pnp != nullptr;
  }

  bool LoadCfgMgr32() {
    if (cfgmgr32 == nullptr) {
      cfgmgr32 = LoadLibraryExW(L"CfgMgr32.dll", nullptr,
                                LOAD_LIBRARY_SEARCH_SYSTEM32);
    }
    if (cfgmgr32 == nullptr) return false;
    cm_get_devnode_status = reinterpret_cast<CmGetDevNodeStatusFn>(
        GetProcAddress(cfgmgr32, "CM_Get_DevNode_Status"));
    return cm_get_devnode_status != nullptr;
  }

  ~DynamicWin32Apis() {
    if (cfgmgr32 != nullptr) FreeLibrary(cfgmgr32);
    if (newdev != nullptr) FreeLibrary(newdev);
    if (crypt32 != nullptr) FreeLibrary(crypt32);
  }
};

inline bool IsAdminOrSystemProcess() {
  BYTE sid[SECURITY_MAX_SID_SIZE]{};
  DWORD size = sizeof(sid);
  BOOL member = FALSE;
  if (CreateWellKnownSid(WinBuiltinAdministratorsSid, nullptr, sid, &size) &&
      CheckTokenMembership(nullptr, sid, &member) && member) {
    return true;
  }
  size = sizeof(sid);
  member = FALSE;
  return CreateWellKnownSid(WinLocalSystemSid, nullptr, sid, &size) &&
         CheckTokenMembership(nullptr, sid, &member) && member;
}

inline std::filesystem::path CurrentExeDirectory() {
  wchar_t module_path[MAX_PATH] = {};
  const DWORD len = GetModuleFileNameW(nullptr, module_path, MAX_PATH);
  if (len == 0u || len >= MAX_PATH) return {};
  return std::filesystem::path(module_path).parent_path();
}

inline bool ReadFileBytes(const std::filesystem::path& path,
                          std::vector<BYTE>* out) {
  if (out == nullptr) return false;
  out->clear();
  std::ifstream file(path, std::ios::binary | std::ios::ate);
  if (!file) return false;
  const std::streampos end_pos = file.tellg();
  if (end_pos <= 0 || end_pos > 1024 * 1024) return false;
  out->resize(static_cast<size_t>(end_pos));
  file.seekg(0, std::ios::beg);
  return static_cast<bool>(
      file.read(reinterpret_cast<char*>(out->data()), end_pos));
}

inline std::string ReadSmallTextFile(const std::filesystem::path& path) {
  std::ifstream file(path, std::ios::binary);
  if (!file) return {};
  std::ostringstream ss;
  ss << file.rdbuf();
  return ss.str();
}

inline std::string NarrowWide(const std::wstring& value) {
  if (value.empty()) return {};
  const int size = WideCharToMultiByte(CP_UTF8, 0, value.data(),
                                       static_cast<int>(value.size()), nullptr,
                                       0, nullptr, nullptr);
  if (size <= 0) return {};
  std::string out(static_cast<size_t>(size), '\0');
  WideCharToMultiByte(CP_UTF8, 0, value.data(), static_cast<int>(value.size()),
                      out.data(), size, nullptr, nullptr);
  return out;
}

inline bool DeviceHasCrossDeckVdaHardwareId(HDEVINFO device_info,
                                            SP_DEVINFO_DATA* device_data) {
  DWORD required = 0;
  SetupDiGetDeviceRegistryPropertyW(device_info, device_data, SPDRP_HARDWAREID,
                                    nullptr, nullptr, 0, &required);
  if (required == 0u) return false;
  std::vector<wchar_t> buffer(required / sizeof(wchar_t) + 2u, L'\0');
  if (!SetupDiGetDeviceRegistryPropertyW(
          device_info, device_data, SPDRP_HARDWAREID, nullptr,
          reinterpret_cast<BYTE*>(buffer.data()),
          static_cast<DWORD>(buffer.size() * sizeof(wchar_t)), nullptr)) {
    return false;
  }
  for (const wchar_t* id = buffer.data(); *id != L'\0';
       id += std::wcslen(id) + 1u) {
    if (_wcsicmp(id, kCrossDeckVdaHardwareId) == 0) return true;
  }
  return false;
}

inline bool ReadInstalledDevnodeDriverVersion(HDEVINFO device_info,
                                              SP_DEVINFO_DATA* device_data,
                                              uint64_t* packed_out) {
  if (packed_out == nullptr) return false;
  *packed_out = 0u;
  DWORD required = 0;
  SetupDiGetDeviceRegistryPropertyW(device_info, device_data, SPDRP_DRIVER,
                                    nullptr, nullptr, 0, &required);
  if (required == 0u) return false;
  std::vector<wchar_t> driver_key(required / sizeof(wchar_t) + 2u, L'\0');
  if (!SetupDiGetDeviceRegistryPropertyW(
          device_info, device_data, SPDRP_DRIVER, nullptr,
          reinterpret_cast<BYTE*>(driver_key.data()),
          static_cast<DWORD>(driver_key.size() * sizeof(wchar_t)), nullptr)) {
    return false;
  }
  const std::wstring reg_path =
      std::wstring(L"SYSTEM\\CurrentControlSet\\Control\\Class\\") +
      driver_key.data();
  wchar_t ver_buf[64] = {};
  DWORD ver_size = sizeof(ver_buf);
  if (RegGetValueW(HKEY_LOCAL_MACHINE, reg_path.c_str(), L"DriverVersion",
                   RRF_RT_REG_SZ | RRF_SUBKEY_WOW6464KEY, nullptr, ver_buf,
                   &ver_size) != ERROR_SUCCESS) {
    return false;
  }
  return ParseDriverVersionQuad(NarrowWide(ver_buf), packed_out);
}

struct ScopedSetupMutex {
  HANDLE handle = nullptr;
  bool locked = false;

  bool Acquire(DWORD timeout_ms = 60000u) {
    handle = CreateMutexW(nullptr, FALSE, kCrossDeckVdaSetupMutexName);
    if (handle == nullptr) return false;
    const DWORD wait = WaitForSingleObject(handle, timeout_ms);
    locked = (wait == WAIT_OBJECT_0 || wait == WAIT_ABANDONED);
    return locked;
  }

  ~ScopedSetupMutex() {
    if (locked && handle != nullptr) ReleaseMutex(handle);
    if (handle != nullptr) CloseHandle(handle);
  }
};

inline bool ReadRegDword64(const wchar_t* value_name, DWORD* out) {
  if (out == nullptr) return false;
  DWORD size = sizeof(*out);
  return RegGetValueW(HKEY_LOCAL_MACHINE, kCrossDeckVdaInstallMarkerKey,
                      value_name, RRF_RT_REG_DWORD | RRF_SUBKEY_WOW6464KEY,
                      nullptr, out, &size) == ERROR_SUCCESS;
}

inline std::wstring ReadRegString64(const wchar_t* value_name) {
  DWORD size = 0;
  if (RegGetValueW(HKEY_LOCAL_MACHINE, kCrossDeckVdaInstallMarkerKey,
                   value_name, RRF_RT_REG_SZ | RRF_SUBKEY_WOW6464KEY, nullptr,
                   nullptr, &size) != ERROR_SUCCESS ||
      size < sizeof(wchar_t)) {
    return {};
  }
  std::vector<wchar_t> buf(size / sizeof(wchar_t) + 1u, L'\0');
  if (RegGetValueW(HKEY_LOCAL_MACHINE, kCrossDeckVdaInstallMarkerKey,
                   value_name, RRF_RT_REG_SZ | RRF_SUBKEY_WOW6464KEY, nullptr,
                   buf.data(), &size) != ERROR_SUCCESS) {
    return {};
  }
  return std::wstring(buf.data());
}

inline bool WriteRegDword64(const wchar_t* value_name, DWORD value) {
  HKEY key = nullptr;
  if (RegCreateKeyExW(HKEY_LOCAL_MACHINE, kCrossDeckVdaInstallMarkerKey, 0,
                      nullptr, 0, KEY_SET_VALUE | KEY_WOW64_64KEY, nullptr,
                      &key, nullptr) != ERROR_SUCCESS) {
    return false;
  }
  const LONG rc = RegSetValueExW(key, value_name, 0, REG_DWORD,
                                 reinterpret_cast<const BYTE*>(&value),
                                 sizeof(value));
  RegCloseKey(key);
  return rc == ERROR_SUCCESS;
}

inline bool WriteRegString64(const wchar_t* value_name,
                             const std::wstring& value) {
  HKEY key = nullptr;
  if (RegCreateKeyExW(HKEY_LOCAL_MACHINE, kCrossDeckVdaInstallMarkerKey, 0,
                      nullptr, 0, KEY_SET_VALUE | KEY_WOW64_64KEY, nullptr,
                      &key, nullptr) != ERROR_SUCCESS) {
    return false;
  }
  const LONG rc = RegSetValueExW(
      key, value_name, 0, REG_SZ, reinterpret_cast<const BYTE*>(value.c_str()),
      static_cast<DWORD>((value.size() + 1u) * sizeof(wchar_t)));
  RegCloseKey(key);
  return rc == ERROR_SUCCESS;
}

inline void DeleteRegValue64(const wchar_t* value_name) {
  HKEY key = nullptr;
  if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, kCrossDeckVdaInstallMarkerKey, 0,
                    KEY_SET_VALUE | KEY_WOW64_64KEY, &key) == ERROR_SUCCESS) {
    RegDeleteValueW(key, value_name);
    RegCloseKey(key);
  }
}

// Deletes ONLY certificates in LocalMachine\<store_name> whose SHA-1 matches
// |expected_sha1| byte-for-byte. NEVER matches by CN/Subject.
inline bool DeleteCertificateBySha1(const DynamicWin32Apis& apis,
                                    const wchar_t* store_name,
                                    const std::array<uint8_t, 20>& expected_sha1,
                                    DWORD* error_out = nullptr) {
  if (error_out != nullptr) *error_out = ERROR_SUCCESS;
  HCERTSTORE store = apis.cert_open_store(
      CERT_STORE_PROV_SYSTEM_W, 0, 0,
      CERT_SYSTEM_STORE_LOCAL_MACHINE | CERT_STORE_OPEN_EXISTING_FLAG,
      store_name);
  if (store == nullptr) {
    const DWORD err = GetLastError();
    if (error_out != nullptr) *error_out = err;
    return err == ERROR_FILE_NOT_FOUND;
  }
  CRYPT_HASH_BLOB blob{};
  blob.cbData = static_cast<DWORD>(expected_sha1.size());
  blob.pbData = const_cast<BYTE*>(expected_sha1.data());

  bool ok = true;
  while (true) {
    PCCERT_CONTEXT found = apis.cert_find_in_store(
        store, X509_ASN_ENCODING | PKCS_7_ASN_ENCODING, 0, CERT_FIND_SHA1_HASH,
        &blob, nullptr);
    if (found == nullptr) break;
    // CertDeleteCertificateFromStore always frees |found|.
    if (!apis.cert_delete_from_store(found)) {
      if (error_out != nullptr) *error_out = GetLastError();
      ok = false;
      break;
    }
  }
  apis.cert_close_store(store, 0);
  return ok;
}

inline bool EnsureCertificateInStore(
    const DynamicWin32Apis& apis, const wchar_t* store_name,
    const std::vector<BYTE>& der_bytes,
    const std::array<uint8_t, 20>& expected_sha1, bool* added_this_run,
    DWORD* error_out) {
  if (added_this_run != nullptr) *added_this_run = false;
  if (error_out != nullptr) *error_out = ERROR_SUCCESS;
  HCERTSTORE store = apis.cert_open_store(
      CERT_STORE_PROV_SYSTEM_W, 0, 0,
      CERT_SYSTEM_STORE_LOCAL_MACHINE | CERT_STORE_OPEN_EXISTING_FLAG,
      store_name);
  if (store == nullptr) {
    if (error_out != nullptr) *error_out = GetLastError();
    return false;
  }
  CRYPT_HASH_BLOB blob{};
  blob.cbData = static_cast<DWORD>(expected_sha1.size());
  blob.pbData = const_cast<BYTE*>(expected_sha1.data());
  PCCERT_CONTEXT existing = apis.cert_find_in_store(
      store, X509_ASN_ENCODING | PKCS_7_ASN_ENCODING, 0, CERT_FIND_SHA1_HASH,
      &blob, nullptr);
  if (existing != nullptr) {
    apis.cert_free_context(existing);
    apis.cert_close_store(store, 0);
    return true;
  }
  const BOOL added = apis.cert_add_encoded(
      store, X509_ASN_ENCODING | PKCS_7_ASN_ENCODING, der_bytes.data(),
      static_cast<DWORD>(der_bytes.size()), CERT_STORE_ADD_REPLACE_EXISTING,
      nullptr);
  const DWORD err = added ? ERROR_SUCCESS : GetLastError();
  apis.cert_close_store(store, 0);
  if (!added) {
    if (error_out != nullptr) *error_out = err;
    return false;
  }
  if (added_this_run != nullptr) *added_this_run = true;
  return true;
}

inline bool RemoveAllCrossDeckVdaDevnodes(const DynamicWin32Apis& apis,
                                          bool* reboot_required = nullptr) {
  if (reboot_required != nullptr) *reboot_required = false;
  GUID class_guid = kCrossDeckVdaClassGuid;
  // Flags = 0 enumerates BOTH present and non-present (phantom/orphan) nodes.
  HDEVINFO set = SetupDiGetClassDevsW(&class_guid, nullptr, nullptr, 0);
  if (set == INVALID_HANDLE_VALUE) return true;

  bool all_ok = true;
  SP_DEVINFO_DATA dev{};
  dev.cbSize = sizeof(dev);
  for (DWORD idx = 0; SetupDiEnumDeviceInfo(set, idx, &dev); ++idx) {
    if (!DeviceHasCrossDeckVdaHardwareId(set, &dev)) continue;
    BOOL need_reboot = FALSE;
    bool removed = false;
    if (apis.di_uninstall_device != nullptr) {
      removed =
          apis.di_uninstall_device(nullptr, set, &dev, 0, &need_reboot) != FALSE;
    }
    if (!removed) {
      removed = SetupDiCallClassInstaller(DIF_REMOVE, set, &dev) != FALSE;
    }
    if (need_reboot && reboot_required != nullptr) *reboot_required = true;
    if (!removed) {
      all_ok = false;
      LOG_WARN("CrossDeckVda: failed to remove devnode, err={}",
               GetLastError());
    }
  }
  SetupDiDestroyDeviceInfoList(set);
  return all_ok;
}

inline bool QueryCrossDeckVdaDevnodeStatus(const DynamicWin32Apis& apis,
                                           bool* exists_out, bool* started_out,
                                           ULONG* problem_out,
                                           uint64_t* version_out) {
  if (exists_out != nullptr) *exists_out = false;
  if (started_out != nullptr) *started_out = false;
  if (problem_out != nullptr) *problem_out = 0u;
  if (version_out != nullptr) *version_out = 0u;

  GUID class_guid = kCrossDeckVdaClassGuid;
  HDEVINFO set =
      SetupDiGetClassDevsW(&class_guid, nullptr, nullptr, DIGCF_PRESENT);
  if (set == INVALID_HANDLE_VALUE) return false;

  bool found = false;
  SP_DEVINFO_DATA dev{};
  dev.cbSize = sizeof(dev);
  for (DWORD idx = 0; SetupDiEnumDeviceInfo(set, idx, &dev); ++idx) {
    if (!DeviceHasCrossDeckVdaHardwareId(set, &dev)) continue;
    found = true;
    if (exists_out != nullptr) *exists_out = true;
    ULONG status = 0u;
    ULONG problem = 0u;
    if (apis.cm_get_devnode_status != nullptr &&
        apis.cm_get_devnode_status(&status, &problem, dev.DevInst, 0) ==
            kCrSuccess) {
      if (started_out != nullptr) *started_out = (status & kDnStarted) != 0u;
      if (problem_out != nullptr) *problem_out = problem;
    }
    if (version_out != nullptr) {
      ReadInstalledDevnodeDriverVersion(set, &dev, version_out);
    }
    break;
  }
  SetupDiDestroyDeviceInfoList(set);
  return found;
}

inline std::vector<std::wstring> FindCrossDeckVdaOemInfs(
    const std::wstring& recorded_oem_inf) {
  std::vector<std::wstring> results;
  auto add_unique = [&](const std::wstring& name) {
    if (name.empty()) return;
    for (const auto& existing : results) {
      if (_wcsicmp(existing.c_str(), name.c_str()) == 0) return;
    }
    results.push_back(name);
  };
  if (!recorded_oem_inf.empty()) {
    add_unique(std::filesystem::path(recorded_oem_inf).filename().wstring());
  }

  wchar_t win_dir[MAX_PATH] = {};
  const UINT win_len = GetWindowsDirectoryW(win_dir, MAX_PATH);
  if (win_len == 0u || win_len >= MAX_PATH) return results;
  const std::filesystem::path inf_dir = std::filesystem::path(win_dir) / L"INF";
  std::error_code ec;
  for (const auto& entry : std::filesystem::directory_iterator(inf_dir, ec)) {
    if (!entry.is_regular_file(ec)) continue;
    const std::wstring fname = entry.path().filename().wstring();
    if (fname.size() < 8u || _wcsnicmp(fname.c_str(), L"oem", 3u) != 0 ||
        _wcsicmp(entry.path().extension().c_str(), L".inf") != 0) {
      continue;
    }
    const std::string text = ReadSmallTextFile(entry.path());
    if (text.empty()) continue;
    std::string lower;
    lower.reserve(text.size());
    for (char c : text) {
      lower.push_back(
          static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    }
    if (lower.find("crossdeckvda.cat") != std::string::npos &&
        lower.find("root\\crossdeck\\vda") != std::string::npos) {
      add_unique(fname);
    }
  }
  return results;
}

}  // namespace installer_detail

// True only on 64-bit process + 64-bit Windows 10 1903 (Build 18362)+.
inline bool IsCurrentSystemEligibleForCrossDeckVda() {
#if !defined(_WIN64)
  return false;
#else
  SYSTEM_INFO sys{};
  GetNativeSystemInfo(&sys);
  const bool is_64bit_os =
      sys.wProcessorArchitecture == PROCESSOR_ARCHITECTURE_AMD64 ||
      sys.wProcessorArchitecture == PROCESSOR_ARCHITECTURE_ARM64;
  if (!is_64bit_os) return false;

  HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
  if (ntdll == nullptr) return false;
  const installer_detail::RtlGetVersionFn rtl_get_version =
      reinterpret_cast<installer_detail::RtlGetVersionFn>(
          GetProcAddress(ntdll, "RtlGetVersion"));
  if (rtl_get_version == nullptr) return false;

  installer_detail::RtlOsVersionInfoW ver{};
  ver.dwOSVersionInfoSize = sizeof(ver);
  if (rtl_get_version(&ver) != 0) return false;
  return IsWindowsVersionEligibleForVda(ver.dwMajorVersion, ver.dwMinorVersion,
                                        ver.dwBuildNumber,
                                        /*is_64bit_process=*/true,
                                        /*is_64bit_os=*/true);
#endif
}

// Locates the 4-piece CrossDeckVda package next to the executable.
inline CrossDeckVdaPackage LocateCrossDeckVdaPackage() {
  CrossDeckVdaPackage pkg;
  const std::filesystem::path base = installer_detail::CurrentExeDirectory();
  if (base.empty()) return pkg;
  const std::filesystem::path dir = base / kCrossDeckVdaDirectoryName;
  std::error_code ec;
  const std::filesystem::path dll = dir / kCrossDeckVdaDllName;
  const std::filesystem::path inf = dir / kCrossDeckVdaInfName;
  const std::filesystem::path cat = dir / kCrossDeckVdaCatName;
  const std::filesystem::path cer = dir / kCrossDeckVdaCerName;
  if (std::filesystem::is_regular_file(dll, ec) &&
      std::filesystem::is_regular_file(inf, ec) &&
      std::filesystem::is_regular_file(cat, ec) &&
      std::filesystem::is_regular_file(cer, ec)) {
    pkg.directory = dir;
    pkg.dll = dll;
    pkg.inf = inf;
    pkg.cat = cat;
    pkg.cer = cer;
  }
  return pkg;
}

inline bool IsCrossDeckVdaDriverInstalled() {
  installer_detail::DynamicWin32Apis apis;
  apis.LoadCfgMgr32();
  bool exists = false;
  bool started = false;
  ULONG problem = 0u;
  uint64_t version = 0u;
  if (!installer_detail::QueryCrossDeckVdaDevnodeStatus(
          apis, &exists, &started, &problem, &version)) {
    return false;
  }
  return exists && started && problem == 0u;
}

// 7-step atomic native Win32 installation for CrossDeckVda (zero external tool
// dependencies). Rolls back newly created devnodes and newly added certificates
// if WDAC / Smart App Control / signing policy blocks driver start.
inline CrossDeckVdaInstallResult InstallCrossDeckVdaDriver(
    const CrossDeckVdaPackage& package) {
  CrossDeckVdaInstallResult result;
  if (!IsCurrentSystemEligibleForCrossDeckVda()) {
    result.status = CrossDeckVdaInstallStatus::kUnsupportedOsOrArch;
    result.should_fallback_to_usbmmidd = true;
    result.error = "vda_unsupported_os_or_arch";
    return result;
  }
  if (!package.Available()) {
    result.status = CrossDeckVdaInstallStatus::kPackageMissing;
    result.should_fallback_to_usbmmidd = true;
    result.error = "vda_package_missing";
    return result;
  }
  if (!installer_detail::IsAdminOrSystemProcess()) {
    result.status = CrossDeckVdaInstallStatus::kElevationRequired;
    result.win32_error = ERROR_ELEVATION_REQUIRED;
    result.error = "vda_elevation_required";
    return result;
  }

  installer_detail::ScopedSetupMutex setup_lock;
  if (!setup_lock.Acquire(60000u)) {
    result.status = CrossDeckVdaInstallStatus::kFailed;
    result.win32_error = ERROR_BUSY;
    result.should_fallback_to_usbmmidd = true;
    result.error = "vda_setup_mutex_busy";
    return result;
  }

  installer_detail::DynamicWin32Apis apis;
  if (!apis.LoadCrypt32() || !apis.LoadNewdev() || !apis.LoadCfgMgr32()) {
    result.status = CrossDeckVdaInstallStatus::kFailed;
    result.win32_error = GetLastError();
    result.should_fallback_to_usbmmidd = true;
    result.error = "vda_system_dll_load_failed";
    return result;
  }

  // Step 1: Anti-tampering SHA-1 verification of disk CrossDeckVda.cer against
  // the compile-time pinned certificate thumbprint.
  std::vector<BYTE> cer_bytes;
  if (!installer_detail::ReadFileBytes(package.cer, &cer_bytes)) {
    result.status = CrossDeckVdaInstallStatus::kFailed;
    result.should_fallback_to_usbmmidd = true;
    result.error = "vda_cert_read_failed";
    return result;
  }
  PCCERT_CONTEXT cert_ctx = apis.cert_create_context(
      X509_ASN_ENCODING | PKCS_7_ASN_ENCODING, cer_bytes.data(),
      static_cast<DWORD>(cer_bytes.size()));
  if (cert_ctx == nullptr) {
    result.status = CrossDeckVdaInstallStatus::kCertTampered;
    result.win32_error = GetLastError();
    result.error = "vda_cert_invalid_format";
    return result;
  }
  BYTE sha1_hash[20] = {};
  DWORD sha1_len = sizeof(sha1_hash);
  const BOOL got_hash = apis.cert_get_property(
      cert_ctx, CERT_SHA1_HASH_PROP_ID, sha1_hash, &sha1_len);
  apis.cert_free_context(cert_ctx);
  if (!got_hash || !VerifyCertSha1Thumbprint(sha1_hash, sha1_len)) {
    LOG_ERROR(
        "CrossDeckVda: certificate SHA-1 mismatch (got={}, expected={}); "
        "refusing to trust certificate",
        FormatSha1HexUpper(sha1_hash, sha1_len), kCrossDeckVdaCertThumbprintHex);
    result.status = CrossDeckVdaInstallStatus::kCertTampered;
    result.win32_error = ERROR_INVALID_DATA;
    result.error = "vda_cert_thumbprint_mismatch";
    return result;
  }

  // Step 2: Idempotent fast path (zero flicker, zero reboot on upgrades when an
  // equal or newer healthy CrossDeckVda driver is already active).
  uint64_t bundled_version = 0u;
  const std::string inf_text = installer_detail::ReadSmallTextFile(package.inf);
  ParseInfDriverVersionString(inf_text, &bundled_version);
  {
    bool exists = false;
    bool started = false;
    ULONG problem = 0u;
    uint64_t installed_version = 0u;
    if (installer_detail::QueryCrossDeckVdaDevnodeStatus(
            apis, &exists, &started, &problem, &installed_version) &&
        exists && started && problem == 0u &&
        (bundled_version == 0u || installed_version >= bundled_version) &&
        ProbeCrossDeckVdaInterface()) {
      installer_detail::WriteRegDword64(kCrossDeckVdaInstalledValue, 1u);
      installer_detail::WriteRegString64(kCrossDeckVdaCertThumbprintValue,
                                         kCrossDeckVdaCertThumbprintWide);
      LOG_INFO("CrossDeckVda: driver already running and up to date (fast path)");
      result.status = CrossDeckVdaInstallStatus::kSuccess;
      return result;
    }
  }

  // Step 3: Trust the verified certificate in LocalMachine\Root and
  // LocalMachine\TrustedPublisher (tracking what was added this run for rollback).
  bool added_root = false;
  bool added_publisher = false;
  DWORD cert_err = ERROR_SUCCESS;
  auto rollback_certs = [&]() {
    if (added_publisher) {
      installer_detail::DeleteCertificateBySha1(apis, L"TrustedPublisher",
                                                kCrossDeckVdaCertSha1Bytes);
    }
    if (added_root) {
      installer_detail::DeleteCertificateBySha1(apis, L"Root",
                                                kCrossDeckVdaCertSha1Bytes);
    }
    DWORD installed_marker = 0u;
    if ((added_root || added_publisher) &&
        !installer_detail::ReadRegDword64(kCrossDeckVdaInstalledValue,
                                          &installed_marker)) {
      installer_detail::DeleteRegValue64(kCrossDeckVdaCertThumbprintValue);
    }
  };

  auto rollback_staged_infs = [&]() {
    const auto staged_oems = installer_detail::FindCrossDeckVdaOemInfs({});
    for (const auto& oem_name : staged_oems) {
      SetupUninstallOEMInfW(oem_name.c_str(), SUOI_FORCEDELETE, nullptr);
    }
  };

  if (!installer_detail::EnsureCertificateInStore(
          apis, L"Root", cer_bytes, kCrossDeckVdaCertSha1Bytes, &added_root,
          &cert_err) ||
      !installer_detail::EnsureCertificateInStore(
          apis, L"TrustedPublisher", cer_bytes, kCrossDeckVdaCertSha1Bytes,
          &added_publisher, &cert_err)) {
    rollback_certs();
    result.status = IsPolicyBlockedInstallError(cert_err)
                        ? CrossDeckVdaInstallStatus::kBlockedByPolicy
                        : CrossDeckVdaInstallStatus::kFailed;
    result.win32_error = cert_err;
    result.should_fallback_to_usbmmidd = true;
    result.error = "vda_cert_import_failed:" + std::to_string(cert_err);
    return result;
  }
  installer_detail::WriteRegString64(kCrossDeckVdaCertThumbprintValue,
                                     kCrossDeckVdaCertThumbprintWide);

  // Step 4: Stage driver package into the Driver Store via DiInstallDriverW.
  BOOL need_reboot_stage = FALSE;
  const std::wstring inf_path = package.inf.wstring();
  if (!apis.di_install_driver(nullptr, inf_path.c_str(),
                              installer_detail::kDiirFlagForceInf,
                              &need_reboot_stage)) {
    const DWORD stage_err = GetLastError();
    rollback_certs();
    const bool policy_blocked = IsPolicyBlockedInstallError(stage_err);
    result.status = policy_blocked ? CrossDeckVdaInstallStatus::kBlockedByPolicy
                                   : CrossDeckVdaInstallStatus::kFailed;
    result.win32_error = stage_err;
    result.should_fallback_to_usbmmidd = true;
    result.error =
        (policy_blocked ? "vda_blocked_by_policy:" : "vda_di_install_failed:") +
        std::to_string(stage_err);
    LOG_WARN("CrossDeckVda: DiInstallDriverW failed, err={} policy_blocked={}",
             stage_err, policy_blocked);
    return result;
  }

  // Step 5: Reuse a single PRESENT Root\CrossDeck\VDA devnode (removing all
  // non-present phantom/ghost devnodes and duplicate present nodes) or register
  // one fresh with double-NUL SPDRP_HARDWAREID.
  bool created_devnode = false;
  {
    GUID class_guid = kCrossDeckVdaClassGuid;
    HDEVINFO existing_set = SetupDiGetClassDevsW(&class_guid, nullptr, nullptr, 0);
    int kept = 0;
    if (existing_set != INVALID_HANDLE_VALUE) {
      SP_DEVINFO_DATA dev{};
      dev.cbSize = sizeof(dev);
      for (DWORD idx = 0; SetupDiEnumDeviceInfo(existing_set, idx, &dev); ++idx) {
        if (!installer_detail::DeviceHasCrossDeckVdaHardwareId(existing_set,
                                                               &dev)) {
          continue;
        }
        ULONG dev_status = 0u;
        ULONG dev_problem = 0u;
        const bool is_present =
            apis.cm_get_devnode_status != nullptr &&
            apis.cm_get_devnode_status(&dev_status, &dev_problem, dev.DevInst,
                                       0) == installer_detail::kCrSuccess;
        if (is_present && kept == 0) {
          ++kept;
        } else {
          BOOL ignored_reboot = FALSE;
          bool removed = false;
          if (apis.di_uninstall_device != nullptr) {
            removed = apis.di_uninstall_device(nullptr, existing_set, &dev, 0,
                                               &ignored_reboot) != FALSE;
          }
          if (!removed) {
            SetupDiCallClassInstaller(DIF_REMOVE, existing_set, &dev);
          }
        }
      }
      SetupDiDestroyDeviceInfoList(existing_set);
    }

    if (kept == 0) {
      HDEVINFO create_set = SetupDiCreateDeviceInfoList(&class_guid, nullptr);
      if (create_set == INVALID_HANDLE_VALUE) {
        const DWORD err = GetLastError();
        rollback_staged_infs();
        rollback_certs();
        result.status = CrossDeckVdaInstallStatus::kFailed;
        result.win32_error = static_cast<uint32_t>(err);
        result.should_fallback_to_usbmmidd = true;
        result.error = "vda_create_devinfo_list_failed:" + std::to_string(err);
        return result;
      }
      SP_DEVINFO_DATA dev{};
      dev.cbSize = sizeof(dev);
      bool dev_ok =
          SetupDiCreateDeviceInfoW(create_set, L"Display", &class_guid,
                                   kCrossDeckVdaAdapterDescription, nullptr,
                                   DICD_GENERATE_ID, &dev) != FALSE;
      if (dev_ok) {
        // REG_MULTI_SZ requires double-NUL termination: (wcslen + 2) * sizeof(wchar_t).
        const size_t hwid_len = std::wcslen(kCrossDeckVdaHardwareId);
        std::vector<wchar_t> multi_sz(hwid_len + 2u, L'\0');
        std::memcpy(multi_sz.data(), kCrossDeckVdaHardwareId,
                    hwid_len * sizeof(wchar_t));
        dev_ok = SetupDiSetDeviceRegistryPropertyW(
                     create_set, &dev, SPDRP_HARDWAREID,
                     reinterpret_cast<const BYTE*>(multi_sz.data()),
                     static_cast<DWORD>(multi_sz.size() * sizeof(wchar_t))) !=
                 FALSE;
      }
      if (dev_ok) {
        dev_ok = SetupDiCallClassInstaller(DIF_REGISTERDEVICE, create_set,
                                           &dev) != FALSE;
      }
      const DWORD reg_err = dev_ok ? ERROR_SUCCESS : GetLastError();
      SetupDiDestroyDeviceInfoList(create_set);
      if (!dev_ok) {
        rollback_staged_infs();
        rollback_certs();
        result.status = CrossDeckVdaInstallStatus::kFailed;
        result.win32_error = static_cast<uint32_t>(reg_err);
        result.should_fallback_to_usbmmidd = true;
        result.error = "vda_register_devnode_failed:" + std::to_string(reg_err);
        return result;
      }
      created_devnode = true;
    }
  }

  auto rollback_all = [&](bool force_remove_devnodes) {
    if (created_devnode || force_remove_devnodes) {
      installer_detail::RemoveAllCrossDeckVdaDevnodes(apis);
    }
    rollback_staged_infs();
    rollback_certs();
  };

  // Step 6: Bind the staged driver to Root\CrossDeck\VDA and verify device start
  // + IOCTL protocol handshake within 5 seconds.
  BOOL need_reboot_bind = FALSE;
  if (!apis.update_driver_pnp(nullptr, kCrossDeckVdaHardwareId,
                              inf_path.c_str(),
                              installer_detail::kInstallFlagForce,
                              &need_reboot_bind)) {
    const DWORD bind_err = GetLastError();
    const bool policy_blocked = IsPolicyBlockedInstallError(bind_err);
    rollback_all(policy_blocked);
    result.status = policy_blocked ? CrossDeckVdaInstallStatus::kBlockedByPolicy
                                   : CrossDeckVdaInstallStatus::kFailed;
    result.win32_error = static_cast<uint32_t>(bind_err);
    result.should_fallback_to_usbmmidd = true;
    result.error = (policy_blocked ? "vda_blocked_by_policy:"
                                   : "vda_update_driver_failed:") +
                   std::to_string(bind_err);
    LOG_WARN("CrossDeckVda: UpdateDriverForPlugAndPlayDevicesW failed, err={}",
             bind_err);
    return result;
  }

  const ULONGLONG deadline = GetTickCount64() + 5000u;
  bool healthy = false;
  ULONG last_problem = 0u;
  bool policy_problem_seen = false;
  while (true) {
    bool exists = false;
    bool started = false;
    ULONG problem = 0u;
    installer_detail::QueryCrossDeckVdaDevnodeStatus(apis, &exists, &started,
                                                     &problem, nullptr);
    last_problem = problem;
    if (exists && problem != 0u && IsPolicyBlockedProblemCode(problem)) {
      policy_problem_seen = true;
      break;
    }
    if (exists && started && problem == 0u && ProbeCrossDeckVdaInterface()) {
      healthy = true;
      break;
    }
    if (GetTickCount64() >= deadline) break;
    Sleep(150u);
  }

  if (policy_problem_seen) {
    LOG_WARN("CrossDeckVda: driver blocked/failed at start (CM_PROB={}); "
             "rolling back and falling back",
             last_problem);
    rollback_all(/*force_remove_devnodes=*/true);
    result.status = CrossDeckVdaInstallStatus::kBlockedByPolicy;
    result.win32_error = static_cast<uint32_t>(last_problem);
    result.should_fallback_to_usbmmidd = true;
    result.error =
        "vda_blocked_by_policy_problem:" + std::to_string(last_problem);
    return result;
  }

  if (!healthy) {
    if (need_reboot_stage || need_reboot_bind) {
      // Step 7 (reboot-deferred ownership marker).
      installer_detail::WriteRegDword64(kCrossDeckVdaInstalledValue, 1u);
      installer_detail::WriteRegString64(kCrossDeckVdaCertThumbprintValue,
                                         kCrossDeckVdaCertThumbprintWide);
      const auto oems = installer_detail::FindCrossDeckVdaOemInfs({});
      if (!oems.empty()) {
        installer_detail::WriteRegString64(kCrossDeckVdaOemInfValue,
                                           oems.front());
      }
      result.status = CrossDeckVdaInstallStatus::kRebootRequired;
      result.win32_error = ERROR_SUCCESS_REBOOT_REQUIRED;
      result.error = "vda_driver_restart_required";
      return result;
    }
    LOG_WARN("CrossDeckVda: device did not reach healthy IOCTL state within 5s "
             "(problem={}); rolling back",
             last_problem);
    rollback_all(/*force_remove_devnodes=*/true);
    result.status = CrossDeckVdaInstallStatus::kFailed;
    result.win32_error =
        last_problem != 0u ? static_cast<uint32_t>(last_problem) : ERROR_TIMEOUT;
    result.should_fallback_to_usbmmidd = true;
    result.error =
        "vda_health_check_failed:" + std::to_string(result.win32_error);
    return result;
  }

  // Step 7: Record ownership and OEM INF name in 64-bit HKLM view.
  installer_detail::WriteRegDword64(kCrossDeckVdaInstalledValue, 1u);
  installer_detail::WriteRegString64(kCrossDeckVdaCertThumbprintValue,
                                     kCrossDeckVdaCertThumbprintWide);
  const auto oems = installer_detail::FindCrossDeckVdaOemInfs({});
  if (!oems.empty()) {
    installer_detail::WriteRegString64(kCrossDeckVdaOemInfValue, oems.front());
  }

  LOG_INFO("CrossDeckVda: driver installed and verified via IOCTL handshake");
  result.status = (need_reboot_stage || need_reboot_bind)
                      ? CrossDeckVdaInstallStatus::kRebootRequired
                      : CrossDeckVdaInstallStatus::kSuccess;
  result.win32_error = (result.status == CrossDeckVdaInstallStatus::kRebootRequired)
                           ? ERROR_SUCCESS_REBOOT_REQUIRED
                           : ERROR_SUCCESS;
  return result;
}

// Targeted uninstallation: removes all Root\CrossDeck\VDA devnodes (including
// non-present), cleans matching OEM INFs from the Driver Store, and removes
// ONLY the certificate matching our pinned SHA-1 thumbprint from
// LocalMachine\TrustedPublisher and LocalMachine\Root.
inline CrossDeckVdaUninstallResult UninstallCrossDeckVdaDriver() {
  CrossDeckVdaUninstallResult result;
  if (!installer_detail::IsAdminOrSystemProcess()) {
    result.win32_error = ERROR_ELEVATION_REQUIRED;
    result.error = "vda_elevation_required";
    return result;
  }

  installer_detail::ScopedSetupMutex setup_lock;
  if (!setup_lock.Acquire(60000u)) {
    result.win32_error = ERROR_BUSY;
    result.error = "vda_setup_mutex_busy";
    return result;
  }

  DWORD marker = 0u;
  if (!installer_detail::ReadRegDword64(kCrossDeckVdaInstalledValue, &marker) ||
      (marker != 1u && marker != 2u)) {
    result.ok = true;
    return result;
  }
  installer_detail::WriteRegDword64(kCrossDeckVdaInstalledValue, 2u);

  installer_detail::DynamicWin32Apis apis;
  const bool crypt_ok = apis.LoadCrypt32();
  apis.LoadNewdev();
  apis.LoadCfgMgr32();

  // 1. Remove every present and non-present Root\CrossDeck\VDA devnode.
  bool devnode_reboot = false;
  const bool devnodes_removed =
      installer_detail::RemoveAllCrossDeckVdaDevnodes(apis, &devnode_reboot);

  // 2. Remove CrossDeckVda OEM INF packages from the Driver Store.
  const std::wstring recorded_oem =
      installer_detail::ReadRegString64(kCrossDeckVdaOemInfValue);
  const auto oem_infs = installer_detail::FindCrossDeckVdaOemInfs(recorded_oem);
  wchar_t win_dir[MAX_PATH] = {};
  const UINT win_len = GetWindowsDirectoryW(win_dir, MAX_PATH);
  const std::filesystem::path inf_dir =
      (win_len > 0u && win_len < MAX_PATH)
          ? (std::filesystem::path(win_dir) / L"INF")
          : std::filesystem::path{};

  bool inf_reboot = false;
  bool infs_removed = true;
  for (const auto& oem_name : oem_infs) {
    bool removed_inf = false;
    if (apis.di_uninstall_driver != nullptr && !inf_dir.empty()) {
      const std::wstring full_path = (inf_dir / oem_name).wstring();
      BOOL need_reboot = FALSE;
      if (apis.di_uninstall_driver(nullptr, full_path.c_str(), 0,
                                   &need_reboot)) {
        removed_inf = true;
        if (need_reboot) inf_reboot = true;
      }
    }
    if (!removed_inf) {
      if (SetupUninstallOEMInfW(oem_name.c_str(), SUOI_FORCEDELETE, nullptr)) {
        removed_inf = true;
      } else {
        const DWORD inf_err = GetLastError();
        if (inf_err == ERROR_FILE_NOT_FOUND || inf_err == ERROR_PATH_NOT_FOUND) {
          removed_inf = true;
        } else {
          infs_removed = false;
          LOG_WARN("CrossDeckVda: SetupUninstallOEMInfW failed for '{}', err={}",
                   installer_detail::NarrowWide(oem_name), inf_err);
        }
      }
    }
  }

  // 3. Remove ONLY certificates matching the exact pinned SHA-1 thumbprint.
  bool certs_removed = true;
  if (crypt_ok) {
    const std::wstring recorded_thumbprint =
        installer_detail::ReadRegString64(kCrossDeckVdaCertThumbprintValue);
    std::array<uint8_t, 20> target_sha1 = kCrossDeckVdaCertSha1Bytes;
    if (!recorded_thumbprint.empty()) {
      const std::string narrow_tp =
          installer_detail::NarrowWide(recorded_thumbprint);
      // Only honor a recorded thumbprint if it matches our pinned SHA-1.
      if (!VerifyCertSha1ThumbprintHex(narrow_tp)) {
        LOG_WARN("CrossDeckVda: ignoring unexpected registry thumbprint '{}'",
                 narrow_tp);
      }
    }
    DWORD cert_err = ERROR_SUCCESS;
    if (!installer_detail::DeleteCertificateBySha1(apis, L"TrustedPublisher",
                                                   target_sha1, &cert_err)) {
      LOG_WARN("CrossDeckVda: failed to delete TrustedPublisher cert, err={}",
               cert_err);
      certs_removed = false;
    }
    if (!installer_detail::DeleteCertificateBySha1(apis, L"Root", target_sha1,
                                                   &cert_err)) {
      LOG_WARN("CrossDeckVda: failed to delete Root cert, err={}", cert_err);
      certs_removed = false;
    }
  }

  result.reboot_required = devnode_reboot || inf_reboot;
  result.ok = devnodes_removed && infs_removed && certs_removed;
  if (result.ok && !result.reboot_required) {
    installer_detail::DeleteRegValue64(kCrossDeckVdaInstalledValue);
    installer_detail::DeleteRegValue64(kCrossDeckVdaOemInfValue);
    installer_detail::DeleteRegValue64(kCrossDeckVdaCertThumbprintValue);
  }
  result.win32_error =
      result.reboot_required ? ERROR_SUCCESS_REBOOT_REQUIRED : ERROR_SUCCESS;
  if (!result.ok) {
    result.error = "vda_uninstall_incomplete";
  }
  return result;
}

}  // namespace vda
}  // namespace crossdesk

#endif  // defined(_WIN32) && !defined(CROSSDESK_VDA_POLICY_ONLY)

#endif  // CROSSDESK_CROSSDECK_VDA_DRIVER_INSTALLER_H_
