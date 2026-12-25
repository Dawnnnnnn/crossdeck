/*
 * @Author: DI JUNKUN
 * @Date: 2026-12-24
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef CROSSDESK_CROSSDECK_VDA_DRIVER_INSTALLER_H_
#define CROSSDESK_CROSSDECK_VDA_DRIVER_INSTALLER_H_

#include <array>
#include <cctype>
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
#include <wincrypt.h>
#include <SetupAPI.h>
#include <Softpub.h>
#include <WinTrust.h>
#include <aclapi.h>
#include <mscat.h>
#include <sddl.h>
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
using CryptQueryObjectFn = BOOL(WINAPI*)(
    DWORD dwObjectType, const void* pvObject, DWORD dwExpectedContentTypeFlags,
    DWORD dwExpectedFormatTypeFlags, DWORD dwFlags,
    DWORD* pdwMsgAndCertEncodingType, DWORD* pdwContentType,
    DWORD* pdwFormatType, HCERTSTORE* phCertStore, HCRYPTMSG* phMsg,
    const void** ppvContext);
using CryptMsgGetParamFn = BOOL(WINAPI*)(HCRYPTMSG hCryptMsg,
                                         DWORD dwParamType, DWORD dwIndex,
                                         void* pvData, DWORD* pcbData);
using CryptMsgCloseFn = BOOL(WINAPI*)(HCRYPTMSG hCryptMsg);

using WinVerifyTrustFn = LONG(WINAPI*)(HWND hwnd, GUID* pgActionID,
                                       LPVOID pWVTData);
using CryptCATOpenFn = HANDLE(WINAPI*)(LPWSTR pwszFileName, DWORD fdwOpenFlags,
                                       HCRYPTPROV hProv, DWORD dwPublicVersion,
                                       DWORD dwEncodingType);
using CryptCATCloseFn = BOOL(WINAPI*)(HANDLE hCatalog);
using CryptCATGetMemberInfoFn = CRYPTCATMEMBER*(WINAPI*)(HANDLE hCatalog,
                                                         LPWSTR pwszReferenceTag);
using CryptCATAdminAcquireContextFn = BOOL(WINAPI*)(HCATADMIN* phCatAdmin,
                                                    const GUID* pgSubsystem,
                                                    DWORD dwFlags);
using CryptCATAdminAcquireContext2Fn = BOOL(WINAPI*)(
    HCATADMIN* phCatAdmin, const GUID* pgSubsystem, PCWSTR pwszHashAlgorithm,
    PCCERT_STRONG_SIGN_PARA pStrongHashPolicy, DWORD dwFlags);
using CryptCATAdminReleaseContextFn = BOOL(WINAPI*)(HCATADMIN hCatAdmin,
                                                    DWORD dwFlags);
using CryptCATAdminCalcHashFromFileHandleFn = BOOL(WINAPI*)(
    HANDLE hFile, DWORD* pcbHash, BYTE* pbHash, DWORD dwFlags);
using CryptCATAdminCalcHashFromFileHandle2Fn = BOOL(WINAPI*)(
    HCATADMIN hCatAdmin, HANDLE hFile, DWORD* pcbHash, BYTE* pbHash,
    DWORD dwFlags);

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
  HMODULE wintrust = nullptr;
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
  CryptQueryObjectFn crypt_query_object = nullptr;
  CryptMsgGetParamFn crypt_msg_get_param = nullptr;
  CryptMsgCloseFn crypt_msg_close = nullptr;

  WinVerifyTrustFn win_verify_trust = nullptr;
  CryptCATOpenFn crypt_cat_open = nullptr;
  CryptCATCloseFn crypt_cat_close = nullptr;
  CryptCATGetMemberInfoFn crypt_cat_get_member_info = nullptr;
  CryptCATAdminAcquireContextFn crypt_cat_admin_acquire = nullptr;
  CryptCATAdminAcquireContext2Fn crypt_cat_admin_acquire2 = nullptr;
  CryptCATAdminReleaseContextFn crypt_cat_admin_release = nullptr;
  CryptCATAdminCalcHashFromFileHandleFn crypt_cat_calc_hash = nullptr;
  CryptCATAdminCalcHashFromFileHandle2Fn crypt_cat_calc_hash2 = nullptr;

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
    crypt_query_object = reinterpret_cast<CryptQueryObjectFn>(
        GetProcAddress(crypt32, "CryptQueryObject"));
    crypt_msg_get_param = reinterpret_cast<CryptMsgGetParamFn>(
        GetProcAddress(crypt32, "CryptMsgGetParam"));
    crypt_msg_close = reinterpret_cast<CryptMsgCloseFn>(
        GetProcAddress(crypt32, "CryptMsgClose"));
    return cert_create_context != nullptr && cert_free_context != nullptr &&
           cert_get_property != nullptr && cert_open_store != nullptr &&
           cert_close_store != nullptr && cert_find_in_store != nullptr &&
           cert_add_encoded != nullptr && cert_delete_from_store != nullptr &&
           crypt_query_object != nullptr && crypt_msg_get_param != nullptr &&
           crypt_msg_close != nullptr;
  }

  bool LoadWintrust() {
    if (wintrust == nullptr) {
      wintrust = LoadLibraryExW(L"Wintrust.dll", nullptr,
                                LOAD_LIBRARY_SEARCH_SYSTEM32);
    }
    if (wintrust == nullptr) return false;
    win_verify_trust = reinterpret_cast<WinVerifyTrustFn>(
        GetProcAddress(wintrust, "WinVerifyTrust"));
    crypt_cat_open = reinterpret_cast<CryptCATOpenFn>(
        GetProcAddress(wintrust, "CryptCATOpen"));
    crypt_cat_close = reinterpret_cast<CryptCATCloseFn>(
        GetProcAddress(wintrust, "CryptCATClose"));
    crypt_cat_get_member_info = reinterpret_cast<CryptCATGetMemberInfoFn>(
        GetProcAddress(wintrust, "CryptCATGetMemberInfo"));
    crypt_cat_admin_acquire = reinterpret_cast<CryptCATAdminAcquireContextFn>(
        GetProcAddress(wintrust, "CryptCATAdminAcquireContext"));
    crypt_cat_admin_acquire2 = reinterpret_cast<CryptCATAdminAcquireContext2Fn>(
        GetProcAddress(wintrust, "CryptCATAdminAcquireContext2"));
    crypt_cat_admin_release = reinterpret_cast<CryptCATAdminReleaseContextFn>(
        GetProcAddress(wintrust, "CryptCATAdminReleaseContext"));
    crypt_cat_calc_hash =
        reinterpret_cast<CryptCATAdminCalcHashFromFileHandleFn>(
            GetProcAddress(wintrust, "CryptCATAdminCalcHashFromFileHandle"));
    crypt_cat_calc_hash2 =
        reinterpret_cast<CryptCATAdminCalcHashFromFileHandle2Fn>(
            GetProcAddress(wintrust, "CryptCATAdminCalcHashFromFileHandle2"));
    return win_verify_trust != nullptr && crypt_cat_open != nullptr &&
           crypt_cat_close != nullptr && crypt_cat_get_member_info != nullptr &&
           crypt_cat_admin_acquire != nullptr &&
           crypt_cat_admin_release != nullptr && crypt_cat_calc_hash != nullptr;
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
    if (wintrust != nullptr) FreeLibrary(wintrust);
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

inline bool IsAdminOrSystemSid(PSID sid) {
  return sid != nullptr &&
         (IsWellKnownSid(sid, WinLocalSystemSid) != FALSE ||
          IsWellKnownSid(sid, WinBuiltinAdministratorsSid) != FALSE);
}

inline bool VerifyKernelObjectOwnedByAdminOrSystem(HANDLE handle) {
  if (handle == nullptr || handle == INVALID_HANDLE_VALUE) return false;
  PSID owner_sid = nullptr;
  PSECURITY_DESCRIPTOR sd = nullptr;
  const DWORD rc = GetSecurityInfo(handle, SE_KERNEL_OBJECT,
                                   OWNER_SECURITY_INFORMATION, &owner_sid,
                                   nullptr, nullptr, nullptr, &sd);
  const bool ok = (rc == ERROR_SUCCESS) && IsAdminOrSystemSid(owner_sid);
  if (sd != nullptr) LocalFree(sd);
  return ok;
}

inline bool VerifyDirectoryHandleProtectedAdminOrSystem(HANDLE dir_handle) {
  if (dir_handle == nullptr || dir_handle == INVALID_HANDLE_VALUE) return false;
  BY_HANDLE_FILE_INFORMATION info{};
  if (!GetFileInformationByHandle(dir_handle, &info) ||
      (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0u ||
      (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0u) {
    return false;
  }
  PSID owner_sid = nullptr;
  PSECURITY_DESCRIPTOR sd = nullptr;
  const DWORD rc = GetSecurityInfo(
      dir_handle, SE_FILE_OBJECT,
      OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION, &owner_sid,
      nullptr, nullptr, nullptr, &sd);
  if (rc != ERROR_SUCCESS || sd == nullptr) {
    if (sd != nullptr) LocalFree(sd);
    return false;
  }
  SECURITY_DESCRIPTOR_CONTROL control = 0;
  DWORD revision = 0;
  const bool ok = IsAdminOrSystemSid(owner_sid) &&
                  GetSecurityDescriptorControl(sd, &control, &revision) != FALSE &&
                  (control & SE_DACL_PROTECTED) != 0u;
  LocalFree(sd);
  return ok;
}

inline bool VerifyPathNonReparse(const std::filesystem::path& path,
                                 bool expect_directory) {
  const DWORD flags =
      FILE_FLAG_OPEN_REPARSE_POINT |
      (expect_directory ? FILE_FLAG_BACKUP_SEMANTICS : 0u);
  HANDLE handle = CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES,
                              FILE_SHARE_READ | FILE_SHARE_WRITE |
                                  FILE_SHARE_DELETE,
                              nullptr, OPEN_EXISTING, flags, nullptr);
  if (handle == INVALID_HANDLE_VALUE) return false;
  BY_HANDLE_FILE_INFORMATION info{};
  const bool ok =
      GetFileInformationByHandle(handle, &info) != FALSE &&
      (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0u &&
      (((info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0u) ==
       expect_directory);
  CloseHandle(handle);
  return ok;
}

inline bool CopyNonReparseFileToPrivateStaging(
    const std::filesystem::path& source_path,
    const std::filesystem::path& dest_path,
    PSECURITY_DESCRIPTOR file_sd) {
  HANDLE src = CreateFileW(source_path.c_str(), GENERIC_READ, FILE_SHARE_READ,
                           nullptr, OPEN_EXISTING,
                           FILE_FLAG_OPEN_REPARSE_POINT |
                               FILE_FLAG_SEQUENTIAL_SCAN,
                           nullptr);
  if (src == INVALID_HANDLE_VALUE) return false;
  BY_HANDLE_FILE_INFORMATION info{};
  LARGE_INTEGER size{};
  const bool src_ok =
      GetFileInformationByHandle(src, &info) != FALSE &&
      (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0u &&
      (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0u &&
      GetFileSizeEx(src, &size) != FALSE && size.QuadPart > 0 &&
      size.QuadPart <= 32LL * 1024LL * 1024LL;
  if (!src_ok) {
    CloseHandle(src);
    return false;
  }

  SECURITY_ATTRIBUTES sa{sizeof(sa), file_sd, FALSE};
  HANDLE dst = CreateFileW(dest_path.c_str(), GENERIC_WRITE, 0, &sa, CREATE_NEW,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
  if (dst == INVALID_HANDLE_VALUE) {
    CloseHandle(src);
    return false;
  }

  std::vector<BYTE> buffer(64u * 1024u);
  bool ok = true;
  LONGLONG remaining = size.QuadPart;
  while (remaining > 0) {
    DWORD read_bytes = 0u;
    if (!ReadFile(src, buffer.data(), static_cast<DWORD>(buffer.size()),
                  &read_bytes, nullptr)) {
      ok = false;
      break;
    }
    if (read_bytes == 0u) {
      ok = false;
      break;
    }
    DWORD offset = 0u;
    while (offset < read_bytes) {
      DWORD written = 0u;
      if (!WriteFile(dst, buffer.data() + offset, read_bytes - offset, &written,
                     nullptr) ||
          written == 0u) {
        ok = false;
        break;
      }
      offset += written;
    }
    if (!ok) break;
    remaining -= static_cast<LONGLONG>(read_bytes);
  }
  if (ok) ok = (FlushFileBuffers(dst) != FALSE);
  CloseHandle(dst);
  CloseHandle(src);
  if (!ok) DeleteFileW(dest_path.c_str());
  return ok;
}

class ScopedPrivateVdaStageDir {
 public:
  ScopedPrivateVdaStageDir() = default;
  ScopedPrivateVdaStageDir(const ScopedPrivateVdaStageDir&) = delete;
  ScopedPrivateVdaStageDir& operator=(const ScopedPrivateVdaStageDir&) = delete;

  ~ScopedPrivateVdaStageDir() { Cleanup(); }

  bool StagePackage(const CrossDeckVdaPackage& source,
                    CrossDeckVdaPackage* staged_out, DWORD* err_out) {
    if (err_out != nullptr) *err_out = ERROR_SUCCESS;
    if (staged_out == nullptr) return false;
    *staged_out = {};

    // Reject reparse points on the source directory and every package file.
    if (!VerifyPathNonReparse(source.directory, true) ||
        !VerifyPathNonReparse(source.dll, false) ||
        !VerifyPathNonReparse(source.inf, false) ||
        !VerifyPathNonReparse(source.cat, false) ||
        !VerifyPathNonReparse(source.cer, false)) {
      if (err_out != nullptr) *err_out = ERROR_ACCESS_DENIED;
      return false;
    }

    wchar_t win_dir[MAX_PATH] = {};
    const UINT win_len = GetWindowsDirectoryW(win_dir, MAX_PATH);
    if (win_len == 0u || win_len >= MAX_PATH) {
      if (err_out != nullptr) *err_out = ERROR_PATH_NOT_FOUND;
      return false;
    }
    const std::filesystem::path base_root =
        std::filesystem::path(win_dir) / L"Temp";
    if (!VerifyPathNonReparse(base_root, true)) {
      if (err_out != nullptr) *err_out = ERROR_ACCESS_DENIED;
      return false;
    }

    // Exclusive SY/BA protected DACL for the private staging directory and files.
    constexpr wchar_t kStageDirSddl[] =
        L"D:P(A;OICI;GA;;;SY)(A;OICI;GA;;;BA)";
    constexpr wchar_t kStageFileSddl[] = L"D:P(A;;GA;;;SY)(A;;GA;;;BA)";
    PSECURITY_DESCRIPTOR dir_sd = nullptr;
    PSECURITY_DESCRIPTOR file_sd = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
            kStageDirSddl, SDDL_REVISION_1, &dir_sd, nullptr) ||
        !ConvertStringSecurityDescriptorToSecurityDescriptorW(
            kStageFileSddl, SDDL_REVISION_1, &file_sd, nullptr)) {
      const DWORD err = GetLastError();
      if (dir_sd != nullptr) LocalFree(dir_sd);
      if (file_sd != nullptr) LocalFree(file_sd);
      if (err_out != nullptr) *err_out = err;
      return false;
    }

    SECURITY_ATTRIBUTES dir_sa{sizeof(dir_sa), dir_sd, FALSE};
    bool created = false;
    for (unsigned attempt = 0u; attempt < 32u; ++attempt) {
      const std::wstring name =
          L"CrossDeckVdaStage-" + std::to_wstring(GetCurrentProcessId()) +
          L"-" + std::to_wstring(GetTickCount64()) + L"-" +
          std::to_wstring(attempt);
      const std::filesystem::path candidate = base_root / name;
      if (CreateDirectoryW(candidate.c_str(), &dir_sa)) {
        stage_dir_ = candidate;
        created = true;
        break;
      }
      if (GetLastError() != ERROR_ALREADY_EXISTS) break;
    }
    LocalFree(dir_sd);
    if (!created) {
      const DWORD err = GetLastError();
      LocalFree(file_sd);
      if (err_out != nullptr) *err_out = err;
      return false;
    }

    // Verify by handle that the created staging directory is non-reparse,
    // protected-DACL, and owned by SY or BA.
    HANDLE dir_handle = CreateFileW(
        stage_dir_.c_str(), READ_CONTROL | FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
        FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    const bool dir_verified =
        dir_handle != INVALID_HANDLE_VALUE &&
        VerifyDirectoryHandleProtectedAdminOrSystem(dir_handle);
    if (dir_handle != INVALID_HANDLE_VALUE) CloseHandle(dir_handle);
    if (!dir_verified) {
      LocalFree(file_sd);
      Cleanup();
      if (err_out != nullptr) *err_out = ERROR_ACCESS_DENIED;
      return false;
    }

    CrossDeckVdaPackage staged;
    staged.directory = stage_dir_;
    staged.cer = stage_dir_ / kCrossDeckVdaCerName;
    staged.inf = stage_dir_ / kCrossDeckVdaInfName;
    staged.cat = stage_dir_ / kCrossDeckVdaCatName;
    staged.dll = stage_dir_ / kCrossDeckVdaDllName;

    const bool copied =
        CopyNonReparseFileToPrivateStaging(source.cer, staged.cer, file_sd) &&
        CopyNonReparseFileToPrivateStaging(source.inf, staged.inf, file_sd) &&
        CopyNonReparseFileToPrivateStaging(source.cat, staged.cat, file_sd) &&
        CopyNonReparseFileToPrivateStaging(source.dll, staged.dll, file_sd);
    LocalFree(file_sd);
    if (!copied) {
      const DWORD err = GetLastError();
      Cleanup();
      if (err_out != nullptr) {
        *err_out = err != ERROR_SUCCESS ? err : ERROR_ACCESS_DENIED;
      }
      return false;
    }

    *staged_out = std::move(staged);
    return true;
  }

  void Cleanup() {
    if (stage_dir_.empty()) return;
    std::error_code ec;
    std::filesystem::remove_all(stage_dir_, ec);
    stage_dir_.clear();
  }

 private:
  std::filesystem::path stage_dir_;
};

inline bool VerifyAuthenticodeSignerThumbprint(
    const DynamicWin32Apis& apis, const std::filesystem::path& file_path) {
  HCERTSTORE cert_store = nullptr;
  HCRYPTMSG crypt_msg = nullptr;
  DWORD encoding_type = 0u;
  DWORD content_type = 0u;
  DWORD format_type = 0u;
  const std::wstring wide_path = file_path.wstring();
  if (!apis.crypt_query_object(
          CERT_QUERY_OBJECT_FILE, wide_path.c_str(),
          CERT_QUERY_CONTENT_FLAG_PKCS7_SIGNED |
              CERT_QUERY_CONTENT_FLAG_PKCS7_SIGNED_EMBED,
          CERT_QUERY_FORMAT_FLAG_BINARY, 0u, &encoding_type, &content_type,
          &format_type, &cert_store, &crypt_msg, nullptr) ||
      cert_store == nullptr || crypt_msg == nullptr) {
    if (crypt_msg != nullptr) apis.crypt_msg_close(crypt_msg);
    if (cert_store != nullptr) apis.cert_close_store(cert_store, 0u);
    return false;
  }

  bool verified = false;
  DWORD signer_size = 0u;
  if (apis.crypt_msg_get_param(crypt_msg, CMSG_SIGNER_INFO_PARAM, 0u, nullptr,
                               &signer_size) &&
      signer_size >= sizeof(CMSG_SIGNER_INFO) && signer_size <= 1024u * 1024u) {
    std::vector<BYTE> signer_buf(signer_size, 0u);
    if (apis.crypt_msg_get_param(crypt_msg, CMSG_SIGNER_INFO_PARAM, 0u,
                                 signer_buf.data(), &signer_size)) {
      CMSG_SIGNER_INFO* signer_info =
          reinterpret_cast<CMSG_SIGNER_INFO*>(signer_buf.data());
      CERT_INFO cert_info{};
      cert_info.Issuer = signer_info->Issuer;
      cert_info.SerialNumber = signer_info->SerialNumber;
      PCCERT_CONTEXT signer_cert = apis.cert_find_in_store(
          cert_store, X509_ASN_ENCODING | PKCS_7_ASN_ENCODING, 0u,
          CERT_FIND_SUBJECT_CERT, &cert_info, nullptr);
      if (signer_cert != nullptr) {
        BYTE sha1[20] = {};
        DWORD sha1_len = sizeof(sha1);
        if (apis.cert_get_property(signer_cert, CERT_SHA1_HASH_PROP_ID, sha1,
                                   &sha1_len) &&
            VerifyCertSha1Thumbprint(sha1, sha1_len)) {
          verified = true;
        }
        apis.cert_free_context(signer_cert);
      }
    }
  }

  apis.crypt_msg_close(crypt_msg);
  apis.cert_close_store(cert_store, 0u);
  return verified;
}

inline bool VerifyFileWinVerifyTrust(const DynamicWin32Apis& apis,
                                     const std::filesystem::path& file_path,
                                     LONG* trust_status_out) {
  if (trust_status_out != nullptr) *trust_status_out = TRUST_E_NOSIGNATURE;
  const std::wstring wide_path = file_path.wstring();
  WINTRUST_FILE_INFO file_info{};
  file_info.cbStruct = sizeof(file_info);
  file_info.pcwszFilePath = wide_path.c_str();

  WINTRUST_DATA wvt{};
  wvt.cbStruct = sizeof(wvt);
  wvt.dwUIChoice = WTD_UI_NONE;
  wvt.fdwRevocationChecks = WTD_REVOKE_NONE;
  wvt.dwUnionChoice = WTD_CHOICE_FILE;
  wvt.pFile = &file_info;
  wvt.dwStateAction = WTD_STATEACTION_VERIFY;
  wvt.dwProvFlags = WTD_REVOCATION_CHECK_NONE | WTD_CACHE_ONLY_URL_RETRIEVAL;

  GUID action = WINTRUST_ACTION_GENERIC_VERIFY_V2;
  const LONG status = apis.win_verify_trust(
      static_cast<HWND>(INVALID_HANDLE_VALUE), &action, &wvt);
  wvt.dwStateAction = WTD_STATEACTION_CLOSE;
  apis.win_verify_trust(static_cast<HWND>(INVALID_HANDLE_VALUE), &action, &wvt);
  if (trust_status_out != nullptr) *trust_status_out = status;
  return status == ERROR_SUCCESS;
}

inline std::wstring BytesToUpperHexWide(const BYTE* bytes, DWORD len) {
  static constexpr wchar_t kHex[] = L"0123456789ABCDEF";
  std::wstring out;
  out.reserve(static_cast<size_t>(len) * 2u);
  for (DWORD i = 0u; i < len; ++i) {
    out.push_back(kHex[(bytes[i] >> 4u) & 0x0Fu]);
    out.push_back(kHex[bytes[i] & 0x0Fu]);
  }
  return out;
}

inline bool VerifyFileHashInCatalog(const DynamicWin32Apis& apis,
                                    const std::filesystem::path& cat_path,
                                    const std::filesystem::path& member_path) {
  HANDLE file = CreateFileW(member_path.c_str(), GENERIC_READ, FILE_SHARE_READ,
                            nullptr, OPEN_EXISTING,
                            FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
  if (file == INVALID_HANDLE_VALUE) return false;
  BY_HANDLE_FILE_INFORMATION info{};
  if (!GetFileInformationByHandle(file, &info) ||
      (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0u ||
      (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0u) {
    CloseHandle(file);
    return false;
  }

  std::wstring cat_wide = cat_path.wstring();
  HANDLE catalog = apis.crypt_cat_open(cat_wide.data(), CRYPTCAT_OPEN_EXISTING,
                                       0u, 0u, 0u);
  if (catalog == INVALID_HANDLE_VALUE || catalog == nullptr) {
    CloseHandle(file);
    return false;
  }

  auto check_hash_in_cat = [&](const std::vector<BYTE>& hash) -> bool {
    if (hash.empty()) return false;
    std::wstring tag =
        BytesToUpperHexWide(hash.data(), static_cast<DWORD>(hash.size()));
    return apis.crypt_cat_get_member_info(catalog, tag.data()) != nullptr;
  };

  bool matched = false;
  GUID subsystem = DRIVER_ACTION_VERIFY;

  // Try SHA-256 catalog hash first (modern Windows 10/11 Inf2Cat default).
  if (apis.crypt_cat_admin_acquire2 != nullptr &&
      apis.crypt_cat_calc_hash2 != nullptr) {
    HCATADMIN cat_admin = nullptr;
    if (apis.crypt_cat_admin_acquire2(&cat_admin, &subsystem, L"SHA256",
                                      nullptr, 0u) &&
        cat_admin != nullptr) {
      DWORD hash_len = 0u;
      apis.crypt_cat_calc_hash2(cat_admin, file, &hash_len, nullptr, 0u);
      if (hash_len > 0u && hash_len <= 128u) {
        std::vector<BYTE> hash(hash_len, 0u);
        if (apis.crypt_cat_calc_hash2(cat_admin, file, &hash_len, hash.data(),
                                      0u)) {
          hash.resize(hash_len);
          matched = check_hash_in_cat(hash);
        }
      }
      apis.crypt_cat_admin_release(cat_admin, 0u);
    }
  }

  // Fallback to SHA-1 catalog hash for legacy catalog digests.
  if (!matched) {
    HCATADMIN cat_admin = nullptr;
    if (apis.crypt_cat_admin_acquire(&cat_admin, &subsystem, 0u) &&
        cat_admin != nullptr) {
      DWORD hash_len = 0u;
      apis.crypt_cat_calc_hash(file, &hash_len, nullptr, 0u);
      if (hash_len > 0u && hash_len <= 128u) {
        std::vector<BYTE> hash(hash_len, 0u);
        if (apis.crypt_cat_calc_hash(file, &hash_len, hash.data(), 0u)) {
          hash.resize(hash_len);
          matched = check_hash_in_cat(hash);
        }
      }
      apis.crypt_cat_admin_release(cat_admin, 0u);
    }
  }

  apis.crypt_cat_close(catalog);
  CloseHandle(file);
  return matched;
}

struct ScopedSetupMutex {
  HANDLE handle = nullptr;
  bool locked = false;

  bool Acquire(DWORD timeout_ms = 60000u) {
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
            L"D:P(A;;GA;;;SY)(A;;GA;;;BA)", SDDL_REVISION_1, &sd, nullptr)) {
      return false;
    }
    SECURITY_ATTRIBUTES sa{sizeof(sa), sd, FALSE};
    handle = CreateMutexW(&sa, FALSE, kCrossDeckVdaSetupMutexName);
    LocalFree(sd);
    if (handle == nullptr) return false;
    if (!VerifyKernelObjectOwnedByAdminOrSystem(handle)) {
      CloseHandle(handle);
      handle = nullptr;
      return false;
    }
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
  if (!apis.LoadCrypt32() || !apis.LoadWintrust() || !apis.LoadNewdev() ||
      !apis.LoadCfgMgr32()) {
    result.status = CrossDeckVdaInstallStatus::kFailed;
    result.win32_error = GetLastError();
    result.should_fallback_to_usbmmidd = true;
    result.error = "vda_system_dll_load_failed";
    return result;
  }

  // Step 0: Reject reparse points and stage .cer/.inf/.cat/.dll into an
  // exclusive SY/BA private directory so non-privileged processes cannot swap
  // files between signature verification and DiInstallDriverW.
  installer_detail::ScopedPrivateVdaStageDir private_stage;
  CrossDeckVdaPackage staged_package;
  DWORD stage_copy_err = ERROR_SUCCESS;
  if (!private_stage.StagePackage(package, &staged_package, &stage_copy_err)) {
    LOG_ERROR("CrossDeckVda: failed to stage package securely, err={}",
              stage_copy_err);
    result.status = CrossDeckVdaInstallStatus::kCertTampered;
    result.win32_error = stage_copy_err;
    result.error = "vda_private_staging_failed";
    return result;
  }

  // Step 1: Anti-tampering SHA-1 verification of staged CrossDeckVda.cer and
  // signer-thumbprint binding on staged CrossDeckVda.cat and CrossDeckVda.dll.
  std::vector<BYTE> cer_bytes;
  if (!installer_detail::ReadFileBytes(staged_package.cer, &cer_bytes)) {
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
  if (!installer_detail::VerifyAuthenticodeSignerThumbprint(
          apis, staged_package.cat) ||
      !installer_detail::VerifyAuthenticodeSignerThumbprint(
          apis, staged_package.dll)) {
    LOG_ERROR("CrossDeckVda: staged .cat/.dll signer thumbprint does not match "
              "pinned certificate");
    result.status = CrossDeckVdaInstallStatus::kCertTampered;
    result.win32_error = ERROR_INVALID_DATA;
    result.error = "vda_signer_thumbprint_mismatch";
    return result;
  }

  // Step 2: Idempotent fast path (zero flicker, zero reboot on upgrades when an
  // equal or newer healthy CrossDeckVda driver is already active).
  uint64_t bundled_version = 0u;
  const std::string inf_text =
      installer_detail::ReadSmallTextFile(staged_package.inf);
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

  // Step 3.5: Cryptographically verify the staged .cat and .dll via
  // WinVerifyTrust and confirm that the staged .inf and .dll file hashes are
  // bound inside the verified catalog before calling DiInstallDriverW.
  LONG cat_trust_status = TRUST_E_NOSIGNATURE;
  LONG dll_trust_status = TRUST_E_NOSIGNATURE;
  const bool cat_trust_ok = installer_detail::VerifyFileWinVerifyTrust(
      apis, staged_package.cat, &cat_trust_status);
  const bool dll_trust_ok = installer_detail::VerifyFileWinVerifyTrust(
      apis, staged_package.dll, &dll_trust_status);
  const bool inf_bound_ok = installer_detail::VerifyFileHashInCatalog(
      apis, staged_package.cat, staged_package.inf);
  const bool dll_bound_ok = installer_detail::VerifyFileHashInCatalog(
      apis, staged_package.cat, staged_package.dll);
  if (!cat_trust_ok || !dll_trust_ok || !inf_bound_ok || !dll_bound_ok) {
    LOG_ERROR("CrossDeckVda: staged package signature/catalog verification "
              "failed (cat_wvt=0x{:08X}, dll_wvt=0x{:08X}, inf_cat={}, "
              "dll_cat={}); rolling back certificates",
              static_cast<uint32_t>(cat_trust_status),
              static_cast<uint32_t>(dll_trust_status), inf_bound_ok,
              dll_bound_ok);
    rollback_certs();
    result.status = CrossDeckVdaInstallStatus::kCertTampered;
    result.win32_error =
        !cat_trust_ok
            ? static_cast<uint32_t>(cat_trust_status)
            : (!dll_trust_ok ? static_cast<uint32_t>(dll_trust_status)
                             : ERROR_INVALID_DATA);
    result.error = "vda_package_signature_verification_failed";
    return result;
  }

  // Step 4: Stage verified driver package from the private SY/BA staging
  // directory into the Driver Store via DiInstallDriverW.
  BOOL need_reboot_stage = FALSE;
  const std::wstring inf_path = staged_package.inf.wstring();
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
