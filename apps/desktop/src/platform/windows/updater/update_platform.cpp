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

#include <algorithm>
#include <chrono>
#include <cwctype>
#include <stdexcept>
#include <thread>

namespace crossdesk::updater {
namespace {
bool service_was_running = false;

std::wstring Wide(const std::string& text) { return fs::u8path(text).wstring(); }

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
  auto value = fs::weakly_canonical(path).wstring();
  std::transform(value.begin(), value.end(), value.begin(), towlower);
  return value;
}

std::wstring LockName(const fs::path& app) {
  return L"Global\\CrossDeckUpdate-" + Wide(Sha256(fs::path(Normalized(app)).u8string()));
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

bool OwnedJobDirectory(const fs::path& job) {
  if (!IsPrivileged()) return true;
  // Elevated coordinators only write to a directory owned by Administrators,
  // never a caller-controlled directory with reparse points or writable ACLs.
  PSID owner = nullptr;
  PACL acl = nullptr;
  PSECURITY_DESCRIPTOR descriptor = nullptr;
  if (GetNamedSecurityInfoW(job.c_str(), SE_FILE_OBJECT,
      OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION,
      &owner, nullptr, &acl, nullptr, &descriptor) != ERROR_SUCCESS) return false;
  bool safe = owner &&
              (IsWellKnownSid(owner, WinBuiltinAdministratorsSid) ||
               IsWellKnownSid(owner, WinLocalSystemSid)) &&
              acl;
  for (DWORD i = 0; safe && i < acl->AceCount; ++i) {
    void* raw = nullptr;
    if (!GetAce(acl, i, &raw)) { safe = false; break; }
    const auto ace = static_cast<ACCESS_ALLOWED_ACE*>(raw);
    if (ace->Header.AceType != ACCESS_ALLOWED_ACE_TYPE ||
        (!IsWellKnownSid(&ace->SidStart, WinBuiltinAdministratorsSid) &&
         !IsWellKnownSid(&ace->SidStart, WinLocalSystemSid))) safe = false;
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

void WaitForApplicationExit(const fs::path& application) {
  StopService();
  const auto expected = Normalized(application);
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(45);
  do {
    bool running = false;
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE) throw std::runtime_error("Cannot enumerate application processes");
    PROCESSENTRY32W entry{sizeof(entry)};
    if (Process32FirstW(snapshot, &entry)) do {
      if (_wcsicmp(entry.szExeFile, application.filename().c_str()) != 0) continue;
      HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE,
                                   FALSE, entry.th32ProcessID);
      if (!process) {
        // Toolhelp can retain a zero-thread entry after the process exits.
        if (entry.cntThreads != 0) running = true;
        continue;
      }
      if (WaitForSingleObject(process, 0) != WAIT_OBJECT_0) {
        wchar_t image[32768];
        DWORD size = 32768;
        if (!QueryFullProcessImageNameW(process, 0, image, &size) ||
            Normalized(fs::path(std::wstring(image, size))) == expected) running = true;
      }
      CloseHandle(process);
    } while (Process32NextW(snapshot, &entry));
    CloseHandle(snapshot);
    if (!running) return;
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
  } while (std::chrono::steady_clock::now() < deadline);
  throw std::runtime_error("CrossDeck is still running in this or another session");
}

void InstallPackage(const fs::path& package, const fs::path& application) {
  // NSIS requires /D to be the final argument, without quotes around its value.
  std::wstring command = Quote(package.wstring()) + L" /S /CROSSDECK_UPDATE /D=" +
                         application.parent_path().wstring();
  STARTUPINFOW startup{sizeof(startup)};
  PROCESS_INFORMATION process{};
  const auto cwd = package.parent_path();
  if (!CreateProcessW(package.c_str(), command.data(), nullptr, nullptr, FALSE,
      CREATE_NO_WINDOW, nullptr, cwd.c_str(), &startup, &process))
    throw std::runtime_error("Cannot start CrossDeck installer");
  WaitForSingleObject(process.hProcess, INFINITE);
  DWORD code = 1;
  GetExitCodeProcess(process.hProcess, &code);
  CloseHandle(process.hThread);
  CloseHandle(process.hProcess);
  if (code == FileInstallFailure::install_failed || code == FileInstallFailure::restore_failed)
    throw FileInstallFailure(static_cast<int>(code));
  if (code == ServiceUpgradeIncomplete::exit_code) throw ServiceUpgradeIncomplete(application);
  if (code != 0) throw std::runtime_error("CrossDeck installer failed: " + std::to_string(code));
}

void RestoreServices() {
  if (!service_was_running) return;
  SC_HANDLE manager = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
  if (!manager) return;
  SC_HANDLE service = OpenServiceW(manager, L"CrossDeckService", SERVICE_START);
  if (service) { StartServiceW(service, 0, nullptr); CloseServiceHandle(service); }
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
  HANDLE mutex = CreateMutexExW(nullptr, LockName(application).c_str(), 0, SYNCHRONIZE);
  const DWORD error = GetLastError();
  if (!mutex || error == ERROR_ALREADY_EXISTS) {
    if (mutex) CloseHandle(mutex);
    throw std::runtime_error("An update is already running");
  }
  handle_ = reinterpret_cast<std::intptr_t>(mutex);
}
MaintenanceLock::~MaintenanceLock() {
  if (handle_ != -1) CloseHandle(reinterpret_cast<HANDLE>(handle_));
}
bool MaintenanceActive(const fs::path& application) {
  HANDLE mutex = OpenMutexW(SYNCHRONIZE, FALSE, LockName(application).c_str());
  if (mutex) { CloseHandle(mutex); return true; }
  return GetLastError() != ERROR_FILE_NOT_FOUND;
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
        }
        if (env && destroy_env_block) destroy_env_block(env);
        CloseHandle(primary_token);
      }
      if (linked.LinkedToken) CloseHandle(linked.LinkedToken);
      CloseHandle(user_token);
    }
  }

  if (userenv_mod) FreeLibrary(userenv_mod);
  FreeLibrary(wts_mod);
  return launched;
}
}  // namespace crossdesk::updater
