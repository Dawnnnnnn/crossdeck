#include "updater/update_platform.h"

#include "platform/windows/service/named_pipe_deadline.h"

#include <bounded_json.h>
#include <nlohmann/json.hpp>

#include <windows.h>
#include <shellapi.h>
#include <shlobj.h>
#include <sddl.h>
#include <aclapi.h>
#include <tlhelp32.h>
#include <wtsapi32.h>

#include <algorithm>
#include <chrono>
#include <cwctype>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <vector>

namespace crossdesk::updater {
namespace {
bool service_was_running = false;
constexpr std::uint64_t kMaxUpdaterLogBytes = 2ULL * 1024 * 1024;
std::mutex g_updater_log_mutex;
bool g_updater_log_enabled = false;
fs::path g_updater_log_path;

std::wstring Wide(const std::string& text) { return fs::u8path(text).wstring(); }

std::string WideToUtf8(std::wstring_view text) {
  if (text.empty()) return {};
  const int needed = WideCharToMultiByte(
      CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0,
      nullptr, nullptr);
  if (needed <= 0) return {};
  std::string out(static_cast<std::size_t>(needed), '\0');
  const int written = WideCharToMultiByte(
      CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(),
      needed, nullptr, nullptr);
  if (written <= 0) return {};
  out.resize(static_cast<std::size_t>(written));
  return out;
}

std::wstring Quote(const std::wstring& value) {
  std::wstring result = L"\"";
  unsigned slashes = 0;
  for (wchar_t c : value) {
    if (c == L'\\') { ++slashes; continue; }
    result.append(c == L'"' ? slashes * 2 + 1 : slashes, L'\\');
    slashes = 0;
    result += c;
  }
  result.append(slashes * 2, L'\\');
  return result + L"\"";
}

std::wstring Arguments(const std::vector<std::string>& args) {
  std::wstring result;
  for (const auto& argument : args) {
    if (!result.empty()) result += L' ';
    result += Quote(Wide(argument));
  }
  return result;
}

std::wstring Normalized(const fs::path& path) {
  std::error_code ec;
  const fs::path canonical = fs::weakly_canonical(path, ec);
  auto value = (ec ? path.lexically_normal() : canonical).wstring();
  std::transform(value.begin(), value.end(), value.begin(), towlower);
  return value;
}

std::wstring LockName(const fs::path& app) {
  return L"Global\\CrossDeckUpdate-" + Wide(Sha256(fs::path(Normalized(app)).u8string()));
}

std::wstring ShutdownEventName(const fs::path& app) {
  return L"Global\\CrossDeckUpdateShutdown-" +
         Wide(Sha256(fs::path(Normalized(app)).u8string()));
}

fs::path GetKnownFolderPath(REFKNOWNFOLDERID id) {
  PWSTR base = nullptr;
  if (FAILED(SHGetKnownFolderPath(id, 0, nullptr, &base)) || !base) return {};
  fs::path result(base);
  CoTaskMemFree(base);
  return result;
}

bool HasReparsePoint(const fs::path& path) {
  const DWORD attrs = GetFileAttributesW(path.c_str());
  return attrs != INVALID_FILE_ATTRIBUTES &&
         (attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
}

bool IsSafeExistingDirectory(const fs::path& path) {
  const DWORD attrs = GetFileAttributesW(path.c_str());
  return attrs != INVALID_FILE_ATTRIBUTES &&
         (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0 &&
         (attrs & FILE_ATTRIBUTE_REPARSE_POINT) == 0;
}

bool EnsureDirectoryChainNoReparse(const fs::path& base,
                                   const std::vector<const wchar_t*>& segments) {
  if (base.empty() || !IsSafeExistingDirectory(base)) return false;
  fs::path current = base;
  for (const wchar_t* segment : segments) {
    current /= segment;
    const DWORD attrs = GetFileAttributesW(current.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES) {
      if (!CreateDirectoryW(current.c_str(), nullptr) &&
          GetLastError() != ERROR_ALREADY_EXISTS) {
        return false;
      }
      if (!IsSafeExistingDirectory(current)) return false;
    } else if ((attrs & FILE_ATTRIBUTE_DIRECTORY) == 0 ||
               (attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
      return false;
    }
  }
  return true;
}

fs::path EnsureProtectedProgramDataRoot() {
  const fs::path program_data = GetKnownFolderPath(FOLDERID_ProgramData);
  if (program_data.empty() || !IsSafeExistingDirectory(program_data)) return {};
  const fs::path target_dir = program_data / L"CrossDeck";
  const DWORD attrs = GetFileAttributesW(target_dir.c_str());
  if (attrs == INVALID_FILE_ATTRIBUTES) {
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    constexpr wchar_t kProtectedDirSddl[] =
        L"O:BAG:BAD:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)";
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
            kProtectedDirSddl, SDDL_REVISION_1, &descriptor, nullptr)) {
      return {};
    }
    SECURITY_ATTRIBUTES sa{sizeof(sa), descriptor, FALSE};
    const BOOL created = CreateDirectoryW(target_dir.c_str(), &sa);
    const DWORD err = created ? ERROR_SUCCESS : GetLastError();
    LocalFree(descriptor);
    if (!created && err != ERROR_ALREADY_EXISTS) return {};
  }
  if (!IsSafeExistingDirectory(target_dir) || !OwnedJobDirectory(target_dir)) {
    return {};
  }
  return target_dir;
}

bool ProbeWritableRegularLogFile(const fs::path& path) {
  if (path.empty() || HasReparsePoint(path)) return false;
  HANDLE handle = CreateFileW(
      path.c_str(), FILE_APPEND_DATA | FILE_READ_ATTRIBUTES,
      FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS,
      FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
  if (handle == INVALID_HANDLE_VALUE) return false;
  BY_HANDLE_FILE_INFORMATION info{};
  const bool safe =
      GetFileInformationByHandle(handle, &info) != FALSE &&
      (info.dwFileAttributes &
       (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) == 0;
  CloseHandle(handle);
  return safe;
}

fs::path ResolveUpdaterLogPathLocked() {
  // Primary: same log directory as service/crossdesk.log under PathManager
  // (FOLDERID_LocalAppData / CrossDeck / logs / service), which is collected
  // automatically by diagnostic_export.cpp via host_components.
  const fs::path local_app_data = GetKnownFolderPath(FOLDERID_LocalAppData);
  if (!local_app_data.empty() &&
      EnsureDirectoryChainNoReparse(local_app_data,
                                    {L"CrossDeck", L"logs", L"service"})) {
    const fs::path primary =
        local_app_data / L"CrossDeck" / L"logs" / L"service" /
        L"crossdesk-updater.log";
    if (ProbeWritableRegularLogFile(primary)) return primary;
  }

  // Fallback: ProgramData\CrossDeck\logs\service\crossdesk-updater.log
  const fs::path program_data_root = EnsureProtectedProgramDataRoot();
  if (!program_data_root.empty() &&
      EnsureDirectoryChainNoReparse(program_data_root, {L"logs", L"service"})) {
    const fs::path fallback =
        program_data_root / L"logs" / L"service" / L"crossdesk-updater.log";
    if (ProbeWritableRegularLogFile(fallback)) return fallback;
  }
  return {};
}

void RotateUpdaterLogFiles(const fs::path& log_path) {
  const fs::path dir = log_path.parent_path();
  const fs::path oldest = dir / L"crossdesk-updater.3.log";
  if (!HasReparsePoint(oldest)) {
    DeleteFileW(oldest.c_str());
  }
  for (int index = 2; index >= 1; --index) {
    const fs::path src =
        dir / (L"crossdesk-updater." + std::to_wstring(index) + L".log");
    const fs::path dst =
        dir / (L"crossdesk-updater." + std::to_wstring(index + 1) + L".log");
    const DWORD src_attrs = GetFileAttributesW(src.c_str());
    if (src_attrs != INVALID_FILE_ATTRIBUTES &&
        (src_attrs & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) == 0 &&
        !HasReparsePoint(dst)) {
      MoveFileExW(src.c_str(), dst.c_str(), MOVEFILE_REPLACE_EXISTING);
    }
  }
  const fs::path first_rotated = dir / L"crossdesk-updater.1.log";
  if (!HasReparsePoint(log_path) && !HasReparsePoint(first_rotated)) {
    MoveFileExW(log_path.c_str(), first_rotated.c_str(),
                MOVEFILE_REPLACE_EXISTING);
  }
}

bool AppendUpdaterLogLineToFile(const fs::path& path, const std::string& line) {
  if (path.empty() || HasReparsePoint(path)) return false;
  auto open_safe = [&](HANDLE* out_handle) -> bool {
    *out_handle = CreateFileW(
        path.c_str(), FILE_APPEND_DATA | FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (*out_handle == INVALID_HANDLE_VALUE) return false;
    BY_HANDLE_FILE_INFORMATION info{};
    if (!GetFileInformationByHandle(*out_handle, &info) ||
        (info.dwFileAttributes &
         (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) != 0) {
      CloseHandle(*out_handle);
      *out_handle = INVALID_HANDLE_VALUE;
      return false;
    }
    return true;
  };

  HANDLE handle = INVALID_HANDLE_VALUE;
  if (!open_safe(&handle)) return false;
  LARGE_INTEGER file_size{};
  if (GetFileSizeEx(handle, &file_size) &&
      file_size.QuadPart >= static_cast<LONGLONG>(kMaxUpdaterLogBytes)) {
    CloseHandle(handle);
    handle = INVALID_HANDLE_VALUE;
    RotateUpdaterLogFiles(path);
    if (!open_safe(&handle)) return false;
  }

  bool ok = true;
  std::size_t offset = 0;
  while (offset < line.size()) {
    const std::size_t remaining = line.size() - offset;
    const DWORD chunk =
        remaining > 65536u ? 65536u : static_cast<DWORD>(remaining);
    DWORD written = 0;
    if (!WriteFile(handle, line.data() + offset, chunk, &written, nullptr) ||
        written == 0) {
      ok = false;
      break;
    }
    offset += written;
  }
  CloseHandle(handle);
  return ok;
}

bool QuerySessionLockStateDynamic(DWORD session_id, bool* locked_out) {
  if (!locked_out || session_id == 0xFFFFFFFF || session_id == 0) return false;
  *locked_out = false;

  HMODULE wts_mod = LoadLibraryExW(L"wtsapi32.dll", nullptr,
                                   LOAD_LIBRARY_SEARCH_SYSTEM32);
  if (!wts_mod) return false;

  using WtsQuerySessionInfoFn =
      BOOL(WINAPI*)(HANDLE, DWORD, WTS_INFO_CLASS, LPWSTR*, DWORD*);
  using WtsFreeMemoryFn = VOID(WINAPI*)(PVOID);

  const WtsQuerySessionInfoFn query_info =
      reinterpret_cast<WtsQuerySessionInfoFn>(
          GetProcAddress(wts_mod, "WTSQuerySessionInformationW"));
  const WtsFreeMemoryFn free_mem = reinterpret_cast<WtsFreeMemoryFn>(
      GetProcAddress(wts_mod, "WTSFreeMemory"));

  bool success = false;
  if (query_info && free_mem) {
    PWTSINFOEXW session_info = nullptr;
    DWORD bytes = 0;
    if (query_info(WTS_CURRENT_SERVER_HANDLE, session_id, WTSSessionInfoEx,
                   reinterpret_cast<LPWSTR*>(&session_info), &bytes) &&
        session_info) {
      if (bytes >= sizeof(WTSINFOEXW) && session_info->Level == 1) {
        const LONG flags = session_info->Data.WTSInfoExLevel1.SessionFlags;
        if (flags == WTS_SESSIONSTATE_LOCK) {
          *locked_out = true;
          success = true;
        } else if (flags == WTS_SESSIONSTATE_UNLOCK) {
          *locked_out = false;
          success = true;
        }
      }
      free_mem(session_info);
    }
  }
  FreeLibrary(wts_mod);
  return success;
}

bool IsProcessRunningAsLocalSystem(HANDLE process) {
  HANDLE token = nullptr;
  if (!OpenProcessToken(process, TOKEN_QUERY, &token) || !token) return false;
  DWORD bytes = 0;
  GetTokenInformation(token, TokenUser, nullptr, 0, &bytes);
  bool is_system = false;
  if (bytes > 0) {
    std::vector<unsigned char> buffer(bytes);
    if (GetTokenInformation(token, TokenUser, buffer.data(), bytes, &bytes)) {
      const auto* user = reinterpret_cast<const TOKEN_USER*>(buffer.data());
      if (user && user->User.Sid) {
        is_system = IsWellKnownSid(user->User.Sid, WinLocalSystemSid) != FALSE;
      }
    }
  }
  CloseHandle(token);
  return is_system;
}

struct MatchedProcessInfo {
  DWORD pid = 0;
  std::wstring normalized_path;
};

struct UnverifiableProcessInfo {
  DWORD pid = 0;
  DWORD win32_error = 0;
};

struct ProcessScanResult {
  std::vector<MatchedProcessInfo> exact_matches;
  std::vector<UnverifiableProcessInfo> unverifiable;
};

ProcessScanResult ScanMatchingApplicationProcesses(const fs::path& application,
                                                   const std::wstring& expected) {
  ProcessScanResult result;
  HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
  if (snapshot == INVALID_HANDLE_VALUE) {
    throw std::runtime_error("Cannot enumerate application processes");
  }
  const DWORD self_pid = GetCurrentProcessId();
  const std::wstring app_filename = application.filename().wstring();
  std::vector<wchar_t> image(32768);
  PROCESSENTRY32W entry{sizeof(entry)};
  if (Process32FirstW(snapshot, &entry)) {
    do {
      if (entry.th32ProcessID == 0 || entry.th32ProcessID == self_pid) continue;
      if (_wcsicmp(entry.szExeFile, app_filename.c_str()) != 0) continue;

      HANDLE process = OpenProcess(
          PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE,
          entry.th32ProcessID);
      if (!process) {
        const DWORD open_err = GetLastError();
        // Toolhelp can retain a zero-thread entry or a PID that already exited.
        if (open_err != ERROR_INVALID_PARAMETER && entry.cntThreads != 0) {
          result.unverifiable.push_back({entry.th32ProcessID, open_err});
        }
        continue;
      }

      if (WaitForSingleObject(process, 0) != WAIT_OBJECT_0) {
        DWORD size = static_cast<DWORD>(image.size());
        if (!QueryFullProcessImageNameW(process, 0, image.data(), &size)) {
          const DWORD query_err = GetLastError();
          if (WaitForSingleObject(process, 0) != WAIT_OBJECT_0) {
            result.unverifiable.push_back({entry.th32ProcessID, query_err});
          }
        } else {
          const std::wstring candidate =
              Normalized(fs::path(std::wstring(image.data(), size)));
          if (MatchesNormalizedWindowsExecutablePath(
                  candidate, expected,
                  static_cast<std::uint32_t>(entry.th32ProcessID),
                  static_cast<std::uint32_t>(self_pid))) {
            result.exact_matches.push_back({entry.th32ProcessID, candidate});
          }
        }
      }
      CloseHandle(process);
    } while (Process32NextW(snapshot, &entry));
  }
  CloseHandle(snapshot);
  return result;
}

void StopService() {
  SC_HANDLE manager = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
  if (!manager) throw std::runtime_error("Cannot query CrossDeck service");
  SC_HANDLE service = OpenServiceW(manager, L"CrossDeckService", SERVICE_STOP | SERVICE_QUERY_STATUS);
  const DWORD error = GetLastError();
  CloseServiceHandle(manager);
  if (!service) {
    if (error == ERROR_SERVICE_DOES_NOT_EXIST) return;
    throw std::runtime_error("Cannot open CrossDeck service");
  }
  SERVICE_STATUS_PROCESS status{};
  DWORD bytes = 0;
  if (!QueryServiceStatusEx(service, SC_STATUS_PROCESS_INFO,
      reinterpret_cast<BYTE*>(&status), sizeof(status), &bytes)) {
    CloseServiceHandle(service);
    throw std::runtime_error("Cannot query CrossDeck service state");
  }
  service_was_running = status.dwCurrentState == SERVICE_RUNNING ||
                        status.dwCurrentState == SERVICE_START_PENDING;
  SERVICE_STATUS ignored{};
  if (status.dwCurrentState != SERVICE_STOPPED && status.dwCurrentState != SERVICE_STOP_PENDING &&
      !ControlService(service, SERVICE_CONTROL_STOP, &ignored)) {
    CloseServiceHandle(service);
    throw std::runtime_error("Cannot stop CrossDeck service");
  }
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
  while (std::chrono::steady_clock::now() < deadline) {
    if (!QueryServiceStatusEx(service, SC_STATUS_PROCESS_INFO,
        reinterpret_cast<BYTE*>(&status), sizeof(status), &bytes)) break;
    if (status.dwCurrentState == SERVICE_STOPPED) {
      CloseServiceHandle(service);
      return;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
  }
  CloseServiceHandle(service);
  throw std::runtime_error("CrossDeck service did not stop");
}
}  // namespace

fs::path ExecutablePath() {
  wchar_t buffer[32768];
  const DWORD size = GetModuleFileNameW(nullptr, buffer, 32768);
  if (!size || size >= 32768) throw std::runtime_error("Cannot locate executable");
  return fs::path(std::wstring(buffer, size));
}

fs::path HelperPath(const fs::path& application) {
  return application.parent_path() / L"crossdeck_updater.exe";
}

bool SupportedInstallation(const fs::path& application) {
  // Only the installer owns this value. Portable/development directories cannot
  // become destinations for an elevated update.
  wchar_t directory[32768];
  DWORD bytes = sizeof(directory);
  if (RegGetValueW(HKEY_LOCAL_MACHINE,
      L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\CrossDeck",
      L"InstallLocation", RRF_RT_REG_SZ | RRF_SUBKEY_WOW6432KEY, nullptr,
      directory, &bytes) != ERROR_SUCCESS) return false;
  return Normalized(fs::path(directory) / L"CrossDeck.exe") == Normalized(application) &&
         fs::is_regular_file(HelperPath(application));
}

bool IsPrivileged() {
  SID_IDENTIFIER_AUTHORITY authority = SECURITY_NT_AUTHORITY;
  PSID admins = nullptr;
  BOOL member = FALSE;
  if (AllocateAndInitializeSid(&authority, 2, SECURITY_BUILTIN_DOMAIN_RID,
      DOMAIN_ALIAS_RID_ADMINS, 0, 0, 0, 0, 0, 0, &admins)) {
    CheckTokenMembership(nullptr, admins, &member);
    FreeSid(admins);
  }
  return member != FALSE;
}

fs::path PrivateDirectory() {
  PWSTR base = nullptr;
  if (FAILED(SHGetKnownFolderPath(IsPrivileged() ? FOLDERID_ProgramData : FOLDERID_LocalAppData,
      0, nullptr, &base))) throw std::runtime_error("Cannot locate update storage");
  const fs::path directory = fs::path(base) / (L"CrossDeck-update-" + Wide(RandomId()));
  CoTaskMemFree(base);
  std::wstring acl = IsPrivileged() ? L"O:BAG:BAD:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)"
                                    : L"D:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)";
  if (!IsPrivileged()) {
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token))
      throw std::runtime_error("Cannot read update owner");
    DWORD bytes = 0;
    GetTokenInformation(token, TokenUser, nullptr, 0, &bytes);
    std::vector<unsigned char> data(bytes);
    const BOOL ok = GetTokenInformation(token, TokenUser, data.data(), bytes, &bytes);
    CloseHandle(token);
    if (!ok) throw std::runtime_error("Cannot read update owner");
    PWSTR sid = nullptr;
    if (!ConvertSidToStringSidW(reinterpret_cast<TOKEN_USER*>(data.data())->User.Sid, &sid))
      throw std::runtime_error("Cannot format update owner");
    acl += L"(A;OICI;FA;;;" + std::wstring(sid) + L")";
    LocalFree(sid);
  }
  PSECURITY_DESCRIPTOR descriptor = nullptr;
  if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(acl.c_str(), SDDL_REVISION_1,
      &descriptor, nullptr)) throw std::runtime_error("Cannot protect update storage");
  SECURITY_ATTRIBUTES attributes{sizeof(attributes), descriptor, FALSE};
  const BOOL created = CreateDirectoryW(directory.c_str(), &attributes);
  LocalFree(descriptor);
  if (!created) throw std::runtime_error("Cannot create private update directory");
  return directory;
}

bool IsAdminOrSystemOwner(HANDLE handle, SE_OBJECT_TYPE type) {
  if (!handle || handle == INVALID_HANDLE_VALUE) return false;
  PSID owner = nullptr;
  PSECURITY_DESCRIPTOR descriptor = nullptr;
  const DWORD rc = GetSecurityInfo(handle, type, OWNER_SECURITY_INFORMATION,
                                   &owner, nullptr, nullptr, nullptr,
                                   &descriptor);
  const bool ok =
      rc == ERROR_SUCCESS && owner != nullptr &&
      (IsWellKnownSid(owner, WinBuiltinAdministratorsSid) != FALSE ||
       IsWellKnownSid(owner, WinLocalSystemSid) != FALSE);
  if (descriptor) LocalFree(descriptor);
  return ok;
}

bool OwnedJobDirectory(const fs::path& job) {
  if (!IsPrivileged()) return true;
  // Open the directory handle directly without following NTFS junctions or
  // symlinks, then verify reparse attributes, SE_DACL_PROTECTED, SY/BA owner,
  // and SY/BA-only ACEs on the verified handle (zero path-based TOCTOU).
  HANDLE dir = CreateFileW(
      job.c_str(), READ_CONTROL | FILE_READ_ATTRIBUTES,
      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
      OPEN_EXISTING,
      FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, nullptr);
  if (dir == INVALID_HANDLE_VALUE) return false;

  BY_HANDLE_FILE_INFORMATION file_info{};
  FILE_ATTRIBUTE_TAG_INFO tag_info{};
  const bool attrs_ok =
      GetFileInformationByHandle(dir, &file_info) != FALSE &&
      (file_info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0 &&
      (file_info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0 &&
      GetFileInformationByHandleEx(dir, FileAttributeTagInfo, &tag_info,
                                   sizeof(tag_info)) != FALSE &&
      (tag_info.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0 &&
      tag_info.ReparseTag == 0;
  if (!attrs_ok) {
    CloseHandle(dir);
    return false;
  }

  PSID owner = nullptr;
  PACL acl = nullptr;
  PSECURITY_DESCRIPTOR descriptor = nullptr;
  const DWORD sec_rc = GetSecurityInfo(
      dir, SE_FILE_OBJECT,
      OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION, &owner, nullptr,
      &acl, nullptr, &descriptor);
  CloseHandle(dir);
  if (sec_rc != ERROR_SUCCESS || descriptor == nullptr) {
    if (descriptor) LocalFree(descriptor);
    return false;
  }

  SECURITY_DESCRIPTOR_CONTROL control = 0;
  DWORD revision = 0;
  bool safe =
      GetSecurityDescriptorControl(descriptor, &control, &revision) != FALSE &&
      (control & SE_DACL_PROTECTED) != 0 && owner != nullptr &&
      (IsWellKnownSid(owner, WinBuiltinAdministratorsSid) != FALSE ||
       IsWellKnownSid(owner, WinLocalSystemSid) != FALSE) &&
      acl != nullptr;
  for (DWORD i = 0; safe && i < acl->AceCount; ++i) {
    void* raw = nullptr;
    if (!GetAce(acl, i, &raw)) {
      safe = false;
      break;
    }
    const auto ace = static_cast<ACCESS_ALLOWED_ACE*>(raw);
    if (ace->Header.AceType != ACCESS_ALLOWED_ACE_TYPE ||
        (!IsWellKnownSid(&ace->SidStart, WinBuiltinAdministratorsSid) &&
         !IsWellKnownSid(&ace->SidStart, WinLocalSystemSid))) {
      safe = false;
    }
  }
  LocalFree(descriptor);
  return safe;
}

void Launch(const fs::path& executable, const std::vector<std::string>& arguments) {
  auto command = Quote(executable.wstring()) + L" " + Arguments(arguments);
  STARTUPINFOW startup{sizeof(startup)};
  PROCESS_INFORMATION process{};
  const auto cwd = executable.parent_path();
  if (!CreateProcessW(executable.c_str(), command.data(), nullptr, nullptr, FALSE,
      CREATE_NO_WINDOW, nullptr, cwd.c_str(), &startup, &process))
    throw std::runtime_error("Cannot start update process");
  CloseHandle(process.hThread);
  CloseHandle(process.hProcess);
}

int Run(const fs::path& executable, const std::vector<std::string>& arguments, bool elevate) {
  const auto parameters = Arguments(arguments);
  const auto cwd = executable.parent_path();
  SHELLEXECUTEINFOW execution{sizeof(execution)};
  execution.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC | SEE_MASK_FLAG_NO_UI;
  execution.lpVerb = elevate ? L"runas" : L"open";
  execution.lpFile = executable.c_str();
  execution.lpParameters = parameters.c_str();
  execution.lpDirectory = cwd.c_str();
  execution.nShow = SW_HIDE;
  if (!ShellExecuteExW(&execution) || !execution.hProcess)
    throw std::runtime_error("Installation authorization was cancelled or could not start");
  WaitForSingleObject(execution.hProcess, INFINITE);
  DWORD code = 1;
  GetExitCodeProcess(execution.hProcess, &code);
  CloseHandle(execution.hProcess);
  return static_cast<int>(code);
}

int RunElevated(const fs::path& executable, const fs::path& job) {
  return Run(executable, {"--install", job.u8string()}, true);
}

void InitializeServiceUpdateLog() {
  std::lock_guard<std::mutex> lock(g_updater_log_mutex);
  g_updater_log_enabled = true;
  if (g_updater_log_path.empty()) {
    g_updater_log_path = ResolveUpdaterLogPathLocked();
  }
}

void LogServiceUpdateEvent(std::string_view level, std::string_view stage,
                           std::string_view message) noexcept {
  try {
    std::lock_guard<std::mutex> lock(g_updater_log_mutex);
    if (!g_updater_log_enabled) return;
    if (g_updater_log_path.empty()) {
      g_updater_log_path = ResolveUpdaterLogPathLocked();
    }
    if (g_updater_log_path.empty()) return;

    SYSTEMTIME st{};
    GetSystemTime(&st);
    const std::string line = FormatUpdaterUtcLogLine(
        st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond,
        st.wMilliseconds, static_cast<std::uint32_t>(GetCurrentProcessId()),
        level, stage, message);
    if (!AppendUpdaterLogLineToFile(g_updater_log_path, line)) {
      const fs::path retry_path = ResolveUpdaterLogPathLocked();
      if (!retry_path.empty() && retry_path != g_updater_log_path &&
          AppendUpdaterLogLineToFile(retry_path, line)) {
        g_updater_log_path = retry_path;
      }
    }
  } catch (...) {}
}

bool WriteLastServiceUpdateResult(const std::string& target_version,
                                  const std::string& stage,
                                  const std::string& error,
                                  int exit_code) noexcept {
  try {
    const fs::path target_dir = EnsureProtectedProgramDataRoot();
    if (target_dir.empty()) {
      LogServiceUpdateEvent(
          "WARN", "result-write",
          "Refused to write last_service_update_result.json: ProgramData\\CrossDeck unavailable or unsafe");
      return false;
    }

    const fs::path final_path = target_dir / L"last_service_update_result.json";
    const fs::path temp_path =
        target_dir / (L"last_service_update_result.json.tmp." +
                      std::to_wstring(GetCurrentProcessId()));
    if (HasReparsePoint(final_path) || HasReparsePoint(temp_path)) {
      LogServiceUpdateEvent(
          "WARN", "result-write",
          "Refused to write last_service_update_result.json: reparse point detected");
      return false;
    }

    PSECURITY_DESCRIPTOR file_sd = nullptr;
    constexpr wchar_t kProtectedFileSddl[] =
        L"O:BAG:BAD:P(A;;FA;;;SY)(A;;FA;;;BA)";
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
            kProtectedFileSddl, SDDL_REVISION_1, &file_sd, nullptr)) {
      LogServiceUpdateEvent(
          "WARN", "result-write",
          "Cannot build file security descriptor, win32_error=" +
              std::to_string(GetLastError()));
      return false;
    }
    SECURITY_ATTRIBUTES file_sa{sizeof(file_sa), file_sd, FALSE};

    SYSTEMTIME st{};
    GetSystemTime(&st);
    const std::string timestamp_utc = FormatUtcIso8601Timestamp(
        st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond,
        st.wMilliseconds);
    const nlohmann::json payload = {
        {"timestamp_utc", timestamp_utc},
        {"target_version", target_version},
        {"stage", stage},
        {"error", error},
        {"exit_code", exit_code},
    };
    const std::string serialized = payload.dump(2) + "\n";

    HANDLE handle = CreateFileW(
        temp_path.c_str(), GENERIC_WRITE, 0, &file_sa, CREATE_ALWAYS,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    const DWORD create_err =
        handle == INVALID_HANDLE_VALUE ? GetLastError() : ERROR_SUCCESS;
    LocalFree(file_sd);
    if (handle == INVALID_HANDLE_VALUE) {
      LogServiceUpdateEvent(
          "WARN", "result-write",
          "CreateFileW failed for temp result file, win32_error=" +
              std::to_string(create_err));
      return false;
    }

    BY_HANDLE_FILE_INFORMATION file_info{};
    if (!GetFileInformationByHandle(handle, &file_info) ||
        (file_info.dwFileAttributes &
         (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) != 0) {
      CloseHandle(handle);
      DeleteFileW(temp_path.c_str());
      LogServiceUpdateEvent("WARN", "result-write",
                            "Temp result file failed post-open reparse check");
      return false;
    }

    bool write_ok = true;
    std::size_t written_total = 0;
    while (written_total < serialized.size()) {
      const std::size_t remaining = serialized.size() - written_total;
      const DWORD chunk =
          remaining > 65536u ? 65536u : static_cast<DWORD>(remaining);
      DWORD written = 0;
      if (!WriteFile(handle, serialized.data() + written_total, chunk, &written,
                     nullptr) ||
          written == 0) {
        write_ok = false;
        break;
      }
      written_total += written;
    }
    if (write_ok) {
      FlushFileBuffers(handle);
    }
    CloseHandle(handle);
    if (!write_ok) {
      DeleteFileW(temp_path.c_str());
      LogServiceUpdateEvent("WARN", "result-write",
                            "WriteFile failed for temp result file");
      return false;
    }

    const DWORD final_attrs = GetFileAttributesW(final_path.c_str());
    if (final_attrs != INVALID_FILE_ATTRIBUTES &&
        ((final_attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0 ||
         (final_attrs & FILE_ATTRIBUTE_DIRECTORY) != 0)) {
      DeleteFileW(temp_path.c_str());
      LogServiceUpdateEvent(
          "WARN", "result-write",
          "Refused to replace unsafe target last_service_update_result.json");
      return false;
    }

    if (!MoveFileExW(temp_path.c_str(), final_path.c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
      const DWORD move_err = GetLastError();
      DeleteFileW(temp_path.c_str());
      LogServiceUpdateEvent(
          "WARN", "result-write",
          "MoveFileExW failed for last_service_update_result.json, win32_error=" +
              std::to_string(move_err));
      return false;
    }

    LogServiceUpdateEvent(
        "INFO", "result-write",
        "Persisted last_service_update_result.json (stage=" + stage +
            ", target_version=" + target_version +
            ", exit_code=" + std::to_string(exit_code) + ")");
    return true;
  } catch (...) {
    return false;
  }
}

UpdateShutdownSignal::UpdateShutdownSignal(const fs::path& application) {
  PSECURITY_DESCRIPTOR descriptor = nullptr;
  // SYSTEM and Builtin Administrators get full control (GA); Authenticated
  // Users get SYNCHRONIZE | READ_CONTROL (0x00120000) ONLY so non-privileged
  // GUI processes can poll the signal and verify SY/BA ownership, but can
  // never SetEvent/ResetEvent to trigger cross-session DoS.
  if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
          L"D:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;0x00120000;;;AU)", SDDL_REVISION_1,
          &descriptor, nullptr)) {
    LogServiceUpdateEvent(
        "WARN", "signal-shutdown",
        "Failed to build UpdateShutdownSignal SDDL, win32_error=" +
            std::to_string(GetLastError()));
    return;
  }
  SECURITY_ATTRIBUTES attributes{sizeof(SECURITY_ATTRIBUTES), descriptor, FALSE};
  const std::wstring name = ShutdownEventName(application);
  HANDLE event = CreateEventW(&attributes, TRUE, TRUE, name.c_str());
  const DWORD err = event ? ERROR_SUCCESS : GetLastError();
  LocalFree(descriptor);
  if (!event) {
    LogServiceUpdateEvent(
        "WARN", "signal-shutdown",
        "CreateEventW failed for UpdateShutdownSignal, win32_error=" +
            std::to_string(err));
    return;
  }
  if (IsPrivileged() && !IsAdminOrSystemOwner(event, SE_KERNEL_OBJECT)) {
    LogServiceUpdateEvent(
        "WARN", "signal-shutdown",
        "Refusing pre-existing UpdateShutdownSignal owned by non-privileged principal");
    CloseHandle(event);
    return;
  }
  SetEvent(event);
  handle_ = reinterpret_cast<std::intptr_t>(event);
}

UpdateShutdownSignal::~UpdateShutdownSignal() {
  if (handle_ != -1) {
    HANDLE event = reinterpret_cast<HANDLE>(handle_);
    ResetEvent(event);
    CloseHandle(event);
    handle_ = -1;
  }
}

bool IsUpdateShutdownSignaled(const fs::path& application) noexcept {
  if (application.empty()) return false;
  try {
    const std::wstring name = ShutdownEventName(application);
    HANDLE event = OpenEventW(SYNCHRONIZE | READ_CONTROL, FALSE, name.c_str());
    if (!event) return false;
    // Reject spoofed Global\ events pre-created by non-privileged users.
    const bool trusted_owner = IsAdminOrSystemOwner(event, SE_KERNEL_OBJECT);
    const bool signaled =
        trusted_owner && WaitForSingleObject(event, 0) == WAIT_OBJECT_0;
    CloseHandle(event);
    return signaled;
  } catch (...) {
    return false;
  }
}

bool HasUnlockedInteractiveApplication(const fs::path& application,
                                       std::uint32_t* console_session_id) {
  const DWORD active_session = WTSGetActiveConsoleSessionId();
  if (console_session_id) {
    *console_session_id = static_cast<std::uint32_t>(active_session);
  }
  if (active_session == 0xFFFFFFFF || active_session == 0) return false;

  bool locked = true;
  if (!QuerySessionLockStateDynamic(active_session, &locked) || locked) {
    return false;
  }

  const std::wstring expected = Normalized(application);
  const std::wstring app_filename = application.filename().wstring();
  const DWORD self_pid = GetCurrentProcessId();
  HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
  if (snapshot == INVALID_HANDLE_VALUE) return false;

  bool found = false;
  std::vector<wchar_t> image(32768);
  PROCESSENTRY32W entry{sizeof(entry)};
  if (Process32FirstW(snapshot, &entry)) {
    do {
      if (entry.th32ProcessID == 0 || entry.th32ProcessID == self_pid) continue;
      if (_wcsicmp(entry.szExeFile, app_filename.c_str()) != 0) continue;

      DWORD proc_session = 0xFFFFFFFF;
      if (!ProcessIdToSessionId(entry.th32ProcessID, &proc_session) ||
          proc_session != active_session) {
        continue;
      }

      HANDLE process = OpenProcess(
          PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE,
          entry.th32ProcessID);
      if (!process) continue;

      if (WaitForSingleObject(process, 0) != WAIT_OBJECT_0) {
        DWORD size = static_cast<DWORD>(image.size());
        if (QueryFullProcessImageNameW(process, 0, image.data(), &size)) {
          const std::wstring candidate =
              Normalized(fs::path(std::wstring(image.data(), size)));
          if (MatchesNormalizedWindowsExecutablePath(
                  candidate, expected,
                  static_cast<std::uint32_t>(entry.th32ProcessID),
                  static_cast<std::uint32_t>(self_pid)) &&
              !IsProcessRunningAsLocalSystem(process)) {
            found = true;
          }
        }
      }
      CloseHandle(process);
      if (found) break;
    } while (Process32NextW(snapshot, &entry));
  }
  CloseHandle(snapshot);
  return found;
}

bool IsTargetInteractiveSessionLocked(std::uint32_t preferred_session_id,
                                      std::uint32_t* resolved_session_id) {
  DWORD target_session = WTSGetActiveConsoleSessionId();
  if (target_session == 0xFFFFFFFF || target_session == 0) {
    if (preferred_session_id != 0 && preferred_session_id != 0xFFFFFFFFu) {
      target_session = static_cast<DWORD>(preferred_session_id);
    } else {
      if (resolved_session_id) *resolved_session_id = 0xFFFFFFFFu;
      return true;
    }
  }
  if (resolved_session_id) {
    *resolved_session_id = static_cast<std::uint32_t>(target_session);
  }
  bool locked = false;
  if (!QuerySessionLockStateDynamic(target_session, &locked)) {
    return false;
  }
  return locked;
}

void WaitForApplicationExit(const fs::path& application,
                            bool force_after_grace) {
  LogServiceUpdateEvent("INFO", "stop-service", "Stopping CrossDeckService");
  StopService();
  LogServiceUpdateEvent("INFO", "stop-service",
                        service_was_running
                            ? "CrossDeckService stopped (was_running=true)"
                            : "CrossDeckService stopped (was_running=false)");

  UpdateShutdownSignal shutdown_signal(application);
  LogServiceUpdateEvent(
      shutdown_signal.active() ? "INFO" : "WARN", "signal-shutdown",
      shutdown_signal.active()
          ? "Signaled install-phase shutdown event"
          : "Install-phase shutdown event could not be created");

  const std::wstring expected = Normalized(application);
  const auto grace_duration =
      force_after_grace ? std::chrono::seconds(15) : std::chrono::seconds(45);
  LogServiceUpdateEvent(
      "INFO", "graceful-wait",
      "Waiting for application exit: grace_seconds=" +
          std::to_string(grace_duration.count()) +
          ", force_after_grace=" + (force_after_grace ? "true" : "false") +
          ", expected=" + WideToUtf8(expected));

  const auto grace_deadline = std::chrono::steady_clock::now() + grace_duration;
  ProcessScanResult scan;
  do {
    scan = ScanMatchingApplicationProcesses(application, expected);
    if (scan.exact_matches.empty() && scan.unverifiable.empty()) {
      LogServiceUpdateEvent("INFO", "graceful-wait",
                            "All matching CrossDeck processes exited gracefully");
      return;
    }
    if (std::chrono::steady_clock::now() >= grace_deadline) break;
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
  } while (true);

  if (!force_after_grace) {
    LogServiceUpdateEvent(
        "ERROR", "graceful-wait",
        "Graceful wait timed out: exact_matches=" +
            std::to_string(scan.exact_matches.size()) +
            ", unverifiable=" + std::to_string(scan.unverifiable.size()));
    throw std::runtime_error(
        "CrossDeck is still running in this or another session");
  }

  // Service-update fallback: after 15s grace, force-terminate ONLY processes
  // whose normalized full image path strictly matches `expected`, re-verified
  // after opening PROCESS_TERMINATE (never by process name alone).
  if (!scan.exact_matches.empty()) {
    struct ScopedProcessHandle {
      DWORD pid = 0;
      std::wstring path;
      HANDLE handle = nullptr;
      ScopedProcessHandle(DWORD p, std::wstring img, HANDLE h)
          : pid(p), path(std::move(img)), handle(h) {}
      ~ScopedProcessHandle() {
        if (handle) CloseHandle(handle);
      }
      ScopedProcessHandle(const ScopedProcessHandle&) = delete;
      ScopedProcessHandle& operator=(const ScopedProcessHandle&) = delete;
      ScopedProcessHandle(ScopedProcessHandle&& other) noexcept
          : pid(other.pid), path(std::move(other.path)), handle(other.handle) {
        other.handle = nullptr;
      }
      ScopedProcessHandle& operator=(ScopedProcessHandle&& other) noexcept {
        if (this != &other) {
          if (handle) CloseHandle(handle);
          pid = other.pid;
          path = std::move(other.path);
          handle = other.handle;
          other.handle = nullptr;
        }
        return *this;
      }
    };

    std::vector<ScopedProcessHandle> terminating;
    std::vector<wchar_t> verify_image(32768);
    const DWORD self_pid = GetCurrentProcessId();
    for (const auto& match : scan.exact_matches) {
      if (match.pid == 0 || match.pid == self_pid) continue;
      HANDLE process = OpenProcess(
          PROCESS_TERMINATE | PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE,
          FALSE, match.pid);
      if (!process) {
        const DWORD err = GetLastError();
        if (err == ERROR_INVALID_PARAMETER) {
          LogServiceUpdateEvent("INFO", "force-terminate",
                                "Process exited before terminate: pid=" +
                                    std::to_string(match.pid));
          continue;
        }
        LogServiceUpdateEvent(
            "ERROR", "force-terminate",
            "OpenProcess(PROCESS_TERMINATE) failed: pid=" +
                std::to_string(match.pid) +
                ", path=" + WideToUtf8(match.normalized_path) +
                ", win32_error=" + std::to_string(err));
        continue;
      }
      if (WaitForSingleObject(process, 0) == WAIT_OBJECT_0) {
        CloseHandle(process);
        continue;
      }
      DWORD size = static_cast<DWORD>(verify_image.size());
      if (!QueryFullProcessImageNameW(process, 0, verify_image.data(), &size)) {
        const DWORD query_err = GetLastError();
        LogServiceUpdateEvent(
            "WARN", "force-terminate",
            "Skipping terminate because image re-verification failed: pid=" +
                std::to_string(match.pid) +
                ", win32_error=" + std::to_string(query_err));
        CloseHandle(process);
        continue;
      }
      const std::wstring verified_path =
          Normalized(fs::path(std::wstring(verify_image.data(), size)));
      if (!MatchesNormalizedWindowsExecutablePath(
              verified_path, expected, static_cast<std::uint32_t>(match.pid),
              static_cast<std::uint32_t>(self_pid))) {
        LogServiceUpdateEvent(
            "WARN", "force-terminate",
            "Skipping terminate due to normalized path mismatch: pid=" +
                std::to_string(match.pid) +
                ", verified_path=" + WideToUtf8(verified_path));
        CloseHandle(process);
        continue;
      }
      LogServiceUpdateEvent(
          "WARN", "force-terminate",
          "Terminating lingering CrossDeck process: pid=" +
              std::to_string(match.pid) +
              ", path=" + WideToUtf8(verified_path));
      if (!TerminateProcess(process, 1)) {
        const DWORD term_err = GetLastError();
        if (WaitForSingleObject(process, 0) != WAIT_OBJECT_0) {
          LogServiceUpdateEvent(
              "ERROR", "force-terminate",
              "TerminateProcess failed: pid=" + std::to_string(match.pid) +
                  ", path=" + WideToUtf8(verified_path) +
                  ", win32_error=" + std::to_string(term_err));
          CloseHandle(process);
          continue;
        }
      }
      terminating.emplace_back(match.pid, verified_path, process);
    }

    const auto wait_deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(10);
    for (const auto& item : terminating) {
      const auto now = std::chrono::steady_clock::now();
      DWORD remaining_ms = 0;
      if (now < wait_deadline) {
        const auto diff =
            std::chrono::duration_cast<std::chrono::milliseconds>(
                wait_deadline - now)
                .count();
        remaining_ms = diff > 0 ? static_cast<DWORD>(diff) : 0;
      }
      const DWORD wait_rc = WaitForSingleObject(item.handle, remaining_ms);
      if (wait_rc == WAIT_OBJECT_0) {
        LogServiceUpdateEvent("INFO", "force-terminate",
                              "Terminated process handle signaled: pid=" +
                                  std::to_string(item.pid));
      } else {
        LogServiceUpdateEvent(
            "ERROR", "force-terminate",
            "Timed out waiting for terminated process: pid=" +
                std::to_string(item.pid) + ", path=" + WideToUtf8(item.path) +
                ", wait_result=" + std::to_string(wait_rc));
      }
    }
  }

  // Re-confirm zero lingering processes from the same installation path before
  // starting NSIS, allowing a short kernel handle-teardown window.
  const auto verify_deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(2);
  ProcessScanResult remaining;
  do {
    remaining = ScanMatchingApplicationProcesses(application, expected);
    if (remaining.exact_matches.empty() && remaining.unverifiable.empty()) {
      LogServiceUpdateEvent(
          "INFO", "force-terminate",
          "Confirmed zero remaining matching CrossDeck processes");
      return;
    }
    if (std::chrono::steady_clock::now() >= verify_deadline) break;
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
  } while (true);

  std::string detail;
  for (const auto& m : remaining.exact_matches) {
    if (!detail.empty()) detail += "; ";
    detail += "pid=" + std::to_string(m.pid) +
              " path=" + WideToUtf8(m.normalized_path);
  }
  for (const auto& u : remaining.unverifiable) {
    if (!detail.empty()) detail += "; ";
    detail += "unverifiable_pid=" + std::to_string(u.pid) +
              " win32_error=" + std::to_string(u.win32_error);
  }
  LogServiceUpdateEvent("ERROR", "force-terminate",
                        "Unable to clear lingering processes: " + detail);
  throw std::runtime_error(
      "CrossDeck is still running after force-terminate (" + detail + ")");
}

void WaitForApplicationExit(const fs::path& application) {
  WaitForApplicationExit(application, false);
}

void InstallPackage(const fs::path& package, const fs::path& application) {
  // NSIS requires /D to be the final argument, without quotes around its value.
  std::wstring command = Quote(package.wstring()) + L" /S /CROSSDECK_UPDATE /D=" +
                         application.parent_path().wstring();
  LogServiceUpdateEvent(
      "INFO", "install-package",
      "Launching NSIS installer: package=" +
          WideToUtf8(package.filename().wstring()) +
          ", target_dir=" + WideToUtf8(application.parent_path().wstring()));
  STARTUPINFOW startup{sizeof(startup)};
  PROCESS_INFORMATION process{};
  const auto cwd = package.parent_path();
  if (!CreateProcessW(package.c_str(), command.data(), nullptr, nullptr, FALSE,
      CREATE_NO_WINDOW, nullptr, cwd.c_str(), &startup, &process)) {
    const DWORD err = GetLastError();
    LogServiceUpdateEvent(
        "ERROR", "install-package",
        "CreateProcessW failed for NSIS installer, win32_error=" +
            std::to_string(err));
    throw std::runtime_error("Cannot start CrossDeck installer");
  }
  WaitForSingleObject(process.hProcess, INFINITE);
  DWORD code = 1;
  GetExitCodeProcess(process.hProcess, &code);
  CloseHandle(process.hThread);
  CloseHandle(process.hProcess);
  LogServiceUpdateEvent(
      code == 0 ? "INFO" : "ERROR", "install-package",
      "NSIS installer completed: exit_code=" + std::to_string(code));
  if (code == FileInstallFailure::install_failed || code == FileInstallFailure::restore_failed)
    throw FileInstallFailure(static_cast<int>(code));
  if (code == ServiceUpgradeIncomplete::exit_code) throw ServiceUpgradeIncomplete(application);
  if (code != 0) throw std::runtime_error("CrossDeck installer failed: " + std::to_string(code));
}

void RestoreServices() {
  if (!service_was_running) {
    LogServiceUpdateEvent(
        "INFO", "restore-services",
        "Skipping service start (CrossDeckService was not running before update)");
    return;
  }
  SC_HANDLE manager = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
  if (!manager) {
    LogServiceUpdateEvent(
        "WARN", "restore-services",
        "OpenSCManagerW failed, win32_error=" + std::to_string(GetLastError()));
    return;
  }
  SC_HANDLE service = OpenServiceW(manager, L"CrossDeckService", SERVICE_START);
  if (service) {
    if (StartServiceW(service, 0, nullptr)) {
      LogServiceUpdateEvent("INFO", "restore-services",
                            "Started CrossDeckService");
    } else {
      const DWORD err = GetLastError();
      if (err == ERROR_SERVICE_ALREADY_RUNNING) {
        LogServiceUpdateEvent("INFO", "restore-services",
                              "CrossDeckService is already running");
      } else {
        LogServiceUpdateEvent(
            "WARN", "restore-services",
            "StartServiceW failed, win32_error=" + std::to_string(err));
      }
    }
    CloseServiceHandle(service);
  } else {
    LogServiceUpdateEvent(
        "WARN", "restore-services",
        "OpenServiceW(CrossDeckService) failed, win32_error=" +
            std::to_string(GetLastError()));
  }
  CloseServiceHandle(manager);
}

std::vector<std::string> RestartArguments() { return {}; }
void Restart(const fs::path& application, const std::vector<std::string>&) {
  Launch(application, {});
}

std::shared_ptr<void> PinHelper(const fs::path& helper) {
  HANDLE handle = CreateFileW(helper.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (handle == INVALID_HANDLE_VALUE) throw std::runtime_error("Cannot lock update helper");
  return {handle, [](void* value) { CloseHandle(value); }};
}

MaintenanceLock::MaintenanceLock(const fs::path& application) {
  PSECURITY_DESCRIPTOR descriptor = nullptr;
  if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
          L"D:P(A;;GA;;;SY)(A;;GA;;;BA)", SDDL_REVISION_1, &descriptor,
          nullptr)) {
    throw std::runtime_error("Cannot secure update maintenance lock");
  }
  SECURITY_ATTRIBUTES attributes{sizeof(SECURITY_ATTRIBUTES), descriptor,
                                 FALSE};
  HANDLE mutex = CreateMutexExW(&attributes, LockName(application).c_str(), 0,
                                SYNCHRONIZE | READ_CONTROL);
  const DWORD error = GetLastError();
  LocalFree(descriptor);
  if (!mutex || error == ERROR_ALREADY_EXISTS ||
      (IsPrivileged() && !IsAdminOrSystemOwner(mutex, SE_KERNEL_OBJECT))) {
    if (mutex) CloseHandle(mutex);
    throw std::runtime_error("An update is already running");
  }
  handle_ = reinterpret_cast<std::intptr_t>(mutex);
}
MaintenanceLock::~MaintenanceLock() {
  if (handle_ != -1) CloseHandle(reinterpret_cast<HANDLE>(handle_));
}
bool MaintenanceActive(const fs::path& application) {
  HANDLE mutex =
      OpenMutexW(SYNCHRONIZE | READ_CONTROL, FALSE, LockName(application).c_str());
  if (mutex) {
    const bool trusted = IsAdminOrSystemOwner(mutex, SE_KERNEL_OBJECT);
    CloseHandle(mutex);
    return trusted;
  }
  return GetLastError() == ERROR_ACCESS_DENIED;
}

namespace {

constexpr wchar_t kServicePipeName[] = L"\\\\.\\pipe\\CrossDeckService";

bool QueryServicePipeJson(const std::string& command, DWORD timeout_ms,
                          nlohmann::json* json_out, std::string* error_out) {
  std::vector<std::uint8_t> raw;
  std::string pipe_error;
  DWORD pipe_code = ERROR_SUCCESS;
  if (!crossdesk::QueryNamedPipeWithDeadline(kServicePipeName, command, timeout_ms,
                                             &raw, &pipe_error, &pipe_code)) {
    if (error_out) *error_out = pipe_error.empty() ? "pipe_unavailable" : pipe_error;
    return false;
  }
  const std::string text(raw.begin(), raw.end());
  if (text.empty() || text.size() > 65536 || !crossdesk::WithinJsonDepth(text)) {
    if (error_out) *error_out = "invalid_service_response";
    return false;
  }
  auto parsed = nlohmann::json::parse(text, nullptr, false);
  if (parsed.is_discarded() || !parsed.is_object()) {
    if (error_out) *error_out = "invalid_service_response";
    return false;
  }
  if (json_out) *json_out = std::move(parsed);
  return true;
}

bool ServiceConfigMatchesBinary(SC_HANDLE service, const fs::path& expected_service_exe) {
  alignas(QUERY_SERVICE_CONFIGW) BYTE buffer[8192]{};
  auto* config = reinterpret_cast<QUERY_SERVICE_CONFIGW*>(buffer);
  DWORD needed = 0;
  if (!QueryServiceConfigW(service, config, sizeof(buffer), &needed) ||
      !config->lpBinaryPathName) {
    return false;
  }
  const DWORD expanded_size =
      ExpandEnvironmentStringsW(config->lpBinaryPathName, nullptr, 0);
  if (expanded_size == 0) return false;
  std::vector<wchar_t> expanded(expanded_size);
  const DWORD expanded_len = ExpandEnvironmentStringsW(
      config->lpBinaryPathName, expanded.data(), expanded_size);
  if (expanded_len == 0 || expanded_len > expanded_size) return false;
  const std::wstring cmd(expanded.data());
  const auto first = cmd.find_first_not_of(L" \t");
  if (first == std::wstring::npos) return false;
  int argc = 0;
  LPWSTR* argv = CommandLineToArgvW(cmd.c_str() + first, &argc);
  if (!argv) return false;
  const bool valid =
      argc == 2 && std::wstring(argv[1]) == L"--service" &&
      Normalized(fs::path(argv[0])) == Normalized(expected_service_exe);
  LocalFree(argv);
  return valid;
}

}  // namespace

bool IsWindowsServiceUpdateAvailable(const fs::path& application) {
  try {
    if (!SupportedInstallation(application)) return false;
    const fs::path service_exe = application.parent_path() / L"crossdeck_service.exe";
    std::error_code ec;
    if (!fs::is_regular_file(service_exe, ec) || ec) return false;
    SC_HANDLE manager = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (!manager) return false;
    SC_HANDLE service = OpenServiceW(
        manager, L"CrossDeckService", SERVICE_QUERY_STATUS | SERVICE_QUERY_CONFIG);
    CloseServiceHandle(manager);
    if (!service) return false;
    SERVICE_STATUS_PROCESS status{};
    DWORD bytes = 0;
    const bool running =
        QueryServiceStatusEx(service, SC_STATUS_PROCESS_INFO,
                             reinterpret_cast<BYTE*>(&status), sizeof(status), &bytes) != FALSE &&
        status.dwCurrentState == SERVICE_RUNNING;
    const bool matches = running && ServiceConfigMatchesBinary(service, service_exe);
    CloseServiceHandle(service);
    return matches;
  } catch (const std::exception&) {
    return false;
  }
}

RemoteUpdateCapability QueryRemoteUpdateCapabilityForBuild(bool portable_build) {
  RemoteUpdateCapability cap;
  if (portable_build) {
    cap.reason = "portable_build";
    return cap;
  }
  if (PublicKey().size() != 64) {
    cap.reason = "update_key_unavailable";
    return cap;
  }
  try {
    const auto application = ExecutablePath();
    if (!SupportedInstallation(application)) {
      cap.reason = "portable_build";
      return cap;
    }
    cap.supported = true;
    if (IsWindowsServiceUpdateAvailable(application)) {
      cap.silent_capable = true;
      cap.requires_local_auth = false;
      cap.reason.clear();
    } else {
      cap.silent_capable = false;
      cap.requires_local_auth = true;
      cap.reason = "service_not_running";
    }
    return cap;
  } catch (const std::exception&) {
    cap.reason = "unsupported_installation";
    return cap;
  }
}

bool TriggerWindowsServiceUpdate(UpdateMirror mirror, std::string* error_code,
                                 std::string* reason) {
  const std::string command =
      "trigger-official-update:" + std::string(UpdateMirrorToKey(NormalizeUpdateMirror(mirror)));
  nlohmann::json response;
  std::string transport_error;
  if (!QueryServicePipeJson(command, 2000, &response, &transport_error)) {
    if (error_code) *error_code = transport_error;
    if (reason) *reason = "Failed to contact CrossDeckService for silent update";
    return false;
  }
  if (response.value("ok", false)) {
    if (error_code) error_code->clear();
    if (reason) reason->clear();
    return true;
  }
  if (error_code) *error_code = response.value("error", std::string("service_trigger_failed"));
  if (reason) {
    *reason = response.value("reason",
                             response.value("error", std::string("Service rejected update")));
  }
  return false;
}

ServiceUpdateIpcStatus QueryWindowsServiceUpdateStatus() {
  ServiceUpdateIpcStatus status;
  nlohmann::json response;
  std::string transport_error;
  if (!QueryServicePipeJson("update-status", 800, &response, &transport_error)) {
    status.ok = false;
    status.error_code = transport_error;
    status.reason = transport_error;
    return status;
  }
  status.ok = response.value("ok", false);
  if (!status.ok) {
    status.error_code = response.value("error", std::string("service_status_failed"));
    status.reason = response.value("reason", status.error_code);
    return status;
  }
  status.active = response.value("active", false);
  status.stage = response.value("stage", std::string("idle"));
  status.progress = (std::max)(0, (std::min)(100, response.value("progress", 0)));
  status.current_version = response.value("current_version", std::string());
  status.target_version = response.value("target_version", std::string());
  status.estimated_restart_seconds =
      (std::max)(0, response.value("estimated_restart_seconds", 0));
  status.error_code = response.value("error_code", std::string());
  status.reason = response.value("reason", std::string());
  return status;
}

bool CancelWindowsServiceUpdate() {
  nlohmann::json response;
  return QueryServicePipeJson("update-cancel", 1000, &response, nullptr) &&
         response.value("ok", false);
}

bool AcknowledgeWindowsServiceRestart() {
  nlohmann::json response;
  return QueryServicePipeJson("update-ack-restart", 1000, &response, nullptr) &&
         response.value("ok", false);
}

bool LaunchApplicationInConsoleSession(const fs::path& application,
                                       std::uint32_t preferred_session_id) {
  if (!SupportedInstallation(application)) return false;

  // SYSTEM inherits SE_TCB_NAME / SE_ASSIGNPRIMARYTOKEN_NAME / SE_INCREASE_QUOTA_NAME
  // but they may start disabled; enable them before WTSQueryUserToken / CreateProcessAsUserW.
  {
    HANDLE self_token = nullptr;
    if (OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY,
                         &self_token) &&
        self_token) {
      const wchar_t* privileges[] = {
          SE_TCB_NAME, SE_ASSIGNPRIMARYTOKEN_NAME, SE_INCREASE_QUOTA_NAME};
      for (const wchar_t* name : privileges) {
        LUID luid{};
        if (LookupPrivilegeValueW(nullptr, name, &luid)) {
          TOKEN_PRIVILEGES tp{};
          tp.PrivilegeCount = 1;
          tp.Privileges[0].Luid = luid;
          tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
          AdjustTokenPrivileges(self_token, FALSE, &tp, sizeof(tp), nullptr, nullptr);
        }
      }
      CloseHandle(self_token);
    }
  }

  DWORD target_session = WTSGetActiveConsoleSessionId();
  if (target_session == 0xFFFFFFFF || target_session == 0) {
    if (preferred_session_id != 0 && preferred_session_id != 0xFFFFFFFF) {
      target_session = static_cast<DWORD>(preferred_session_id);
    } else {
      return false;
    }
  }

  HMODULE wts_mod = LoadLibraryExW(L"wtsapi32.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
  HMODULE userenv_mod = LoadLibraryExW(L"userenv.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
  if (!wts_mod) {
    if (userenv_mod) FreeLibrary(userenv_mod);
    return false;
  }

  using WtsQueryUserTokenFn = BOOL(WINAPI*)(ULONG, PHANDLE);
  using CreateEnvBlockFn = BOOL(WINAPI*)(LPVOID*, HANDLE, BOOL);
  using DestroyEnvBlockFn = BOOL(WINAPI*)(LPVOID);

  const auto query_user_token = reinterpret_cast<WtsQueryUserTokenFn>(
      GetProcAddress(wts_mod, "WTSQueryUserToken"));
  const auto create_env_block = userenv_mod
      ? reinterpret_cast<CreateEnvBlockFn>(GetProcAddress(userenv_mod, "CreateEnvironmentBlock"))
      : nullptr;
  const auto destroy_env_block = userenv_mod
      ? reinterpret_cast<DestroyEnvBlockFn>(GetProcAddress(userenv_mod, "DestroyEnvironmentBlock"))
      : nullptr;

  bool launched = false;
  if (query_user_token) {
    HANDLE user_token = nullptr;
    if (query_user_token(target_session, &user_token) && user_token) {
      // CrossDeck.exe declares requireAdministrator. When UAC split token is
      // active for an administrator console user, launch with the linked
      // elevated token so CreateProcessAsUserW does not fail with error 740.
      HANDLE source_token = user_token;
      TOKEN_LINKED_TOKEN linked{};
      DWORD linked_size = sizeof(linked);
      if (GetTokenInformation(user_token, TokenLinkedToken, &linked, sizeof(linked),
                              &linked_size) &&
          linked.LinkedToken) {
        source_token = linked.LinkedToken;
      }

      HANDLE primary_token = nullptr;
      if (DuplicateTokenEx(source_token,
                           TOKEN_ASSIGN_PRIMARY | TOKEN_DUPLICATE | TOKEN_QUERY |
                               TOKEN_ADJUST_DEFAULT | TOKEN_ADJUST_SESSIONID,
                           nullptr, SecurityImpersonation, TokenPrimary, &primary_token)) {
        LPVOID env = nullptr;
        if (create_env_block) create_env_block(&env, primary_token, FALSE);
        STARTUPINFOW startup{sizeof(startup)};
        wchar_t desktop[] = L"winsta0\\default";
        startup.lpDesktop = desktop;
        PROCESS_INFORMATION process{};
        std::wstring command = Quote(application.wstring());
        const auto cwd = application.parent_path();
        const DWORD flags = env ? CREATE_UNICODE_ENVIRONMENT : 0;
        if (CreateProcessAsUserW(primary_token, application.c_str(), command.data(),
                                 nullptr, nullptr, FALSE, flags, env, cwd.c_str(),
                                 &startup, &process)) {
          CloseHandle(process.hThread);
          CloseHandle(process.hProcess);
          launched = true;
        } else {
          LogServiceUpdateEvent(
              "WARN", "relaunch",
              "CreateProcessAsUserW failed: session=" +
                  std::to_string(target_session) +
                  ", win32_error=" + std::to_string(GetLastError()));
        }
        if (env && destroy_env_block) destroy_env_block(env);
        CloseHandle(primary_token);
      } else {
        LogServiceUpdateEvent(
            "WARN", "relaunch",
            "DuplicateTokenEx failed: session=" +
                std::to_string(target_session) +
                ", win32_error=" + std::to_string(GetLastError()));
      }
      if (linked.LinkedToken) CloseHandle(linked.LinkedToken);
      CloseHandle(user_token);
    } else {
      LogServiceUpdateEvent(
          "WARN", "relaunch",
          "WTSQueryUserToken failed: session=" +
              std::to_string(target_session) +
              ", win32_error=" + std::to_string(GetLastError()));
    }
  }

  if (userenv_mod) FreeLibrary(userenv_mod);
  FreeLibrary(wts_mod);
  return launched;
}
}  // namespace crossdesk::updater
