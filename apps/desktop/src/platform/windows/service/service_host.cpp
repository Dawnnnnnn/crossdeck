#include "service_host.h"

#include <Aclapi.h>
#include <ShlObj.h>
#include <TlHelp32.h>
#include <Userenv.h>
#include <WtsApi32.h>
#include <sddl.h>
#include <shellapi.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstring>
#include <ctime>
#include <cwctype>
#include <filesystem>
#include <iostream>
#include <memory>
#include <mutex>
#include <nlohmann/json.hpp>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>

#include "../../../updater/update_mirror.h"
#include "interactive_state.h"
#include "interactive_desktop.h"
#include "desktop_transition_policy.h"
#include "named_pipe_deadline.h"
#include "pipe_security.h"
#include "path_manager.h"
#include "platform/single_instance.h"
#include "platform/windows/executable_path.h"
#include "rd_log.h"
#include "session_helper_shared.h"
#include "session_ui_processes.h"
#include "secure_text_input.h"
#include "unattended_config.h"
#include "unattended_security.h"
#include "shared_identity.h"
#include "rdp_session_handoff.h"
#include "../input/windows_input_marker.h"

#define CROSSDESK_PIN_UNLOCK_POLICY_ONLY
#include "session_helper_main.cpp"
#undef CROSSDESK_PIN_UNLOCK_POLICY_ONLY

namespace crossdesk {

namespace {

using Json = nlohmann::json;

constexpr char kSecureDesktopKeyboardIpcCommandPrefix[] = "secure-input-key:";
constexpr char kSecureDesktopMouseIpcCommandPrefix[] = "secure-input-mouse:";
constexpr char kRelativeMouseIpcCommandPrefix[] = "secure-input-relative-mouse:";
constexpr char kTriggerOfficialUpdateCommand[] = "trigger-official-update";
constexpr char kTriggerOfficialUpdateCommandPrefix[] = "trigger-official-update:";
constexpr char kServiceUpdateStatusCommand[] = "update-status";
constexpr char kServiceUpdateCancelCommand[] = "update-cancel";
constexpr char kServiceUpdateAckRestartCommand[] = "update-ack-restart";
constexpr char kInputMarkersCommand[] = "input-markers";
constexpr char kSetInputMarkersCommandPrefix[] = "set-input-markers:";
#if !(defined(CROSSDESK_PORTABLE) && CROSSDESK_PORTABLE)
constexpr ULONGLONG kServiceUpdateCooldownMs = 3000;
#endif
constexpr wchar_t kCrossDeskClientProcessName[] = L"CrossDeck.exe";
constexpr DWORD kCrossDeskClientMonitorIntervalMs = 1000;
constexpr ULONGLONG kCrossDeskClientMonitorStartupGraceMs = 5000;
constexpr ULONGLONG kSasSecureDesktopGraceMs = 15000;
constexpr ULONGLONG kUserDesktopInputIdleMs = 5000;
constexpr DWORD kIdleSessionPollMs = 30000;
constexpr DWORD kSessionRetryMs = 2000;
constexpr ULONGLONG kInteractiveActivityMs = 2000;

// Services and clients can be upgraded separately. Older hosts publish their
// main-loop heartbeat only in the protected machine status file.
bool HasRecentHostStatus(DWORD pid, DWORD session) {
  try {
    const auto status = Json::parse(ReadUnattendedStatus());
    const auto updated = status.value("updated_at", std::time_t{0});
    const auto now = std::time(nullptr);
    return status.value("process_id", 0u) == pid &&
           status.value("session_id", 0xFFFFFFFFu) == session &&
           updated > 0 && updated <= now && now - updated < 10;
  } catch (const Json::exception&) {
    return false;
  }
}

using SendSasFunction = VOID(WINAPI*)(BOOL);

struct SasResult {
  bool success = false;
  DWORD error_code = 0;
  std::string error;
};

struct InputDesktopInfo {
  bool available = false;
  DWORD error_code = 0;
  std::string name;
};

struct SecureDesktopMouseRequest {
  bool relative = false;
  int x = 0;
  int y = 0;
  int wheel = 0;
  int flag = 0;
};

struct ScopedEnvironmentBlock {
  ~ScopedEnvironmentBlock() {
    if (environment != nullptr) {
      DestroyEnvironmentBlock(environment);
    }
  }

  LPVOID environment = nullptr;
};

std::wstring Utf8ToWide(const std::string& value);
std::string WideToUtf8(const std::wstring& value);

std::wstring QuoteWindowsArgument(const std::wstring& value) {
  std::wstring escaped = L"\"";
  for (wchar_t character : value) {
    if (character == L'\"') {
      escaped += L"\\\"";
      continue;
    }
    escaped += character;
  }
  escaped += L"\"";
  return escaped;
}

template <typename WakeFn>
struct ScopedAtomicCounterGuard {
  std::atomic<int>* counter;
  WakeFn wake;

  ScopedAtomicCounterGuard(std::atomic<int>& target, WakeFn on_zero)
      : counter(&target), wake(std::move(on_zero)) {
    counter->fetch_add(1, std::memory_order_acq_rel);
  }
  ScopedAtomicCounterGuard(const ScopedAtomicCounterGuard&) = delete;
  ScopedAtomicCounterGuard& operator=(const ScopedAtomicCounterGuard&) = delete;
  ~ScopedAtomicCounterGuard() {
    if (counter->fetch_sub(1, std::memory_order_acq_rel) == 1) {
      wake();
    }
  }
};

void InitializeServiceLogger() {
  static std::once_flag once_flag;
  std::call_once(once_flag, []() {
    PathManager path_manager("CrossDeck");
    std::filesystem::path log_path = path_manager.GetLogPath() / "service";
    if (!log_path.empty() && path_manager.CreateDirectories(log_path)) {
      InitLogger(log_path);
      return;
    }
    InitLogger("logs/service");
  });
}

bool VerifyKernelObjectOwnedByAdminOrSystem(HANDLE handle) {
  if (!handle || handle == INVALID_HANDLE_VALUE) return false;
  PSID owner = nullptr;
  PSECURITY_DESCRIPTOR sd = nullptr;
  const DWORD rc = GetSecurityInfo(handle, SE_KERNEL_OBJECT,
                                   OWNER_SECURITY_INFORMATION, &owner, nullptr,
                                   nullptr, nullptr, &sd);
  const bool ok =
      rc == ERROR_SUCCESS && owner != nullptr &&
      (IsWellKnownSid(owner, WinLocalSystemSid) != FALSE ||
       IsWellKnownSid(owner, WinBuiltinAdministratorsSid) != FALSE);
  if (sd) LocalFree(sd);
  return ok;
}

bool MarkVerifiedHandleForDeletion(HANDLE file) {
  // Delete in place on the verified handle via FileDispositionInfo rather than
  // calling path-based DeleteFileW after closing, preventing NTFS junction TOCTOU.
  FILE_DISPOSITION_INFO disposition{TRUE};
  return SetFileInformationByHandle(file, FileDispositionInfo, &disposition,
                                    sizeof(disposition)) != FALSE;
}

void LogAndConsumeLastServiceUpdateResult() {
  PWSTR program_data = nullptr;
  if (FAILED(SHGetKnownFolderPath(FOLDERID_ProgramData, 0, nullptr,
                                  &program_data)) ||
      program_data == nullptr) {
    return;
  }
  const std::filesystem::path crossdeck_dir =
      std::filesystem::path(program_data) / L"CrossDeck";
  CoTaskMemFree(program_data);

  const DWORD dir_attrs = GetFileAttributesW(crossdeck_dir.c_str());
  if (dir_attrs == INVALID_FILE_ATTRIBUTES) {
    return;
  }
  std::string dir_diag;
  if (!unattended_detail::PreparePrivateDirectory(crossdeck_dir,
                                                  /*create=*/false, &dir_diag)) {
    LOG_WARN(
        "Skipped last_service_update_result.json: unsafe ProgramData\\CrossDeck "
        "directory ({})",
        dir_diag);
    return;
  }

  const std::filesystem::path result_path =
      crossdeck_dir / L"last_service_update_result.json";
  HANDLE file = CreateFileW(
      result_path.c_str(), GENERIC_READ | DELETE | READ_CONTROL,
      FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
      FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
  if (file == INVALID_HANDLE_VALUE) {
    const DWORD open_err = GetLastError();
    if (open_err != ERROR_FILE_NOT_FOUND && open_err != ERROR_PATH_NOT_FOUND) {
      LOG_WARN("Failed to open last_service_update_result.json, error={}",
               open_err);
    }
    return;
  }

  BY_HANDLE_FILE_INFORMATION file_info{};
  PSID owner_sid = nullptr;
  PSECURITY_DESCRIPTOR owner_sd = nullptr;
  const bool owner_ok =
      GetSecurityInfo(file, SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION,
                      &owner_sid, nullptr, nullptr, nullptr, &owner_sd) ==
          ERROR_SUCCESS &&
      owner_sid != nullptr &&
      (IsWellKnownSid(owner_sid, WinLocalSystemSid) != FALSE ||
       IsWellKnownSid(owner_sid, WinBuiltinAdministratorsSid) != FALSE);
  if (owner_sd) LocalFree(owner_sd);

  if (!GetFileInformationByHandle(file, &file_info) ||
      (file_info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0 ||
      (file_info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0 ||
      !owner_ok) {
    CloseHandle(file);
    LOG_WARN("Rejected last_service_update_result.json after open: unsafe file "
             "attributes or owner");
    return;
  }

  constexpr size_t kMaxBytes = pin_unlock_policy::kMaxServiceUpdateResultBytes;
  LARGE_INTEGER file_size{};
  if (!GetFileSizeEx(file, &file_size) || file_size.QuadPart < 0 ||
      static_cast<uint64_t>(file_size.QuadPart) > kMaxBytes) {
    LOG_WARN("Ignored oversized or unreadable last_service_update_result.json "
             "(size={})",
             file_size.QuadPart);
    if (!MarkVerifiedHandleForDeletion(file)) {
      LOG_WARN("Failed to delete oversized last_service_update_result.json, "
               "error={}",
               GetLastError());
    }
    CloseHandle(file);
    return;
  }

  std::string raw;
  raw.reserve(static_cast<size_t>(file_size.QuadPart));
  char chunk[4096];
  bool read_ok = true;
  bool oversized = false;
  while (true) {
    DWORD bytes_read = 0;
    if (!ReadFile(file, chunk, static_cast<DWORD>(sizeof(chunk)), &bytes_read,
                  nullptr)) {
      read_ok = false;
      break;
    }
    if (bytes_read == 0) {
      break;
    }
    if (raw.size() + static_cast<size_t>(bytes_read) > kMaxBytes) {
      oversized = true;
      break;
    }
    raw.append(chunk, static_cast<size_t>(bytes_read));
  }

  if (!MarkVerifiedHandleForDeletion(file)) {
    LOG_WARN("Failed to delete last_service_update_result.json, error={}",
             GetLastError());
  }
  CloseHandle(file);

  if (!read_ok || oversized || raw.empty() || !IsJsonNestingWithinLimit(raw)) {
    LOG_WARN("Invalid last_service_update_result.json (read_ok={}, "
             "oversized={}, bytes={})",
             read_ok, oversized, raw.size());
  } else {
    const Json parsed = Json::parse(raw, nullptr, false);
    if (parsed.is_discarded() || !parsed.is_object()) {
      LOG_WARN("Malformed JSON in last_service_update_result.json (bytes={})",
               raw.size());
    } else {
      const auto extract_string = [&parsed](const char* key) -> std::string {
        const auto it = parsed.find(key);
        if (it != parsed.end() && it->is_string()) {
          return it->get<std::string>();
        }
        return {};
      };
      const std::string timestamp_utc = extract_string("timestamp_utc");
      const std::string target_version = extract_string("target_version");
      const std::string stage = extract_string("stage");
      const std::string error = extract_string("error");
      int64_t exit_code = 0;
      if (const auto it = parsed.find("exit_code"); it != parsed.end()) {
        if (it->is_number_integer()) {
          exit_code = it->get<int64_t>();
        } else if (it->is_number_unsigned()) {
          const uint64_t raw_code = it->get<uint64_t>();
          exit_code = raw_code <= static_cast<uint64_t>(INT64_MAX)
                          ? static_cast<int64_t>(raw_code)
                          : INT64_MAX;
        }
      }

      if (pin_unlock_policy::IsLastServiceUpdateResultFailure(stage, error,
                                                              exit_code)) {
        LOG_ERROR(
            "Last service update result: timestamp_utc={}, target_version={}, "
            "stage={}, error={}, exit_code={}",
            timestamp_utc, target_version, stage, error, exit_code);
      } else {
        LOG_INFO(
            "Last service update result: timestamp_utc={}, target_version={}, "
            "stage={}, error={}, exit_code={}",
            timestamp_utc, target_version, stage, error, exit_code);
      }
    }
  }
}

std::string EscapeJsonString(const std::string& value) {
  std::string escaped;
  escaped.reserve(value.size());
  for (char character : value) {
    switch (character) {
      case '\\':
        escaped += "\\\\";
        break;
      case '"':
        escaped += "\\\"";
        break;
      case '\b':
        escaped += "\\b";
        break;
      case '\f':
        escaped += "\\f";
        break;
      case '\n':
        escaped += "\\n";
        break;
      case '\r':
        escaped += "\\r";
        break;
      case '\t':
        escaped += "\\t";
        break;
      default:
        escaped += character;
        break;
    }
  }
  return escaped;
}

std::string Trim(const std::string& value) {
  size_t begin = 0;
  while (begin < value.size() &&
         std::isspace(static_cast<unsigned char>(value[begin])) != 0) {
    ++begin;
  }

  size_t end = value.size();
  while (end > begin &&
         std::isspace(static_cast<unsigned char>(value[end - 1])) != 0) {
    --end;
  }

  return value.substr(begin, end - begin);
}

std::string ToLower(std::string value) {
  std::transform(value.begin(), value.end(), value.begin(),
                 [](unsigned char character) {
                   return static_cast<char>(std::tolower(character));
                 });
  return value;
}

std::string BuildErrorJson(const char* error, DWORD error_code = 0) {
  std::ostringstream stream;
  stream << "{\"ok\":false,\"error\":\"" << error << "\"";
  if (error_code != 0) {
    stream << ",\"code\":" << error_code;
  }
  stream << "}";
  return stream.str();
}

using ClientProcess = std::unique_ptr<void, decltype(&CloseHandle)>;

bool HasRunningCrossDeskClientProcess(ClientProcess& client) {
  // Keep the monitor's regular heartbeat, but only rediscover clients after
  // the tracked process exits. Another instance may already have replaced it.
  if (client && WaitForSingleObject(client.get(), 0) == WAIT_TIMEOUT) return true;
  client.reset();

  HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
  if (snapshot == INVALID_HANDLE_VALUE) {
    LOG_ERROR("CreateToolhelp32Snapshot failed, error={}", GetLastError());
    return true;
  }

  PROCESSENTRY32W entry{};
  entry.dwSize = sizeof(entry);
  if (!Process32FirstW(snapshot, &entry)) {
    DWORD error = GetLastError();
    CloseHandle(snapshot);
    if (error != ERROR_NO_MORE_FILES) {
      LOG_ERROR("Process32FirstW failed, error={}", error);
      return true;
    }
    return false;
  }

  do {
    if (_wcsicmp(entry.szExeFile, kCrossDeskClientProcessName) == 0) {
      CloseHandle(snapshot);
      // The PID may have been recycled since the snapshot. If we cannot
      // confirm the image, keep the service alive and retry next tick.
      client.reset(OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION,
                               FALSE, entry.th32ProcessID));
      if (!client) return true;
      wchar_t path[32768];
      DWORD size = ARRAYSIZE(path);
      if (!QueryFullProcessImageNameW(client.get(), 0, path, &size) ||
          _wcsicmp(std::filesystem::path(path).filename().c_str(),
                   kCrossDeskClientProcessName) != 0) {
        client.reset();
      }
      return true;
    }
  } while (Process32NextW(snapshot, &entry));

  DWORD error = GetLastError();
  CloseHandle(snapshot);
  if (error != ERROR_NO_MORE_FILES) {
    LOG_ERROR("Process32NextW failed, error={}", error);
    return true;
  }

  return false;
}

struct ServiceInstallResult {
  DWORD error = ERROR_SUCCESS;
  std::string step;
};

ServiceInstallResult GrantCrossDeskServiceStartAccessToAuthenticatedUsers(SC_HANDLE service) {
  PACL existing_dacl = nullptr;
  PACL updated_dacl = nullptr;
  PSECURITY_DESCRIPTOR security_descriptor = nullptr;
  DWORD error =
      GetSecurityInfo(service, SE_SERVICE, DACL_SECURITY_INFORMATION, nullptr,
                      nullptr, &existing_dacl, nullptr, &security_descriptor);
  if (error != ERROR_SUCCESS) {
    return {error, "GetSecurityInfo"};
  }

  BYTE sid_buffer[SECURITY_MAX_SID_SIZE] = {0};
  DWORD sid_size = sizeof(sid_buffer);
  if (!CreateWellKnownSid(WinAuthenticatedUserSid, nullptr, sid_buffer,
                          &sid_size)) {
    error = GetLastError();
    LocalFree(security_descriptor);
    return {error, "CreateWellKnownSid"};
  }

  EXPLICIT_ACCESSW access{};
  access.grfAccessPermissions =
      SERVICE_START | SERVICE_QUERY_STATUS | SERVICE_QUERY_CONFIG;
  access.grfAccessMode = SET_ACCESS;
  access.grfInheritance = NO_INHERITANCE;
  access.Trustee.TrusteeForm = TRUSTEE_IS_SID;
  access.Trustee.TrusteeType = TRUSTEE_IS_WELL_KNOWN_GROUP;
  access.Trustee.ptstrName = reinterpret_cast<LPWSTR>(sid_buffer);

  error = SetEntriesInAclW(1, &access, existing_dacl, &updated_dacl);
  if (error != ERROR_SUCCESS) {
    LocalFree(security_descriptor);
    return {error, "SetEntriesInAclW"};
  }

  error = SetSecurityInfo(service, SE_SERVICE, DACL_SECURITY_INFORMATION,
                          nullptr, nullptr, updated_dacl, nullptr);
  LocalFree(updated_dacl);
  LocalFree(security_descriptor);
  if (error != ERROR_SUCCESS) return {error, "SetSecurityInfo"};
  return {};
}

struct ScopedZeroString {
  std::string value;
  void Zero() {
    if (!value.empty()) {
      SecureZeroMemory(value.data(), value.size());
      value.clear();
    }
  }
  ~ScopedZeroString() { Zero(); }
};

std::string ReadLastLoggedOnProviderForService() {
  HKEY key = nullptr;
  constexpr wchar_t kLogonUiKey[] =
      L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Authentication\\LogonUI";
  if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, kLogonUiKey, 0,
                    KEY_READ | KEY_WOW64_64KEY, &key) != ERROR_SUCCESS) {
    return {};
  }
  wchar_t buffer[128]{};
  DWORD type = 0;
  DWORD bytes = sizeof(buffer) - sizeof(wchar_t);
  const LONG rc = RegQueryValueExW(key, L"LastLoggedOnProvider", nullptr, &type,
                                   reinterpret_cast<LPBYTE>(buffer), &bytes);
  RegCloseKey(key);
  if (rc != ERROR_SUCCESS || (type != REG_SZ && type != REG_EXPAND_SZ) ||
      bytes < sizeof(wchar_t)) {
    return {};
  }
  return WideToUtf8(std::wstring(buffer));
}

bool QueryRegistryCredentialProviderEnabled(const wchar_t* clsid,
                                            bool check_disabled_value) {
  const std::wstring path =
      std::wstring(
          L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Authentication\\Credential Providers\\") +
      clsid;
  HKEY key = nullptr;
  if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, path.c_str(), 0,
                    KEY_READ | KEY_WOW64_64KEY, &key) != ERROR_SUCCESS) {
    return false;
  }
  bool enabled = true;
  if (check_disabled_value) {
    DWORD disabled = 0;
    DWORD type = 0;
    DWORD bytes = sizeof(disabled);
    const LONG rc = RegQueryValueExW(key, L"Disabled", nullptr, &type,
                                     reinterpret_cast<LPBYTE>(&disabled),
                                     &bytes);
    if (rc == ERROR_SUCCESS && type == REG_DWORD && disabled != 0) {
      enabled = false;
    }
  }
  RegCloseKey(key);
  return enabled;
}

std::string QueryNamedPipeMessage(
    const std::wstring& pipe_name, const std::string& command, DWORD timeout_ms,
    DWORD expected_server_pid = 0, bool require_local_system_server = false) {
  std::vector<uint8_t> response;
  std::string error;
  DWORD code = ERROR_SUCCESS;
  if (!QueryNamedPipeWithDeadline(pipe_name, command, timeout_ms,
                                  &response, &error, &code,
                                  kDefaultNamedPipeMaxResponseBytes,
                                  expected_server_pid,
                                  require_local_system_server)) {
    return BuildErrorJson(error.c_str(), code);
  }
  return std::string(response.begin(), response.end());
}

std::string SanitizeHelperInteractiveStage(const std::string& raw) {
  if (raw == "user-desktop" || raw == "desktop" || raw == "lock-screen" ||
      raw == "credential-ui" || raw == "secure-desktop" || raw == "prelogin" ||
      raw == "uac" || raw == "consent-ui" || raw == "unknown") {
    return raw;
  }
  return "";
}

std::string SanitizeHelperDesktopName(const std::string& raw) {
  if (raw.empty() || raw.size() > 64u) return "";
  for (unsigned char ch : raw) {
    const bool ok = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                    (ch >= '0' && ch <= '9') || ch == '-' || ch == '_' ||
                    ch == ' ';
    if (!ok) return "";
  }
  return raw;
}

std::string BuildSecureDesktopKeyboardIpcCommand(int key_code, bool is_down,
                                                 uint32_t scan_code,
                                                 bool extended) {
  std::ostringstream stream;
  stream << kSecureDesktopKeyboardIpcCommandPrefix << key_code << ":"
         << (is_down ? 1 : 0) << ":" << scan_code << ":" << (extended ? 1 : 0);
  return stream.str();
}

std::string BuildSecureDesktopMouseIpcCommand(int x, int y, int wheel,
                                             int flag, bool relative) {
  std::ostringstream stream;
  stream << (relative ? kRelativeMouseIpcCommandPrefix : kSecureDesktopMouseIpcCommandPrefix)
         << x << ":" << y << ":" << wheel
         << ":" << flag;
  return stream.str();
}

std::string BuildSecureInputHelperKeyboardCommand(
    int key_code, bool is_down, uint32_t scan_code, bool extended,
    const std::string& interactive_stage,
    const std::string& interactive_desktop) {
  std::ostringstream stream;
  stream << kCrossDeskSecureInputKeyboardCommandPrefix << key_code << ":"
         << (is_down ? 1 : 0) << ":" << scan_code << ":" << (extended ? 1 : 0);
  if (!interactive_stage.empty()) {
    stream << ":" << interactive_stage;
    if (!interactive_desktop.empty()) {
      stream << ":" << interactive_desktop;
    }
  }
  return stream.str();
}

std::string BuildSecureInputHelperMouseCommand(
    int x, int y, int wheel, int flag, bool relative,
    const std::string& interactive_stage,
    const std::string& interactive_desktop) {
  std::ostringstream stream;
  stream << (relative ? kCrossDeskRelativeMouseCommandPrefix : kCrossDeskSecureInputMouseCommandPrefix)
         << x << ":" << y << ":"
         << wheel << ":" << flag;
  if (!interactive_stage.empty()) {
    stream << ":" << interactive_stage;
    if (!interactive_desktop.empty()) {
      stream << ":" << interactive_desktop;
    }
  }
  return stream.str();
}

bool ParseSecureDesktopKeyboardIpcCommand(const std::string& command,
                                          int* key_code_out, bool* is_down_out,
                                          uint32_t* scan_code_out,
                                          bool* extended_out) {
  if (key_code_out == nullptr || is_down_out == nullptr ||
      scan_code_out == nullptr || extended_out == nullptr) {
    return false;
  }

  *scan_code_out = 0;
  *extended_out = false;

  if (command.rfind(kSecureDesktopKeyboardIpcCommandPrefix, 0) != 0) {
    return false;
  }

  const size_t key_begin = sizeof(kSecureDesktopKeyboardIpcCommandPrefix) - 1;
  const size_t separator = command.find(':', key_begin);
  if (separator == std::string::npos) {
    return false;
  }

  try {
    *key_code_out = std::stoi(command.substr(key_begin, separator - key_begin));
  } catch (...) {
    return false;
  }

  const size_t scan_separator = command.find(':', separator + 1);
  const std::string state =
      scan_separator == std::string::npos
          ? command.substr(separator + 1)
          : command.substr(separator + 1, scan_separator - separator - 1);
  if (state == "1" || state == "down") {
    *is_down_out = true;
  } else if (state == "0" || state == "up") {
    *is_down_out = false;
  } else {
    return false;
  }

  if (scan_separator == std::string::npos) {
    return true;
  }

  const size_t extended_separator = command.find(':', scan_separator + 1);
  const std::string scan_code_str =
      extended_separator == std::string::npos
          ? command.substr(scan_separator + 1)
          : command.substr(scan_separator + 1,
                           extended_separator - scan_separator - 1);
  try {
    *scan_code_out = static_cast<uint32_t>(std::stoul(scan_code_str));
  } catch (...) {
    return false;
  }

  if (extended_separator == std::string::npos) {
    return true;
  }

  const std::string extended_str = command.substr(extended_separator + 1);
  if (extended_str == "1" || extended_str == "true") {
    *extended_out = true;
    return true;
  }
  if (extended_str == "0" || extended_str == "false") {
    *extended_out = false;
    return true;
  }
  return false;
}

bool ParseSecureDesktopMouseIpcCommand(const std::string& command,
                                       SecureDesktopMouseRequest* request_out) {
  if (request_out == nullptr) {
    return false;
  }

  request_out->relative = command.rfind(kRelativeMouseIpcCommandPrefix, 0) == 0;
  if (!request_out->relative && command.rfind(kSecureDesktopMouseIpcCommandPrefix, 0) != 0) {
    return false;
  }

  const size_t x_begin = request_out->relative ? sizeof(kRelativeMouseIpcCommandPrefix) - 1
                                               : sizeof(kSecureDesktopMouseIpcCommandPrefix) - 1;
  size_t separator = command.find(':', x_begin);
  if (separator == std::string::npos) {
    return false;
  }

  try {
    request_out->x = std::stoi(command.substr(x_begin, separator - x_begin));
  } catch (...) {
    return false;
  }

  const size_t y_begin = separator + 1;
  separator = command.find(':', y_begin);
  if (separator == std::string::npos) {
    return false;
  }

  try {
    request_out->y = std::stoi(command.substr(y_begin, separator - y_begin));
  } catch (...) {
    return false;
  }

  const size_t wheel_begin = separator + 1;
  separator = command.find(':', wheel_begin);
  if (separator == std::string::npos) {
    return false;
  }

  try {
    request_out->wheel =
        std::stoi(command.substr(wheel_begin, separator - wheel_begin));
    request_out->flag = std::stoi(command.substr(separator + 1));
  } catch (...) {
    return false;
  }

  return true;
}

bool CreateSessionSystemToken(DWORD session_id, HANDLE* token_out,
                              DWORD* error_code_out = nullptr) {
  if (token_out == nullptr) {
    return false;
  }

  *token_out = nullptr;
  if (error_code_out != nullptr) {
    *error_code_out = 0;
  }

  HANDLE process_token = nullptr;
  if (!OpenProcessToken(GetCurrentProcess(),
                        TOKEN_ASSIGN_PRIMARY | TOKEN_DUPLICATE | TOKEN_QUERY |
                            TOKEN_ADJUST_DEFAULT | TOKEN_ADJUST_SESSIONID,
                        &process_token)) {
    if (error_code_out != nullptr) {
      *error_code_out = GetLastError();
    }
    return false;
  }

  HANDLE primary_token = nullptr;
  BOOL duplicated = DuplicateTokenEx(
      process_token,
      TOKEN_ASSIGN_PRIMARY | TOKEN_DUPLICATE | TOKEN_QUERY |
          TOKEN_ADJUST_DEFAULT | TOKEN_ADJUST_SESSIONID,
      nullptr, SecurityImpersonation, TokenPrimary, &primary_token);
  CloseHandle(process_token);
  if (!duplicated) {
    if (error_code_out != nullptr) {
      *error_code_out = GetLastError();
    }
    return false;
  }

  if (!SetTokenInformation(primary_token, TokenSessionId, &session_id,
                           sizeof(session_id))) {
    if (error_code_out != nullptr) {
      *error_code_out = GetLastError();
    }
    CloseHandle(primary_token);
    return false;
  }

  *token_out = primary_token;
  return true;
}

const char* SessionEventToString(DWORD event_type) {
  switch (event_type) {
    case WTS_CONSOLE_CONNECT:
      return "console-connect";
    case WTS_CONSOLE_DISCONNECT:
      return "console-disconnect";
    case WTS_REMOTE_CONNECT:
      return "remote-connect";
    case WTS_REMOTE_DISCONNECT:
      return "remote-disconnect";
    case WTS_SESSION_LOGON:
      return "session-logon";
    case WTS_SESSION_LOGOFF:
      return "session-logoff";
    case WTS_SESSION_LOCK:
      return "session-lock";
    case WTS_SESSION_UNLOCK:
      return "session-unlock";
    default:
      return "unknown";
  }
}

const char* DetermineInteractiveStage(bool lock_app_visible,
                                      bool credential_ui_visible,
                                      bool secure_desktop_active) {
  if (credential_ui_visible) {
    return "credential-ui";
  }
  if (lock_app_visible) {
    return "lock-screen";
  }
  if (secure_desktop_active) {
    return "secure-desktop";
  }
  return "user-desktop";
}

bool IsCredentialUiVisible(bool prelogin, bool session_locked,
                           bool logon_ui_running, bool consent_ui_visible,
                           bool input_desktop_available,
                           bool secure_desktop_active) {
  return consent_ui_visible ||
         ((prelogin || session_locked || secure_desktop_active) &&
          (logon_ui_running || !input_desktop_available));
}

std::wstring SecureInputHelperDesktopForStage(
    const std::string& interactive_stage,
    const std::string& interactive_desktop) {
  if (!interactive_desktop.empty()) {
    std::wstring interactive_desktop_w = Utf8ToWide(interactive_desktop);
    if (!interactive_desktop_w.empty()) {
      return L"winsta0\\" + interactive_desktop_w;
    }
  }
  if (interactive_stage == "credential-ui" ||
      interactive_stage == "secure-desktop") {
    return L"winsta0\\Winlogon";
  }
  return L"winsta0\\default";
}

bool GetSessionUserName(DWORD session_id, std::wstring* username_out) {
  if (username_out == nullptr) {
    return false;
  }

  username_out->clear();
  LPWSTR username = nullptr;
  DWORD bytes = 0;
  if (!WTSQuerySessionInformationW(WTS_CURRENT_SERVER_HANDLE, session_id,
                                   WTSUserName, &username, &bytes)) {
    return false;
  }

  if (username != nullptr) {
    *username_out = username;
    WTSFreeMemory(username);
    return true;
  }

  return false;
}

bool QuerySessionLockState(DWORD session_id, bool* session_locked_out) {
  if (session_locked_out == nullptr) {
    return false;
  }

  *session_locked_out = false;
  PWTSINFOEXW session_info = nullptr;
  DWORD bytes = 0;
  if (!WTSQuerySessionInformationW(
          WTS_CURRENT_SERVER_HANDLE, session_id, WTSSessionInfoEx,
          reinterpret_cast<LPWSTR*>(&session_info), &bytes)) {
    return false;
  }

  bool success = false;
  if (session_info != nullptr && bytes >= sizeof(WTSINFOEXW) &&
      session_info->Level == 1) {
    const LONG session_flags = session_info->Data.WTSInfoExLevel1.SessionFlags;
    if (session_flags == WTS_SESSIONSTATE_LOCK) {
      *session_locked_out = true;
      success = true;
    } else if (session_flags == WTS_SESSIONSTATE_UNLOCK) {
      *session_locked_out = false;
      success = true;
    }
  }

  if (session_info != nullptr) {
    WTSFreeMemory(session_info);
  }
  return success;
}

InputDesktopInfo GetInputDesktopInfo() {
  InputDesktopInfo info;
  HDESK desktop = OpenInputDesktop(0, FALSE, GENERIC_READ);
  if (desktop == nullptr) {
    info.error_code = GetLastError();
    return info;
  }

  DWORD bytes_needed = 0;
  GetUserObjectInformationW(desktop, UOI_NAME, nullptr, 0, &bytes_needed);
  if (bytes_needed == 0) {
    info.error_code = GetLastError();
    CloseDesktop(desktop);
    return info;
  }

  std::wstring desktop_name(bytes_needed / sizeof(wchar_t), L'\0');
  if (!GetUserObjectInformationW(desktop, UOI_NAME, desktop_name.data(),
                                 bytes_needed, &bytes_needed)) {
    info.error_code = GetLastError();
    CloseDesktop(desktop);
    return info;
  }

  CloseDesktop(desktop);
  while (!desktop_name.empty() && desktop_name.back() == L'\0') {
    desktop_name.pop_back();
  }
  info.available = true;
  info.name = WideToUtf8(desktop_name);
  return info;
}

std::wstring Utf8ToWide(const std::string& value) {
  if (value.empty()) {
    return {};
  }

  int size_needed =
      MultiByteToWideChar(CP_UTF8, 0, value.c_str(), -1, nullptr, 0);
  if (size_needed <= 1) {
    return {};
  }

  std::wstring result(static_cast<size_t>(size_needed), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, value.c_str(), -1, result.data(),
                      size_needed);
  result.pop_back();
  return result;
}

std::string WideToUtf8(const std::wstring& value) {
  if (value.empty()) {
    return {};
  }

  int size_needed = WideCharToMultiByte(CP_UTF8, 0, value.c_str(), -1, nullptr,
                                        0, nullptr, nullptr);
  if (size_needed <= 1) {
    return {};
  }

  std::string result(static_cast<size_t>(size_needed), '\0');
  WideCharToMultiByte(CP_UTF8, 0, value.c_str(), -1, result.data(), size_needed,
                      nullptr, nullptr);
  result.pop_back();
  return result;
}

bool QuerySoftwareSasGeneration(DWORD* value_out, bool* existed_out) {
  if (value_out == nullptr || existed_out == nullptr) {
    return false;
  }

  *value_out = 0;
  *existed_out = false;
  HKEY key = nullptr;
  constexpr wchar_t kPolicyKey[] =
      L"Software\\Microsoft\\Windows\\CurrentVersion\\Policies\\System";
  if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, kPolicyKey, 0,
                    KEY_QUERY_VALUE | KEY_SET_VALUE, &key) != ERROR_SUCCESS) {
    return false;
  }

  DWORD value = 0;
  DWORD value_size = sizeof(value);
  DWORD type = REG_DWORD;
  LONG result = RegQueryValueExW(key, L"SoftwareSASGeneration", nullptr, &type,
                                 reinterpret_cast<LPBYTE>(&value), &value_size);
  if (result == ERROR_SUCCESS && type == REG_DWORD) {
    *value_out = value;
    *existed_out = true;
  }

  RegCloseKey(key);
  return true;
}

bool SetSoftwareSasGeneration(DWORD value) {
  HKEY key = nullptr;
  constexpr wchar_t kPolicyKey[] =
      L"Software\\Microsoft\\Windows\\CurrentVersion\\Policies\\System";
  DWORD disposition = 0;
  LONG result = RegCreateKeyExW(HKEY_LOCAL_MACHINE, kPolicyKey, 0, nullptr, 0,
                                KEY_SET_VALUE, nullptr, &key, &disposition);
  if (result != ERROR_SUCCESS) {
    return false;
  }

  result = RegSetValueExW(key, L"SoftwareSASGeneration", 0, REG_DWORD,
                          reinterpret_cast<const BYTE*>(&value), sizeof(value));
  RegCloseKey(key);
  return result == ERROR_SUCCESS;
}

bool RestoreSoftwareSasGeneration(DWORD original_value, bool existed_before) {
  HKEY key = nullptr;
  constexpr wchar_t kPolicyKey[] =
      L"Software\\Microsoft\\Windows\\CurrentVersion\\Policies\\System";
  LONG result =
      RegOpenKeyExW(HKEY_LOCAL_MACHINE, kPolicyKey, 0, KEY_SET_VALUE, &key);
  if (result != ERROR_SUCCESS) {
    return false;
  }

  if (!existed_before) {
    result = RegDeleteValueW(key, L"SoftwareSASGeneration");
    RegCloseKey(key);
    return result == ERROR_SUCCESS || result == ERROR_FILE_NOT_FOUND;
  }

  result = RegSetValueExW(key, L"SoftwareSASGeneration", 0, REG_DWORD,
                          reinterpret_cast<const BYTE*>(&original_value),
                          sizeof(original_value));
  RegCloseKey(key);
  return result == ERROR_SUCCESS;
}

SasResult SendSasNow() {
  SasResult result;
  HMODULE sas_module =
      LoadLibraryExW(L"sas.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
  if (sas_module == nullptr) {
    result.error = "sas_dll_unavailable";
    result.error_code = GetLastError();
    return result;
  }

  auto* send_sas =
      reinterpret_cast<SendSasFunction>(GetProcAddress(sas_module, "SendSAS"));
  if (send_sas == nullptr) {
    result.error = "send_sas_proc_missing";
    result.error_code = GetLastError();
    FreeLibrary(sas_module);
    return result;
  }

  DWORD original_value = 0;
  bool existed_before = false;
  bool queried = QuerySoftwareSasGeneration(&original_value, &existed_before);
  bool mutated_policy = false;
  if (queried) {
    if (!existed_before || (original_value != 1 && original_value != 3)) {
      if (!SetSoftwareSasGeneration(1)) {
        result.error = "set_software_sas_generation_failed";
        result.error_code = GetLastError();
        FreeLibrary(sas_module);
        return result;
      }
      mutated_policy = true;
    }
  }

  send_sas(FALSE);

  if (mutated_policy) {
    RestoreSoftwareSasGeneration(original_value, existed_before);
  }

  FreeLibrary(sas_module);
  result.success = true;
  return result;
}

struct PipeSecurityAttributes {
  PipeSecurityAttributes() = default;
  ~PipeSecurityAttributes() {
    if (security_descriptor_ != nullptr) {
      LocalFree(security_descriptor_);
    }
  }

  bool Initialize(const wchar_t* sddl = kCrossDeskServicePipeSddl) {
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
            sddl, SDDL_REVISION_1, &security_descriptor_, nullptr)) {
      return false;
    }

    attributes_.nLength = sizeof(attributes_);
    attributes_.lpSecurityDescriptor = security_descriptor_;
    attributes_.bInheritHandle = FALSE;
    return true;
  }

  SECURITY_ATTRIBUTES* get() { return &attributes_; }

 private:
  SECURITY_ATTRIBUTES attributes_{};
  PSECURITY_DESCRIPTOR security_descriptor_ = nullptr;
};

struct KernelObjectSecurityAttributes {
  KernelObjectSecurityAttributes() = default;
  ~KernelObjectSecurityAttributes() {
    if (security_descriptor_ != nullptr) {
      LocalFree(security_descriptor_);
    }
  }

  bool Initialize(const wchar_t* sddl = kCrossDeskPrivilegedPipeSddl) {
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
            sddl, SDDL_REVISION_1, &security_descriptor_, nullptr)) {
      return false;
    }

    attributes_.nLength = sizeof(attributes_);
    attributes_.lpSecurityDescriptor = security_descriptor_;
    attributes_.bInheritHandle = FALSE;
    return true;
  }

  SECURITY_ATTRIBUTES* get() { return &attributes_; }

 private:
  SECURITY_ATTRIBUTES attributes_{};
  PSECURITY_DESCRIPTOR security_descriptor_ = nullptr;
};

}  // namespace

CrossDeskServiceHost* CrossDeskServiceHost::instance_ = nullptr;

CrossDeskServiceHost::CrossDeskServiceHost() { InitializeServiceLogger(); }

CrossDeskServiceHost::~CrossDeskServiceHost() { ShutdownRuntime(); }

void WINAPI CrossDeskServiceHost::ServiceMain([[maybe_unused]] DWORD argc,
                                              [[maybe_unused]] LPWSTR* argv) {
  if (instance_ != nullptr) {
    instance_->RunServiceLoop(true);
  }
}

BOOL WINAPI CrossDeskServiceHost::ConsoleControlHandler(DWORD control_type) {
  if (instance_ == nullptr) {
    return FALSE;
  }

  switch (control_type) {
    case CTRL_C_EVENT:
    case CTRL_BREAK_EVENT:
    case CTRL_CLOSE_EVENT:
    case CTRL_SHUTDOWN_EVENT:
      instance_->RequestStop();
      return TRUE;
    default:
      return FALSE;
  }
}

DWORD WINAPI CrossDeskServiceHost::ServiceControlHandler(
    DWORD control, DWORD event_type, LPVOID event_data,
    [[maybe_unused]] LPVOID context) {
  if (instance_ == nullptr) {
    return ERROR_CALL_NOT_IMPLEMENTED;
  }

  switch (control) {
    case SERVICE_CONTROL_INTERROGATE:
      instance_->ReportServiceStatus(instance_->service_status_.dwCurrentState,
                                     NO_ERROR, 0);
      return NO_ERROR;
    case SERVICE_CONTROL_STOP:
    case SERVICE_CONTROL_SHUTDOWN:
      instance_->ReportServiceStatus(SERVICE_STOP_PENDING, NO_ERROR, 20000);
      instance_->RequestStop();
      return NO_ERROR;
    case SERVICE_CONTROL_SESSIONCHANGE: {
      DWORD session_id = 0xFFFFFFFF;
      if (event_data != nullptr) {
        auto* session = reinterpret_cast<WTSSESSION_NOTIFICATION*>(event_data);
        session_id = session->dwSessionId;
      }
      instance_->RecordSessionEvent(event_type, session_id);
      return NO_ERROR;
    }
    default:
      return ERROR_CALL_NOT_IMPLEMENTED;
  }
}

int CrossDeskServiceHost::RunAsService() {
  instance_ = this;

  SERVICE_TABLE_ENTRYW service_table[] = {
      {const_cast<LPWSTR>(kCrossDeskServiceName),
       &CrossDeskServiceHost::ServiceMain},
      {nullptr, nullptr}};

  if (!StartServiceCtrlDispatcherW(service_table)) {
    DWORD error = GetLastError();
    LOG_ERROR("StartServiceCtrlDispatcherW failed, error={}", error);
    return static_cast<int>(error);
  }

  return 0;
}

int CrossDeskServiceHost::RunInConsole() {
  instance_ = this;
  return RunServiceLoop(false);
}

int CrossDeskServiceHost::InitializeRuntime() {
  // Draw fresh CSPRNG input markers for this service lifetime before serving IPC.
  (void)GetInjectedKeyboardInputMarker();
  LogAndConsumeLastServiceUpdateResult();
  if (IsUnattendedEnabled()) {
    std::string directory_diagnostic;
    bool directory_repaired = false;
    if (!PrepareUnattendedDirectoryForService(&directory_diagnostic,
                                              &directory_repaired)) {
      LOG_ERROR("Cannot prepare the protected machine identity directory: {}",
                directory_diagnostic);
    } else if (directory_repaired) {
      LOG_WARN("Repaired machine identity directory permissions: {}",
               directory_diagnostic);
    }
  }
  stop_event_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  if (stop_event_ == nullptr) {
    DWORD error = GetLastError();
    LOG_ERROR("CreateEventW failed, error={}", error);
    return static_cast<int>(error);
  }

  GUID lifetime_id{};
  wchar_t lifetime_guid[40]{};
  if (FAILED(CoCreateGuid(&lifetime_id)) ||
      !StringFromGUID2(lifetime_id, lifetime_guid, 40))
    return ERROR_GEN_FAILURE;
  lifetime_mutex_name_ =
      L"Global\\CrossDeckServiceLifetime-" + std::wstring(lifetime_guid);
  PSECURITY_DESCRIPTOR lifetime_descriptor = nullptr;
  if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
          L"D:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;0x00100000;;;AU)", SDDL_REVISION_1,
          &lifetime_descriptor, nullptr))
    return static_cast<int>(GetLastError());
  SECURITY_ATTRIBUTES lifetime_attributes{sizeof(SECURITY_ATTRIBUTES),
                                          lifetime_descriptor, FALSE};
  // Owned by this service-main thread until every child has been stopped.
  lifetime_mutex_ =
      CreateMutexW(&lifetime_attributes, TRUE, lifetime_mutex_name_.c_str());
  const DWORD lifetime_error = GetLastError();
  LocalFree(lifetime_descriptor);
  if (!lifetime_mutex_ || lifetime_error == ERROR_ALREADY_EXISTS)
    return ERROR_INVALID_HANDLE;

  started_at_tick_ = GetTickCount64();
  session_state_event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  if (!session_state_event_) return static_cast<int>(GetLastError());
  last_sas_tick_ = 0;
  active_session_id_ = WTSGetActiveConsoleSessionId();
  // A service started inside an existing RDP login may not receive its earlier
  // remote-connect notification. Seed currently identifiable RDP sessions.
  PWTS_SESSION_INFOW sessions = nullptr;
  DWORD session_count = 0;
  if (WTSEnumerateSessionsW(WTS_CURRENT_SERVER_HANDLE, 0, 1, &sessions, &session_count)) {
    for (DWORD index = 0; index < session_count; ++index) {
      LPWSTR protocol = nullptr;
      DWORD bytes = 0;
      if (WTSQuerySessionInformationW(WTS_CURRENT_SERVER_HANDLE, sessions[index].SessionId,
                                     WTSClientProtocolType, &protocol, &bytes)) {
        if (protocol && bytes >= sizeof(USHORT) &&
            *reinterpret_cast<USHORT*>(protocol) == 2)
          rdp_sessions_.insert(sessions[index].SessionId);
        WTSFreeMemory(protocol);
      }
    }
    WTSFreeMemory(sessions);
  }
  process_session_id_ = 0xFFFFFFFF;
  input_desktop_error_code_ = 0;
  session_helper_process_id_ = 0;
  session_helper_session_id_ = 0xFFFFFFFF;
  session_helper_exit_code_ = 0;
  session_helper_last_error_code_ = 0;
  session_helper_status_error_code_ = 0;
  session_helper_report_session_id_ = 0xFFFFFFFF;
  session_helper_report_process_id_ = 0;
  session_helper_report_input_desktop_error_code_ = 0;
  secure_input_helper_process_id_ = 0;
  secure_input_helper_session_id_ = 0xFFFFFFFF;
  secure_input_helper_exit_code_ = 0;
  secure_input_helper_last_error_code_ = 0;
  session_locked_ = false;
  logon_ui_visible_ = false;
  consent_ui_visible_ = false;
  prelogin_ = false;
  secure_desktop_active_ = false;
  input_desktop_available_ = false;
  session_helper_running_ = false;
  session_helper_status_ok_ = false;
  session_helper_report_input_desktop_available_ = false;
  session_helper_report_lock_app_visible_ = false;
  session_helper_report_logon_ui_visible_ = false;
  session_helper_report_consent_ui_visible_ = false;
  session_helper_report_ui_processes_complete_ = false;
  session_helper_report_secure_desktop_active_ = false;
  session_helper_report_credential_ui_visible_ = false;
  session_helper_report_unlock_ui_visible_ = false;
  secure_input_helper_running_ = false;
  sas_secure_desktop_seen_ = false;
  last_sas_error_code_ = 0;
  last_sas_success_ = false;
  session_helper_started_at_tick_ = 0;
  session_helper_report_state_age_ms_ = 0;
  session_helper_report_uptime_ms_ = 0;
  secure_input_helper_started_at_tick_ = 0;
  user_desktop_input_until_tick_ = 0;
  sas_secure_desktop_until_tick_ = 0;
  session_helper_process_handle_ = nullptr;
  session_helper_stop_event_ = nullptr;
  secure_input_helper_process_handle_ = nullptr;
  secure_input_helper_stop_event_ = nullptr;
  input_desktop_name_.clear();
  last_sas_error_.clear();
  session_helper_last_error_.clear();
  session_helper_status_error_.clear();
  session_helper_report_input_desktop_.clear();
  session_helper_report_interactive_stage_.clear();
  secure_input_helper_last_error_.clear();
  secure_input_helper_interactive_stage_.clear();
  secure_input_helper_interactive_desktop_.clear();
  last_session_event_type_ = 0;
  last_session_event_session_id_ = active_session_id_;
  RefreshSessionState();
  EnsureSessionHelper();
  session_state_thread_ = std::thread(&CrossDeskServiceHost::SessionStateLoop, this);
  ipc_thread_ = std::thread(&CrossDeskServiceHost::IpcServerLoop, this);
  if (!console_mode_) {
    client_process_monitor_thread_ =
        std::thread(&CrossDeskServiceHost::ClientProcessMonitorLoop, this);
  }
  LOG_INFO("CrossDeck service runtime initialized, session_id={}",
           active_session_id_);
  return 0;
}

void CrossDeskServiceHost::ShutdownRuntime() {
  if (stop_event_ != nullptr) {
    SetEvent(stop_event_);
  }

  if (client_process_monitor_thread_.joinable()) {
    client_process_monitor_thread_.join();
  }
  StopUnattendedHost();

  if (ipc_thread_.joinable()) {
    ipc_thread_.join();
  }
  StopPinUnlockWorker();
  privacy_uiaccess_launcher_.Shutdown();
  {
    std::lock_guard<std::mutex> lock(service_update_mutex_);
    // Never terminate an in-flight --service-update updater here: it stops
    // CrossDeckService itself before running the silent NSIS installer.
    if (service_update_process_handle_ != nullptr) {
      CloseHandle(service_update_process_handle_);
      service_update_process_handle_ = nullptr;
      service_update_process_id_ = 0;
    }
  }
  if (session_state_thread_.joinable()) session_state_thread_.join();
  StopSecureInputHelper();
  StopSessionHelper();
  if (session_state_event_) {
    CloseHandle(session_state_event_);
    session_state_event_ = nullptr;
  }
  if (lifetime_mutex_) {
    ReleaseMutex(lifetime_mutex_);
    CloseHandle(lifetime_mutex_);
    lifetime_mutex_ = nullptr;
  }

  if (stop_event_ != nullptr) {
    CloseHandle(stop_event_);
    stop_event_ = nullptr;
  }
}

void CrossDeskServiceHost::RequestStop() {
  if (stop_event_ != nullptr) {
    SetEvent(stop_event_);
  }
}

void CrossDeskServiceHost::ClientProcessMonitorLoop() {
  const ULONGLONG monitor_started_at = GetTickCount64();
  uint64_t logoff_generation = unattended_logoff_generation_.load();
  ClientProcess client(nullptr, CloseHandle);

  while (stop_event_ != nullptr) {
    DWORD wait_result =
        WaitForSingleObject(stop_event_, kCrossDeskClientMonitorIntervalMs);
    if (wait_result == WAIT_OBJECT_0) {
      return;
    }
    if (wait_result != WAIT_TIMEOUT) {
      continue;
    }

    const bool enabled = IsUnattendedEnabled();
    const uint64_t generation = unattended_logoff_generation_.load();
    if (generation != logoff_generation) {
      logoff_generation = generation;
      StopUnattendedHost();
      // Windows may destroy/recreate Default during logoff, even when the
      // numeric console session ID does not change. Rebind on the next tick.
      continue;
    }
    if (unattended_process_ &&
        WaitForSingleObject(unattended_process_, 0) != WAIT_TIMEOUT) {
      StopUnattendedHost();
    }
    if (unattended_process_) {
      // The manual-reset suspend event takes priority. Leave any heartbeat
      // queued until Windows lets the host run again.
      const HANDLE activity[] = {unattended_suspended_, unattended_heartbeat_};
      const DWORD signal = WaitForMultipleObjects(2, activity, FALSE, 0);
      const bool progressed = signal == WAIT_OBJECT_0 + 1;
      if (signal != WAIT_OBJECT_0 &&
          unattended_health_.Expired(progressed, kCrossDeskClientMonitorIntervalMs)) {
        const DWORD pid = GetProcessId(unattended_process_);
        // The host can suspend or resume while the legacy status file is read.
        if (HasRecentHostStatus(pid, unattended_session_) ||
            WaitForMultipleObjects(2, activity, FALSE, 0) != WAIT_TIMEOUT) {
          unattended_health_.Expired(true, kCrossDeskClientMonitorIntervalMs);
        } else {
          LOG_WARN("Unattended host main loop stopped responding; restarting pid={}", pid);
          StopUnattendedHost();
        }
      }
    }
    const DWORD console_session = WTSGetActiveConsoleSessionId();
    bool standalone_gui = false;
    const bool gui_present = SharedHostIdentity::GuiPresent(&standalone_gui);
    const auto action =
        UnattendedAction(!standalone_gui && (enabled || gui_present) &&
                             SharedHostIdentity::Configured(), console_session,
                         unattended_process_ != nullptr, unattended_session_);
    if (action == UnattendedProcessAction::stop) StopUnattendedHost();
    if (action == UnattendedProcessAction::start) {
      if (!LaunchUnattendedHost(console_session)) {
        // Boot can precede creation of WinSta0 or network availability.
        WaitForSingleObject(stop_event_, 4000);
      }
    }
    // An enabled host is independent of the GUI. A validated GUI owner
    // already proves liveness, so only clients without a marker need discovery.
    if (enabled || gui_present) {
      client.reset();
      continue;
    }

    if (GetTickCount64() - monitor_started_at <
        kCrossDeskClientMonitorStartupGraceMs) {
      continue;
    }

    if (HasRunningCrossDeskClientProcess(client)) {
      continue;
    }

    LOG_INFO("No CrossDeck client process detected, stopping service");
    RequestStop();
    return;
  }
}

bool CrossDeskServiceHost::LaunchUnattendedHost(DWORD session_id) {
  std::string directory_diagnostic;
  bool directory_repaired = false;
  if (!IsLocalSystemProcess() ||
      !RepairUnattendedDirectory(false, &directory_diagnostic,
                                 &directory_repaired)) {
    LOG_ERROR(
        "Unattended host requires SYSTEM and a private machine profile: {}",
        directory_diagnostic.empty() ? "not running as SYSTEM"
                                     : directory_diagnostic);
    return false;
  }
  if (directory_repaired) {
    LOG_WARN(
        "Repaired machine identity directory permissions before host launch: {}",
        directory_diagnostic);
  }
  const auto executable = platform::SiblingExecutablePath(L"CrossDeck.exe");
  if (executable.empty()) {
    LOG_ERROR("Cannot resolve the unattended host next to the running service");
    return false;
  }
  GUID nonce{};
  wchar_t guid[40]{};
  if (FAILED(CoCreateGuid(&nonce)) || !StringFromGUID2(nonce, guid, 40))
    return false;
  const std::wstring event_name =
      L"Global\\CrossDeckUnattendedStop-" + std::wstring(guid);
  PSECURITY_DESCRIPTOR descriptor = nullptr;
  if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
          L"D:P(A;;GA;;;SY)", SDDL_REVISION_1, &descriptor, nullptr))
    return false;
  SECURITY_ATTRIBUTES attributes{sizeof(SECURITY_ATTRIBUTES), descriptor,
                                 FALSE};
  HANDLE event = CreateEventW(&attributes, TRUE, FALSE, event_name.c_str());
  const DWORD event_error = GetLastError();
  HANDLE heartbeat = CreateEventW(&attributes, FALSE, FALSE,
                                  (event_name + L".heartbeat").c_str());
  const DWORD heartbeat_error = GetLastError();
  HANDLE suspended = CreateEventW(&attributes, TRUE, FALSE,
                                  (event_name + L".suspended").c_str());
  const DWORD suspended_error = GetLastError();
  LocalFree(descriptor);
  if (!event || event_error == ERROR_ALREADY_EXISTS ||
      !heartbeat || heartbeat_error == ERROR_ALREADY_EXISTS ||
      !suspended || suspended_error == ERROR_ALREADY_EXISTS) {
    if (suspended) CloseHandle(suspended);
    if (heartbeat) CloseHandle(heartbeat);
    if (event) CloseHandle(event);
    return false;
  }
  HANDLE token = nullptr;
  DWORD error = 0;
  ScopedEnvironmentBlock environment;
  PROCESS_INFORMATION process{};
  STARTUPINFOW startup{};
  startup.cb = sizeof(startup);
  wchar_t desktop[] = L"winsta0\\default";
  startup.lpDesktop = desktop;
  std::wstring command = QuoteWindowsArgument(executable.wstring()) +
                         L" --unattended-host " +
                         QuoteWindowsArgument(event_name) + L" " +
                         QuoteWindowsArgument(lifetime_mutex_name_);
  bool created = false;
  if (CreateSessionSystemToken(session_id, &token, &error)) {
    if (CreateEnvironmentBlock(&environment.environment, token, FALSE)) {
      created = CreateProcessAsUserW(
                    token, executable.c_str(), command.data(), nullptr, nullptr,
                    FALSE, CREATE_UNICODE_ENVIRONMENT | CREATE_NO_WINDOW,
                    environment.environment, executable.parent_path().c_str(),
                    &startup, &process) != FALSE;
    }
    error = created ? ERROR_SUCCESS : GetLastError();
    CloseHandle(token);
  }
  if (process.hThread) CloseHandle(process.hThread);
  if (!created) {
    CloseHandle(suspended);
    CloseHandle(heartbeat);
    CloseHandle(event);
    LOG_WARN("Unattended host launch failed: session={}, error={}", session_id,
             error);
    return false;
  }
  unattended_process_ = process.hProcess;
  unattended_process_id_ = process.dwProcessId;
  unattended_stop_event_ = event;
  unattended_heartbeat_ = heartbeat;
  unattended_suspended_ = suspended;
  unattended_health_ = {};
  unattended_session_ = session_id;
  LOG_INFO("Unattended host started: session={}, pid={}", session_id,
           process.dwProcessId);
  return true;
}

void CrossDeskServiceHost::StopUnattendedHost() {
  unattended_process_id_ = 0;
  if (unattended_stop_event_) SetEvent(unattended_stop_event_);
  if (unattended_process_) WaitForSingleObject(unattended_process_, 5000);
  if (unattended_process_ &&
      WaitForSingleObject(unattended_process_, 0) == WAIT_TIMEOUT)
    TerminateProcess(unattended_process_, ERROR_PROCESS_ABORTED);
  if (unattended_process_) {
    // Do not start another instance until the previous identity has exited.
    WaitForSingleObject(unattended_process_, INFINITE);
    CloseHandle(unattended_process_);
  }
  if (unattended_heartbeat_) CloseHandle(unattended_heartbeat_);
  if (unattended_suspended_) CloseHandle(unattended_suspended_);
  unattended_suspended_ = nullptr;
  unattended_heartbeat_ = nullptr;
  if (unattended_stop_event_) CloseHandle(unattended_stop_event_);
  unattended_process_ = unattended_stop_event_ = nullptr;
  unattended_session_ = 0xFFFFFFFF;
}

void CrossDeskServiceHost::ReportServiceStatus(DWORD current_state,
                                               DWORD win32_exit_code,
                                               DWORD wait_hint) {
  if (status_handle_ == nullptr) {
    return;
  }

  service_status_.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
  service_status_.dwCurrentState = current_state;
  service_status_.dwWin32ExitCode = win32_exit_code;
  service_status_.dwWaitHint = wait_hint;
  service_status_.dwControlsAccepted =
      current_state == SERVICE_RUNNING
          ? (SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN |
             SERVICE_ACCEPT_SESSIONCHANGE)
          : 0;
  SetServiceStatus(status_handle_, &service_status_);
}

int CrossDeskServiceHost::RunServiceLoop(bool as_service) {
  console_mode_ = !as_service;

  if (as_service) {
    status_handle_ = RegisterServiceCtrlHandlerExW(
        kCrossDeskServiceName, &CrossDeskServiceHost::ServiceControlHandler,
        this);
    if (status_handle_ == nullptr) {
      DWORD error = GetLastError();
      LOG_ERROR("RegisterServiceCtrlHandlerExW failed, error={}", error);
      return static_cast<int>(error);
    }
    ReportServiceStatus(SERVICE_START_PENDING, NO_ERROR, 3000);
  }

  int init_error = InitializeRuntime();
  if (init_error != 0) {
    if (as_service) {
      ReportServiceStatus(SERVICE_STOPPED, static_cast<DWORD>(init_error), 0);
    }
    return init_error;
  }

  if (as_service) {
    ReportServiceStatus(SERVICE_RUNNING, NO_ERROR, 0);
  }

  if (console_mode_) {
    SetConsoleCtrlHandler(&CrossDeskServiceHost::ConsoleControlHandler, TRUE);
    std::cout << "CrossDeck service running in console mode. Press "
                 "Ctrl+C to stop."
              << std::endl;
  }

  WaitForSingleObject(stop_event_, INFINITE);

  if (as_service) {
    ReportServiceStatus(SERVICE_STOP_PENDING, NO_ERROR, 20000);
  }

  ShutdownRuntime();

  if (console_mode_) {
    SetConsoleCtrlHandler(&CrossDeskServiceHost::ConsoleControlHandler, FALSE);
  }

  if (as_service) {
    ReportServiceStatus(SERVICE_STOPPED, NO_ERROR, 0);
  }

  return 0;
}

void CrossDeskServiceHost::IpcServerLoop() {
  PipeSecurityAttributes security_attributes;
  if (!security_attributes.Initialize(kCrossDeskServicePipeSddl)) {
    LOG_ERROR("Pipe security initialization failed, error={}", GetLastError());
    return;
  }
  SECURITY_ATTRIBUTES* pipe_attributes = security_attributes.get();

  HANDLE pipe = INVALID_HANDLE_VALUE;
  pipe_deadline_detail::Handle event{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
  if (!event.value) {
    LOG_ERROR("CreateEventW for pipe failed, error={}", GetLastError());
    return;
  }
  while (stop_event_ != nullptr &&
         WaitForSingleObject(stop_event_, 0) != WAIT_OBJECT_0) {
    // Keep the name registered between requests. Recreating the only instance
    // made high-rate mouse clients observe FILE_NOT_FOUND and sleep on retries.
    if (pipe == INVALID_HANDLE_VALUE) {
      pipe = CreateNamedPipeW(
          kCrossDeskServicePipeName,
          PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED |
              FILE_FLAG_FIRST_PIPE_INSTANCE,
          PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT |
              PIPE_REJECT_REMOTE_CLIENTS,
          1, 4096, 4096, 0, pipe_attributes);
    }
    if (pipe == INVALID_HANDLE_VALUE) {
      DWORD error = GetLastError();
      LOG_ERROR("CreateNamedPipeW failed, error={}", error);
      if (error == ERROR_ACCESS_DENIED) {
        LOG_ERROR(
            "CrossDeckService pipe already exists (possible squatting); "
            "refusing to attach secondary instance");
        break;
      }
      WaitForSingleObject(stop_event_, 1000);
      continue;
    }

    OVERLAPPED overlapped{};
    overlapped.hEvent = event.value;
    ResetEvent(event.value);

    BOOL connected = ConnectNamedPipe(pipe, &overlapped);
    DWORD connect_error = connected ? ERROR_SUCCESS : GetLastError();
    if (connected) {
      SetEvent(overlapped.hEvent);
    }
    if (!connected && connect_error == ERROR_PIPE_CONNECTED) {
      SetEvent(overlapped.hEvent);
      connected = TRUE;
    }

    if (!connected && connect_error != ERROR_IO_PENDING) {
      LOG_WARN("ConnectNamedPipe failed, error={}", connect_error);
      CloseHandle(pipe);
      pipe = INVALID_HANDLE_VALUE;
      continue;
    }

    if (!connected) {
      HANDLE wait_handles[] = {stop_event_, overlapped.hEvent};
      DWORD wait_result =
          WaitForMultipleObjects(2, wait_handles, FALSE, INFINITE);
      if (wait_result != WAIT_OBJECT_0 + 1) {
        CancelIoEx(pipe, &overlapped);
        DWORD ignored = 0;
        GetOverlappedResult(pipe, &overlapped, &ignored, TRUE);
        break;
      }
    }

    char buffer[kSecureInputCommandBufferBytes] = {0};
    DWORD bytes_read = 0;
    DWORD transfer_error = ERROR_SUCCESS;
    struct BufferZeroGuard {
      char* ptr;
      DWORD* len;
      ~BufferZeroGuard() {
        if (ptr != nullptr && len != nullptr && *len > 0) {
          SecureZeroMemory(ptr, *len);
        }
      }
    } buffer_guard{buffer, &bytes_read};
    if (pipe_deadline_detail::Transfer(
            pipe, overlapped.hEvent, false, buffer, sizeof(buffer) - 1,
            GetTickCount64() + 1000, &bytes_read, &transfer_error) &&
        bytes_read > 0) {
      ScopedZeroString command;
      command.value.assign(buffer, buffer + bytes_read);
      SecureZeroMemory(buffer, bytes_read);
      bytes_read = 0;
      ULONG client_session_id = 0xFFFFFFFF;
      // Obtain identity from Windows, never from caller-supplied JSON. A GUI
      // left in an RDP session must not control a different console session.
      const std::string response =
          GetNamedPipeClientSessionId(pipe, &client_session_id)
              ? HandleIpcCommand(command.value, client_session_id, pipe)
              : BuildErrorJson("client_session_query_failed", GetLastError());
      command.Zero();
      DWORD bytes_written = 0;
      if (pipe_deadline_detail::Transfer(
              pipe, overlapped.hEvent, true, const_cast<char*>(response.data()),
              static_cast<DWORD>(response.size()), GetTickCount64() + 1000,
              &bytes_written, &transfer_error)) {
        FlushFileBuffers(pipe);
      }
    }

    DisconnectNamedPipe(pipe);
  }
  if (pipe != INVALID_HANDLE_VALUE) CloseHandle(pipe);
}

std::optional<uint64_t> CrossDeskServiceHost::RefreshSessionState() {
  // Requests can use a recent sample while the worker queries WTS.
  const ULONGLONG probe_started = GetTickCount64();
  uint64_t generation = 0;
  {
    std::lock_guard lock(state_mutex_);
    generation = session_state_generation_;
  }
  const DWORD session = WTSGetActiveConsoleSessionId();
  DWORD process_session = 0xFFFFFFFF;
  ProcessIdToSessionId(GetCurrentProcessId(), &process_session);
  const InputDesktopInfo desktop = GetInputDesktopInfo();
  std::wstring username;
  const bool prelogin = !GetSessionUserName(session, &username) || username.empty();
  bool locked = false;
  const bool lock_known = QuerySessionLockState(session, &locked);

  std::lock_guard<std::mutex> lock(state_mutex_);
  if (generation != session_state_generation_ ||
      session != WTSGetActiveConsoleSessionId()) return std::nullopt;
  const DWORD previous_session_id = active_session_id_;
  active_session_id_ = session;
  if (active_session_id_ != previous_session_id) {
    last_session_transition_tick_ = probe_started;
    session_lock_state_known_ = false;
    ResetSessionHelperReportedStateLocked("session_changed", 0);
    sas_secure_desktop_until_tick_ = 0;
    sas_secure_desktop_seen_ = false;
    user_desktop_input_until_tick_ = 0;
  }
  process_session_id_ = process_session;
  input_desktop_available_ = desktop.available;
  input_desktop_error_code_ = desktop.error_code;
  input_desktop_name_ = desktop.name;
  secure_desktop_active_ =
      _stricmp(input_desktop_name_.c_str(), "Winlogon") == 0;

  session_username_ = WideToUtf8(username);
  prelogin_ = prelogin;
  if (lock_known) {
    if (session_lock_state_known_ && session_locked_ != locked) {
      last_session_transition_tick_ = probe_started;
      ResetSessionHelperReportedStateLocked("lock_state_changed", 0);
    }
    session_locked_ = locked;
    session_lock_state_known_ = true;
  } else if (last_session_event_session_id_ == session &&
             last_session_event_type_ == WTS_SESSION_LOCK) {
    session_locked_ = true;
    session_lock_state_known_ = true;
  } else if (last_session_event_session_id_ == session &&
             (last_session_event_type_ == WTS_SESSION_UNLOCK ||
              last_session_event_type_ == WTS_SESSION_LOGON)) {
    session_locked_ = false;
    session_lock_state_known_ = true;
  } else {
    session_lock_state_known_ = false;
  }
  return generation;
}

void CrossDeskServiceHost::ResetSessionHelperReportedStateLocked(
    const char* error, DWORD error_code) {
  session_helper_status_ok_ = false;
  session_helper_status_error_ = error != nullptr ? error : "";
  session_helper_status_error_code_ = error_code;
  session_helper_report_session_id_ = 0xFFFFFFFF;
  session_helper_report_process_id_ = 0;
  session_helper_report_session_locked_ = false;
  session_helper_report_input_desktop_available_ = false;
  session_helper_report_input_desktop_error_code_ = 0;
  session_helper_report_input_desktop_.clear();
  session_helper_report_lock_app_visible_ = false;
  session_helper_report_logon_ui_visible_ = false;
  session_helper_report_consent_ui_visible_ = false;
  session_helper_report_ui_processes_complete_ = false;
  session_helper_report_secure_desktop_active_ = false;
  session_helper_report_credential_ui_visible_ = false;
  session_helper_report_unlock_ui_visible_ = false;
  session_helper_report_interactive_stage_.clear();
  session_helper_report_state_age_ms_ = 0;
  session_helper_report_uptime_ms_ = 0;
}

bool CrossDeskServiceHost::GetEffectiveSessionLockedLocked() const {
  return session_lock_state_known_ || !session_helper_status_ok_
             ? session_locked_ : session_helper_report_session_locked_;
}

bool CrossDeskServiceHost::IsHelperReportingLockScreenLocked() const {
  return session_helper_report_lock_app_visible_ ||
         session_helper_report_interactive_stage_ == "lock-screen";
}

bool CrossDeskServiceHost::HasSecureInputUiLocked() const {
  const bool service_host_credential_ui_visible =
      !session_helper_status_ok_ &&
      IsCredentialUiVisible(prelogin_, session_locked_, logon_ui_visible_,
                            consent_ui_visible_,
                            input_desktop_available_,
                            secure_desktop_active_);
  return IsSasSecureDesktopGraceActiveLocked() || prelogin_ ||
         secure_desktop_active_ || service_host_credential_ui_visible ||
         session_helper_report_consent_ui_visible_ ||
         session_helper_report_credential_ui_visible_ ||
         session_helper_report_secure_desktop_active_ ||
         session_helper_report_unlock_ui_visible_ ||
         session_helper_report_interactive_stage_ == "credential-ui" ||
         session_helper_report_interactive_stage_ == "secure-desktop";
}

void CrossDeskServiceHost::UpdateSasSecureDesktopGraceLocked(
    const std::string& observed_stage) {
  if (sas_secure_desktop_until_tick_ == 0) {
    sas_secure_desktop_seen_ = false;
    return;
  }

  if (observed_stage == "credential-ui" || observed_stage == "secure-desktop" ||
      observed_stage == "lock-screen") {
    sas_secure_desktop_seen_ = true;
    return;
  }

  if (sas_secure_desktop_seen_ && observed_stage == "user-desktop") {
    sas_secure_desktop_until_tick_ = 0;
    sas_secure_desktop_seen_ = false;
  }
}

bool CrossDeskServiceHost::IsSasSecureDesktopGraceActiveLocked() const {
  return last_sas_success_ && sas_secure_desktop_until_tick_ != 0 &&
         GetTickCount64() < sas_secure_desktop_until_tick_;
}

bool CrossDeskServiceHost::ShouldKeepSecureInputHelperLocked(
    DWORD target_session_id) const {
  if (target_session_id == 0xFFFFFFFF) {
    return false;
  }

  return pin_unlock_helper_in_use_.load(std::memory_order_acquire) > 0 ||
         HasSecureInputUiLocked() || GetEffectiveSessionLockedLocked() ||
         GetTickCount64() < user_desktop_input_until_tick_;
}

std::string CrossDeskServiceHost::ResolveInteractiveStageLocked() const {
  // Session 0's input desktop cannot describe a console that has no user
  // helper yet. Pre-login must always use the SYSTEM secure-desktop path.
  if (prelogin_) return "credential-ui";
  if (IsSasSecureDesktopGraceActiveLocked() &&
      (session_helper_report_interactive_stage_.empty() ||
       session_helper_report_interactive_stage_ == "user-desktop")) {
    return "secure-desktop";
  }

  if (!session_helper_report_interactive_stage_.empty()) {
    return session_helper_report_interactive_stage_;
  }

  // A lock notification can precede LockApp's first helper sample. The SYSTEM
  // helper binds the actual input desktop on each operation.
  if (GetEffectiveSessionLockedLocked()) return "secure-desktop";

  const bool service_host_credential_ui_visible =
      IsCredentialUiVisible(prelogin_, session_locked_, logon_ui_visible_,
                            consent_ui_visible_,
                            input_desktop_available_,
                            secure_desktop_active_);
  return DetermineInteractiveStage(
      IsHelperReportingLockScreenLocked(),
      session_helper_report_credential_ui_visible_ ||
          service_host_credential_ui_visible,
      session_helper_report_secure_desktop_active_ || secure_desktop_active_);
}

std::string CrossDeskServiceHost::ResolveInteractiveDesktopLocked(
    const std::string& interactive_stage) const {
  if (prelogin_) return "Winlogon";
  if (session_helper_status_ok_ &&
      session_helper_report_input_desktop_available_ &&
      !session_helper_report_input_desktop_.empty() &&
      (IsSecureDesktopInteractionRequired(interactive_stage) ||
       session_helper_report_consent_ui_visible_)) {
    return session_helper_report_input_desktop_;
  }

  if (interactive_stage == "lock-screen") {
    return "Default";
  }

  if (interactive_stage == "user-desktop") {
    return "Default";
  }

  if (input_desktop_available_ && !input_desktop_name_.empty() &&
      (interactive_stage == "credential-ui" || consent_ui_visible_)) {
    return input_desktop_name_;
  }

  if (interactive_stage == "credential-ui" ||
      interactive_stage == "secure-desktop") {
    return "Winlogon";
  }

  return "";
}

std::wstring CrossDeskServiceHost::GetSessionHelperPath() const {
  return platform::SiblingExecutablePath(L"crossdeck_session_helper.exe").wstring();
}

std::wstring CrossDeskServiceHost::GetSessionHelperStopEventName(
    DWORD session_id) const {
  return L"Global\\CrossDeckSessionHelperStop-" + std::to_wstring(session_id);
}

std::wstring CrossDeskServiceHost::GetSecureInputHelperPath() const {
  return GetSessionHelperPath();
}

std::wstring CrossDeskServiceHost::GetSecureInputHelperStopEventName(
    DWORD session_id) const {
  return L"Global\\CrossDeckSecureInputHelperStop-" +
         std::to_wstring(session_id);
}

void CrossDeskServiceHost::ReapSessionHelper() {
  HANDLE process_handle = nullptr;
  HANDLE stop_event_handle = nullptr;
  DWORD exit_code = 0;

  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    if (session_helper_process_handle_ == nullptr) {
      return;
    }

    DWORD wait_result = WaitForSingleObject(session_helper_process_handle_, 0);
    if (wait_result != WAIT_OBJECT_0) {
      session_helper_running_ = true;
      return;
    }

    GetExitCodeProcess(session_helper_process_handle_, &exit_code);
    process_handle = session_helper_process_handle_;
    stop_event_handle = session_helper_stop_event_;
    session_helper_process_handle_ = nullptr;
    session_helper_stop_event_ = nullptr;
    session_helper_running_ = false;
    session_helper_process_id_ = 0;
    session_helper_exit_code_ = exit_code;
    session_helper_started_at_tick_ = 0;
    session_helper_pipe_name_.clear();
  }

  if (process_handle != nullptr) {
    CloseHandle(process_handle);
  }
  if (stop_event_handle != nullptr) {
    CloseHandle(stop_event_handle);
  }
}

void CrossDeskServiceHost::ReapSecureInputHelper() {
  HANDLE process_handle = nullptr;
  HANDLE stop_event_handle = nullptr;
  DWORD exit_code = 0;

  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    if (secure_input_helper_process_handle_ == nullptr) {
      return;
    }

    DWORD wait_result =
        WaitForSingleObject(secure_input_helper_process_handle_, 0);
    if (wait_result != WAIT_OBJECT_0) {
      secure_input_helper_running_ = true;
      return;
    }

    GetExitCodeProcess(secure_input_helper_process_handle_, &exit_code);
    process_handle = secure_input_helper_process_handle_;
    stop_event_handle = secure_input_helper_stop_event_;
    secure_input_helper_process_handle_ = nullptr;
    secure_input_helper_stop_event_ = nullptr;
    secure_input_helper_running_ = false;
    secure_input_helper_process_id_ = 0;
    secure_input_helper_exit_code_ = exit_code;
    secure_input_helper_started_at_tick_ = 0;
    secure_input_helper_interactive_stage_.clear();
    secure_input_helper_interactive_desktop_.clear();
    secure_input_helper_pipe_name_.clear();
  }

  if (process_handle != nullptr) {
    CloseHandle(process_handle);
  }
  if (stop_event_handle != nullptr) {
    CloseHandle(stop_event_handle);
  }
}

void CrossDeskServiceHost::StopSessionHelper() {
  HANDLE process_handle = nullptr;
  HANDLE stop_event_handle = nullptr;

  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    process_handle = session_helper_process_handle_;
    stop_event_handle = session_helper_stop_event_;
    session_helper_process_handle_ = nullptr;
    session_helper_stop_event_ = nullptr;
    session_helper_running_ = false;
    session_helper_process_id_ = 0;
    session_helper_started_at_tick_ = 0;
    session_helper_pipe_name_.clear();
    ResetSessionHelperReportedStateLocked(nullptr, 0);
  }

  if (stop_event_handle != nullptr) {
    SetEvent(stop_event_handle);
  }

  if (process_handle != nullptr) {
    if (WaitForSingleObject(process_handle, 3000) == WAIT_TIMEOUT) {
      TerminateProcess(process_handle, ERROR_PROCESS_ABORTED);
      WaitForSingleObject(process_handle, 1000);
    }
  }

  if (process_handle != nullptr) {
    CloseHandle(process_handle);
  }
  if (stop_event_handle != nullptr) {
    CloseHandle(stop_event_handle);
  }
}

void CrossDeskServiceHost::StopSecureInputHelper() {
  HANDLE process_handle = nullptr;
  HANDLE stop_event_handle = nullptr;

  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    process_handle = secure_input_helper_process_handle_;
    stop_event_handle = secure_input_helper_stop_event_;
    secure_input_helper_process_handle_ = nullptr;
    secure_input_helper_stop_event_ = nullptr;
    secure_input_helper_running_ = false;
    secure_input_helper_process_id_ = 0;
    secure_input_helper_started_at_tick_ = 0;
    secure_input_helper_interactive_stage_.clear();
    secure_input_helper_interactive_desktop_.clear();
    secure_input_helper_pipe_name_.clear();
  }

  if (stop_event_handle != nullptr) {
    SetEvent(stop_event_handle);
  }

  if (process_handle != nullptr) {
    if (WaitForSingleObject(process_handle, 3000) == WAIT_TIMEOUT) {
      TerminateProcess(process_handle, ERROR_PROCESS_ABORTED);
      WaitForSingleObject(process_handle, 1000);
    }
  }

  if (process_handle != nullptr) {
    CloseHandle(process_handle);
  }
  if (stop_event_handle != nullptr) {
    CloseHandle(stop_event_handle);
  }
}

bool CrossDeskServiceHost::LaunchSessionHelper(DWORD session_id) {
  std::wstring helper_path = GetSessionHelperPath();
  if (helper_path.empty() || !std::filesystem::exists(helper_path)) {
    std::lock_guard<std::mutex> lock(state_mutex_);
    session_helper_last_error_ = "helper_binary_missing";
    session_helper_last_error_code_ = ERROR_FILE_NOT_FOUND;
    return false;
  }

  std::wstring pipe_suffix;
  if (!privacy_uiaccess_detail::CreateGuidString(&pipe_suffix)) {
    std::lock_guard<std::mutex> lock(state_mutex_);
    session_helper_last_error_ = "create_helper_pipe_guid_failed";
    session_helper_last_error_code_ = GetLastError();
    return false;
  }
  const std::wstring stop_event_name =
      GetSessionHelperStopEventName(session_id) + L"-" + pipe_suffix;
  KernelObjectSecurityAttributes event_security;
  if (!event_security.Initialize(kCrossDeskSessionHelperStopEventSddl)) {
    std::lock_guard<std::mutex> lock(state_mutex_);
    session_helper_last_error_ = "create_helper_stop_event_security_failed";
    session_helper_last_error_code_ = GetLastError();
    return false;
  }

  HANDLE stop_event_handle = CreateEventW(event_security.get(), TRUE, FALSE,
                                          stop_event_name.c_str());
  if (stop_event_handle == nullptr || GetLastError() == ERROR_ALREADY_EXISTS ||
      !VerifyKernelObjectOwnedByAdminOrSystem(stop_event_handle)) {
    const DWORD err = stop_event_handle ? ERROR_ACCESS_DENIED : GetLastError();
    if (stop_event_handle) CloseHandle(stop_event_handle);
    std::lock_guard<std::mutex> lock(state_mutex_);
    session_helper_last_error_ = "create_helper_stop_event_failed";
    session_helper_last_error_code_ = err;
    return false;
  }
  const std::wstring helper_pipe_name =
      GetCrossDeskSessionHelperPipeName(session_id, pipe_suffix);

  std::wstring command_line =
      QuoteWindowsArgument(helper_path) + L" --session-helper --session-id " +
      std::to_wstring(session_id) + L" --pipe-name " +
      QuoteWindowsArgument(helper_pipe_name) + L" --stop-event " +
      QuoteWindowsArgument(stop_event_name) + L" --service-lifetime " +
      QuoteWindowsArgument(lifetime_mutex_name_);
  std::wstring mutable_command_line = command_line;

  STARTUPINFOW startup_info{};
  startup_info.cb = sizeof(startup_info);
  startup_info.lpDesktop = const_cast<LPWSTR>(L"winsta0\\default");
  PROCESS_INFORMATION process_info{};
  BOOL created = FALSE;

  if (console_mode_ && process_session_id_ == session_id) {
    created = CreateProcessW(helper_path.c_str(), mutable_command_line.data(),
                             nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr,
                             nullptr, &startup_info, &process_info);
  } else {
    HANDLE user_token = nullptr;
    HANDLE primary_token = nullptr;
    ScopedEnvironmentBlock environment_block;

    if (!WTSQueryUserToken(session_id, &user_token)) {
      DWORD error = GetLastError();
      CloseHandle(stop_event_handle);
      std::lock_guard<std::mutex> lock(state_mutex_);
      session_helper_last_error_ = "wts_query_user_token_failed";
      session_helper_last_error_code_ = error;
      return false;
    }

    BOOL duplicated = DuplicateTokenEx(
        user_token,
        TOKEN_ASSIGN_PRIMARY | TOKEN_DUPLICATE | TOKEN_QUERY |
            TOKEN_ADJUST_DEFAULT | TOKEN_ADJUST_SESSIONID,
        nullptr, SecurityImpersonation, TokenPrimary, &primary_token);
    CloseHandle(user_token);
    if (!duplicated) {
      DWORD error = GetLastError();
      CloseHandle(stop_event_handle);
      std::lock_guard<std::mutex> lock(state_mutex_);
      session_helper_last_error_ = "duplicate_token_failed";
      session_helper_last_error_code_ = error;
      return false;
    }

    CreateEnvironmentBlock(&environment_block.environment, primary_token,
                           FALSE);
    created = CreateProcessAsUserW(
        primary_token, helper_path.c_str(), mutable_command_line.data(),
        nullptr, nullptr, FALSE, CREATE_UNICODE_ENVIRONMENT | CREATE_NO_WINDOW,
        environment_block.environment, nullptr, &startup_info, &process_info);
    DWORD error = created ? ERROR_SUCCESS : GetLastError();
    CloseHandle(primary_token);
    if (!created) {
      CloseHandle(stop_event_handle);
      std::lock_guard<std::mutex> lock(state_mutex_);
      session_helper_last_error_ = "create_process_as_user_failed";
      session_helper_last_error_code_ = error;
      return false;
    }
  }

  if (!created) {
    CloseHandle(stop_event_handle);
    LOG_ERROR("Could not launch a supervised session helper, session={}",
              session_id);
    return false;
  }

  CloseHandle(process_info.hThread);
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    session_helper_process_handle_ = process_info.hProcess;
    session_helper_stop_event_ = stop_event_handle;
    session_helper_process_id_ = process_info.dwProcessId;
    session_helper_session_id_ = session_id;
    session_helper_exit_code_ = STILL_ACTIVE;
    session_helper_last_error_code_ = 0;
    session_helper_last_error_.clear();
    session_helper_running_ = true;
    session_helper_started_at_tick_ = GetTickCount64();
    session_helper_pipe_name_ = helper_pipe_name;
  }

  LOG_INFO("Session helper started: session_id={}, pid={}", session_id,
           process_info.dwProcessId);
  return true;
}

bool CrossDeskServiceHost::LaunchSecureInputHelper(
    DWORD session_id, const std::string& interactive_stage,
    const std::string& interactive_desktop) {
  std::wstring helper_path = GetSecureInputHelperPath();
  if (helper_path.empty() || !std::filesystem::exists(helper_path)) {
    std::lock_guard<std::mutex> lock(state_mutex_);
    secure_input_helper_last_error_ = "secure_input_helper_binary_missing";
    secure_input_helper_last_error_code_ = ERROR_FILE_NOT_FOUND;
    return false;
  }

  std::wstring pipe_suffix;
  if (!privacy_uiaccess_detail::CreateGuidString(&pipe_suffix)) {
    std::lock_guard<std::mutex> lock(state_mutex_);
    secure_input_helper_last_error_ = "create_secure_input_pipe_guid_failed";
    secure_input_helper_last_error_code_ = GetLastError();
    return false;
  }
  const std::wstring stop_event_name =
      GetSecureInputHelperStopEventName(session_id) + L"-" + pipe_suffix;
  KernelObjectSecurityAttributes event_security;
  if (!event_security.Initialize(kCrossDeskPrivilegedPipeSddl)) {
    std::lock_guard<std::mutex> lock(state_mutex_);
    secure_input_helper_last_error_ =
        "create_secure_input_helper_stop_event_security_failed";
    secure_input_helper_last_error_code_ = GetLastError();
    return false;
  }

  HANDLE stop_event_handle = CreateEventW(event_security.get(), TRUE, FALSE,
                                          stop_event_name.c_str());
  if (stop_event_handle == nullptr || GetLastError() == ERROR_ALREADY_EXISTS ||
      !VerifyKernelObjectOwnedByAdminOrSystem(stop_event_handle)) {
    const DWORD err = stop_event_handle ? ERROR_ACCESS_DENIED : GetLastError();
    if (stop_event_handle) CloseHandle(stop_event_handle);
    std::lock_guard<std::mutex> lock(state_mutex_);
    secure_input_helper_last_error_ =
        "create_secure_input_helper_stop_event_failed";
    secure_input_helper_last_error_code_ = err;
    return false;
  }
  const std::wstring helper_pipe_name =
      GetCrossDeskSecureInputHelperPipeName(session_id, pipe_suffix);

  std::wstring command_line =
      QuoteWindowsArgument(helper_path) +
      L" --secure-input-helper --session-id " + std::to_wstring(session_id) +
      L" --pipe-name " + QuoteWindowsArgument(helper_pipe_name) +
      L" --stop-event " + QuoteWindowsArgument(stop_event_name) +
      L" --service-lifetime " + QuoteWindowsArgument(lifetime_mutex_name_);
  std::wstring mutable_command_line = command_line;

  STARTUPINFOW startup_info{};
  startup_info.cb = sizeof(startup_info);
  std::wstring secure_input_helper_desktop =
      SecureInputHelperDesktopForStage(interactive_stage, interactive_desktop);
  startup_info.lpDesktop =
      const_cast<LPWSTR>(secure_input_helper_desktop.c_str());
  PROCESS_INFORMATION process_info{};
  BOOL created = FALSE;

  if (console_mode_ && process_session_id_ == session_id) {
    created = CreateProcessW(helper_path.c_str(), mutable_command_line.data(),
                             nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr,
                             nullptr, &startup_info, &process_info);
  } else {
    HANDLE primary_token = nullptr;
    ScopedEnvironmentBlock environment_block;
    DWORD error = 0;
    if (!CreateSessionSystemToken(session_id, &primary_token, &error)) {
      CloseHandle(stop_event_handle);
      std::lock_guard<std::mutex> lock(state_mutex_);
      secure_input_helper_last_error_ = "create_session_system_token_failed";
      secure_input_helper_last_error_code_ = error;
      return false;
    }

    CreateEnvironmentBlock(&environment_block.environment, primary_token,
                           FALSE);
    created = CreateProcessAsUserW(
        primary_token, helper_path.c_str(), mutable_command_line.data(),
        nullptr, nullptr, FALSE, CREATE_UNICODE_ENVIRONMENT | CREATE_NO_WINDOW,
        environment_block.environment, nullptr, &startup_info, &process_info);
    error = created ? ERROR_SUCCESS : GetLastError();
    CloseHandle(primary_token);
    if (!created) {
      CloseHandle(stop_event_handle);
      std::lock_guard<std::mutex> lock(state_mutex_);
      secure_input_helper_last_error_ = "create_secure_input_helper_failed";
      secure_input_helper_last_error_code_ = error;
      return false;
    }
  }

  if (!created) {
    CloseHandle(stop_event_handle);
    LOG_ERROR("Could not launch a supervised session helper, session={}",
              session_id);
    return false;
  }

  CloseHandle(process_info.hThread);
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    secure_input_helper_process_handle_ = process_info.hProcess;
    secure_input_helper_stop_event_ = stop_event_handle;
    secure_input_helper_process_id_ = process_info.dwProcessId;
    secure_input_helper_session_id_ = session_id;
    secure_input_helper_exit_code_ = STILL_ACTIVE;
    secure_input_helper_last_error_code_ = 0;
    secure_input_helper_last_error_.clear();
    secure_input_helper_running_ = true;
    secure_input_helper_started_at_tick_ = GetTickCount64();
    secure_input_helper_interactive_stage_ = interactive_stage;
    secure_input_helper_interactive_desktop_ = interactive_desktop;
    secure_input_helper_pipe_name_ = helper_pipe_name;
  }

  LOG_INFO(
      "Secure input helper started: session_id={}, pid={}, stage='{}', "
      "interactive_desktop='{}', desktop='{}'",
      session_id, process_info.dwProcessId, interactive_stage,
      interactive_desktop, WideToUtf8(secure_input_helper_desktop));
  return true;
}

void CrossDeskServiceHost::EnsureSessionHelper() {
  ReapSessionHelper();

  DWORD target_session_id = 0xFFFFFFFF;
  bool has_active_user = false;
  bool already_running = false;

  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    target_session_id = active_session_id_;
    has_active_user = !prelogin_;
    already_running = session_helper_running_ &&
                      session_helper_session_id_ == target_session_id;
  }

  if (already_running) {
    return;
  }

  if (target_session_id == 0xFFFFFFFF || !has_active_user) {
    StopSessionHelper();
    std::lock_guard<std::mutex> lock(state_mutex_);
    session_helper_last_error_ = target_session_id == 0xFFFFFFFF
                                     ? "no_active_console_session"
                                     : "no_active_user_session";
    session_helper_last_error_code_ = 0;
    return;
  }

  StopSessionHelper();
  LaunchSessionHelper(target_session_id);
}

void CrossDeskServiceHost::RefreshSessionHelperReportedState() {
  DWORD target_session_id = 0xFFFFFFFF;
  DWORD expected_helper_pid = 0;
  std::wstring helper_pipe_name;
  bool helper_running = false;
  uint64_t generation = 0;
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    target_session_id = session_helper_session_id_;
    expected_helper_pid = session_helper_process_id_;
    helper_pipe_name = session_helper_pipe_name_;
    helper_running = session_helper_running_;
    generation = session_state_generation_;
  }

  if (!helper_running || target_session_id == 0xFFFFFFFF) {
    std::lock_guard<std::mutex> lock(state_mutex_);
    if (generation != session_state_generation_) return;
    ResetSessionHelperReportedStateLocked("helper_not_running", 0);
    return;
  }

  if (helper_pipe_name.empty()) {
    helper_pipe_name = GetCrossDeskSessionHelperPipeName(target_session_id);
  }
  std::string response = QueryNamedPipeMessage(
      helper_pipe_name, kCrossDeskSessionHelperStatusCommand, 300,
      expected_helper_pid, /*require_local_system_server=*/false);
  if (!IsJsonNestingWithinLimit(response)) {
    std::lock_guard<std::mutex> lock(state_mutex_);
    if (generation != session_state_generation_) return;
    ResetSessionHelperReportedStateLocked("invalid_helper_status_json_depth", 0);
    return;
  }
  Json json = Json::parse(response, nullptr, false);
  if (json.is_discarded() || !json.is_object()) {
    std::lock_guard<std::mutex> lock(state_mutex_);
    if (generation != session_state_generation_) return;
    ResetSessionHelperReportedStateLocked("invalid_helper_status_json", 0);
    return;
  }

  if (!json.value("ok", false)) {
    std::lock_guard<std::mutex> lock(state_mutex_);
    if (generation != session_state_generation_) return;
    const std::string error =
        json.value("error", std::string("helper_status_failed"));
    ResetSessionHelperReportedStateLocked(
        error.c_str(), json.value("code", static_cast<DWORD>(0)));
    return;
  }

  std::lock_guard<std::mutex> lock(state_mutex_);
  if (generation != session_state_generation_) return;
  if (target_session_id != active_session_id_ ||
      target_session_id != session_helper_session_id_ ||
      json.value("session_id", static_cast<DWORD>(0xFFFFFFFF)) !=
          target_session_id ||
      json.value("process_id", 0u) != session_helper_process_id_) {
    ResetSessionHelperReportedStateLocked("helper_session_mismatch", 0);
    return;
  }
  if (!IsCurrentDesktopSample(
          json.value("sample_started_tick", uint64_t{0}),
          last_session_transition_tick_, session_lock_state_known_,
          session_locked_, json.value("session_locked", false))) {
    if (session_helper_status_error_ != "stale_helper_state") {
      LOG_DEBUG("Ignoring stale helper desktop sample: sample_tick={}, "
                "transition_tick={}, helper_locked={}, session_locked={}",
                json.value("sample_started_tick", uint64_t{0}),
                last_session_transition_tick_, json.value("session_locked", false),
                session_locked_);
    }
    ResetSessionHelperReportedStateLocked("stale_helper_state", 0);
    return;
  }
  session_helper_status_ok_ = true;
  session_helper_status_error_.clear();
  session_helper_status_error_code_ = 0;
  session_helper_report_session_id_ =
      json.value("session_id", static_cast<DWORD>(0xFFFFFFFF));
  session_helper_report_process_id_ = json.value("process_id", 0u);
  session_helper_report_session_locked_ = json.value("session_locked", false);
  session_helper_report_input_desktop_available_ =
      json.value("input_desktop_available", false);
  session_helper_report_input_desktop_error_code_ =
      json.value("input_desktop_error_code", 0u);
  session_helper_report_input_desktop_ = SanitizeHelperDesktopName(
      json.value("input_desktop", std::string()));
  session_helper_report_lock_app_visible_ =
      json.value("lock_app_visible", false);
  session_helper_report_logon_ui_visible_ =
      json.value("logon_ui_visible", false);
  session_helper_report_consent_ui_visible_ =
      json.value("consent_ui_visible", false);
  session_helper_report_ui_processes_complete_ =
      json.value("ui_processes_complete", false);
  session_helper_report_secure_desktop_active_ =
      json.value("secure_desktop_active", false);
  session_helper_report_credential_ui_visible_ =
      json.value("credential_ui_visible", false);
  session_helper_report_unlock_ui_visible_ =
      json.value("unlock_ui_visible", false);
  session_helper_report_interactive_stage_ = SanitizeHelperInteractiveStage(
      json.value("interactive_stage", std::string()));
  session_helper_report_state_age_ms_ = json.value("state_age_ms", 0ull);
  session_helper_report_uptime_ms_ = json.value("uptime_ms", 0ull);
  UpdateSasSecureDesktopGraceLocked(session_helper_report_interactive_stage_);
}

void CrossDeskServiceHost::RecordSessionEvent(DWORD event_type,
                                              DWORD session_id) {
  privacy_uiaccess_launcher_.OnSessionEvent(event_type, session_id);
  if (event_type == WTS_SESSION_LOGOFF) {
    std::lock_guard<std::mutex> lock(state_mutex_);
    if (session_id == active_session_id_) ++unattended_logoff_generation_;
  }
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    last_session_event_type_ = event_type;
    if (event_type == WTS_REMOTE_CONNECT || event_type == WTS_REMOTE_DISCONNECT)
      rdp_sessions_.insert(session_id);
    else if (event_type == WTS_CONSOLE_CONNECT || event_type == WTS_SESSION_LOGOFF)
      rdp_sessions_.erase(session_id);
    ++session_state_generation_;
    last_sample_tick_ = 0;
    fast_poll_until_ = GetTickCount64() + kInteractiveActivityMs;
    last_session_event_session_id_ = session_id;
    const DWORD previous_session_id = active_session_id_;
    active_session_id_ = WTSGetActiveConsoleSessionId();
    if (active_session_id_ != previous_session_id) {
      ResetSessionHelperReportedStateLocked("session_changed", 0);
      sas_secure_desktop_until_tick_ = 0;
      sas_secure_desktop_seen_ = false;
      user_desktop_input_until_tick_ = 0;
    }
    if (session_id == active_session_id_) {
      if (event_type == WTS_SESSION_LOGOFF) {
        user_desktop_input_until_tick_ = 0;
      }
      // Do not let an older helper sample override a session notification.
      ResetSessionHelperReportedStateLocked("session_event", 0);
      last_session_transition_tick_ = GetTickCount64();
      if (event_type == WTS_SESSION_LOCK) {
        session_locked_ = true;
        session_lock_state_known_ = true;
      }
      if (event_type == WTS_SESSION_UNLOCK || event_type == WTS_SESSION_LOGON) {
        session_locked_ = false;
        session_lock_state_known_ = true;
        sas_secure_desktop_until_tick_ = 0;
        sas_secure_desktop_seen_ = false;
        pin_unlock_backoff_.RecordSuccess();
      }
    }
  }

  LOG_INFO("Session event: type={}, session_id={}, active_session_id={}",
           SessionEventToString(event_type), session_id, WTSGetActiveConsoleSessionId());
  WakeSessionState();
}

std::string CrossDeskServiceHost::HandleIpcCommand(const std::string& command,
                                                 DWORD client_session_id,
                                                 HANDLE client_pipe) {
  const auto authorize_privileged = [&](const char* action_label) -> std::string {
    std::string auth_reason;
    DWORD auth_error = ERROR_SUCCESS;
    if (!VerifyPrivilegedPipeClient(
            client_pipe, /*allow_client_exe=*/true, /*allow_service_exe=*/true,
            /*allow_impersonation_fallback_for_user_server=*/false,
            &auth_reason, &auth_error)) {
      LOG_WARN("Rejected privileged service IPC command '{}': reason={}, code={}",
               action_label, auth_reason, auth_error);
      return BuildErrorJson("access_denied",
                            auth_error != ERROR_SUCCESS ? auth_error
                                                        : ERROR_ACCESS_DENIED);
    }
    return {};
  };

  // Privacy overlay hints are case/whitespace sensitive; parse before
  // normalizing legacy verbs and strictly enforce privileged pipe auth.
  if (IsPrivacyOverlayIpcCommand(command)) {
    if (auto denied = authorize_privileged("privacy-overlay"); !denied.empty()) {
      return denied;
    }
    return privacy_uiaccess_launcher_.HandleIpcCommand(
        command, client_session_id, client_pipe, lifetime_mutex_name_,
        console_mode_);
  }

  // Windows Hello PIN payloads are case/character sensitive and secret. Parse
  // before normalizing legacy verbs, strictly enforce privileged pipe ACL, and
  // zero all copies immediately after dispatch.
  if (command.rfind(kCrossDeskPinUnlockCommandPrefix, 0) == 0) {
    if (auto denied = authorize_privileged("pin-unlock"); !denied.empty()) {
      return denied;
    }
    constexpr size_t kPrefixLen = sizeof(kCrossDeskPinUnlockCommandPrefix) - 1;
    ScopedZeroString payload;
    payload.value.assign(command.data() + kPrefixLen,
                         command.size() - kPrefixLen);
    return HandlePinUnlockStart(payload.value, client_session_id);
  }

  // Password text is case/whitespace sensitive. Parse before normalizing the
  // legacy command verbs, and never accept the caller's desktop selection.
  if (command.rfind(kSecureTextInputCommandPrefix, 0) == 0) {
    if (auto denied = authorize_privileged("secure-input-text"); !denied.empty()) {
      return denied;
    }
    SecureTextInputRequest request;
    if (!ParseSecureTextInputCommand(command, request))
      return BuildErrorJson("invalid_text_input");
    return SendSecureDesktopTextInput(client_session_id, request.text);
  }
  std::string normalized = ToLower(Trim(command));
  if (IsReadOnlyServiceIpcCommand(normalized)) {
    if (normalized == "ping") {
      return "{\"ok\":true,\"reply\":\"pong\"}";
    }
    if (normalized == "host-presence") return ReadUnattendedHostPresence();
    if (normalized == "runtime-builds") {
      const auto pid = unattended_process_id_.load();
      const auto host = ReadLiveHostBuildId(pid);
      const auto registration = QueryCrossDeskServiceRegistration(platform::CurrentExecutablePath());
      return Json{{"service", WindowsHostBuildId()},
                  {"registered_binary", registration == ServiceRegistrationState::current},
                  {"host", unattended_process_id_.load() == pid ? host : ""}}.dump();
    }
    if (normalized == "status") {
      const bool include_helper_pipes = VerifyPrivilegedPipeClient(
          client_pipe, /*allow_client_exe=*/true, /*allow_service_exe=*/true,
          /*allow_impersonation_fallback_for_user_server=*/false);
      return BuildStatusResponse(client_session_id, include_helper_pipes);
    }
  }
  if (auto denied = authorize_privileged(
          normalized == kRdpHandoffCommand ? "rdp-handoff"
          : normalized == "sas"            ? "sas"
          : normalized == kCrossDeskUnlockProviderInfoCommand
                                           ? "unlock-provider-info"
          : normalized.rfind(kCrossDeskPinUnlockStatusCommandPrefix, 0) == 0
                                           ? "pin-unlock-status"
          : (normalized == kTriggerOfficialUpdateCommand ||
             normalized.rfind(kTriggerOfficialUpdateCommandPrefix, 0) == 0)
                                           ? "trigger-official-update"
          : normalized == kServiceUpdateStatusCommand
                                           ? "update-status"
          : normalized == kServiceUpdateCancelCommand
                                           ? "update-cancel"
          : normalized == kServiceUpdateAckRestartCommand
                                           ? "update-ack-restart"
          : normalized == kInputMarkersCommand
                                           ? "input-markers"
          : normalized.rfind(kSetInputMarkersCommandPrefix, 0) == 0
                                           ? "set-input-markers"
                                           : "privileged-ipc");
      !denied.empty()) {
    return denied;
  }
  if (normalized == kInputMarkersCommand) {
    return Json{
        {"ok", true},
        {"keyboard_marker",
         static_cast<uint64_t>(GetInjectedKeyboardInputMarker())},
        {"mouse_marker", static_cast<uint64_t>(GetInjectedMouseInputMarker())}}
        .dump();
  }
  if (normalized.rfind(kSetInputMarkersCommandPrefix, 0) == 0) {
    const std::string payload =
        normalized.substr(sizeof(kSetInputMarkersCommandPrefix) - 1);
    const size_t sep = payload.find(':');
    if (sep == std::string::npos || sep == 0 || sep + 1 >= payload.size()) {
      return BuildErrorJson("invalid_input_markers");
    }
    try {
      size_t kb_end = 0;
      size_t ms_end = 0;
      const uint64_t kb =
          std::stoull(payload.substr(0, sep), &kb_end, 16);
      const uint64_t ms =
          std::stoull(payload.substr(sep + 1), &ms_end, 16);
      if (kb_end != sep || ms_end != payload.size() - (sep + 1) ||
          !SetInjectedInputMarkers(static_cast<std::uintptr_t>(kb),
                                   static_cast<std::uintptr_t>(ms))) {
        return BuildErrorJson("invalid_input_markers");
      }
      return Json{{"ok", true},
                  {"keyboard_marker",
                   static_cast<uint64_t>(GetInjectedKeyboardInputMarker())},
                  {"mouse_marker",
                   static_cast<uint64_t>(GetInjectedMouseInputMarker())}}
          .dump();
    } catch (...) {
      return BuildErrorJson("invalid_input_markers");
    }
  }
  if (normalized == kCrossDeskUnlockProviderInfoCommand) {
    return HandleUnlockProviderInfo(client_session_id);
  }
  if (normalized.rfind(kCrossDeskPinUnlockStatusCommandPrefix, 0) == 0) {
    return HandlePinUnlockStatus(
        normalized.substr(sizeof(kCrossDeskPinUnlockStatusCommandPrefix) - 1));
  }
  if (normalized == kTriggerOfficialUpdateCommand) {
    return HandleTriggerOfficialUpdate("", client_session_id, client_pipe);
  }
  if (normalized.rfind(kTriggerOfficialUpdateCommandPrefix, 0) == 0) {
    return HandleTriggerOfficialUpdate(
        normalized.substr(sizeof(kTriggerOfficialUpdateCommandPrefix) - 1),
        client_session_id, client_pipe);
  }
  if (normalized == kServiceUpdateStatusCommand) {
    return HandleServiceUpdateStatus();
  }
  if (normalized == kServiceUpdateCancelCommand) {
    return HandleServiceUpdateCancel();
  }
  if (normalized == kServiceUpdateAckRestartCommand) {
    return HandleServiceUpdateAckRestart();
  }
  if (normalized == kRdpHandoffCommand) {
    bool observed_rdp = false;
    {
      std::lock_guard<std::mutex> lock(state_mutex_);
      observed_rdp = rdp_sessions_.count(client_session_id) != 0;
    }
    const auto result = HandoffDisconnectedRdpSession(client_pipe, client_session_id,
                                                     observed_rdp);
    if (result.error) {
      LOG_WARN("RDP handoff refused: session_id={}, error={}, code={}",
               client_session_id, result.error, result.error_code);
      return BuildErrorJson(result.error, result.error_code);
    }
    LOG_INFO("RDP handoff accepted: session_id={}, already_console={}",
             client_session_id, result.already_console);
    WakeSessionState();
    return Json{{"ok", true}, {"rdp_handoff", result.already_console ?
                  "already_console" : "requested"}, {"session_id", client_session_id}}.dump();
  }
  if (normalized == "sas") {
    return SendSecureAttentionSequence(client_session_id);
  }
  int key_code = 0;
  bool is_down = false;
  uint32_t scan_code = 0;
  bool extended = false;
  if (ParseSecureDesktopKeyboardIpcCommand(normalized, &key_code, &is_down,
                                           &scan_code, &extended)) {
    return SendSecureDesktopKeyboardInput(client_session_id, key_code, is_down,
                                           scan_code, extended);
  }
  SecureDesktopMouseRequest mouse_request;
  if (ParseSecureDesktopMouseIpcCommand(normalized, &mouse_request)) {
    return SendSecureDesktopMouseInput(client_session_id, mouse_request.x,
                                        mouse_request.y, mouse_request.wheel,
                                        mouse_request.flag, mouse_request.relative);
  }
  return BuildErrorJson("unknown_command");
}

void CrossDeskServiceHost::WakeSessionState() {
  if (session_state_event_) SetEvent(session_state_event_);
}

void CrossDeskServiceHost::SessionStateLoop() {
  while (WaitForSingleObject(stop_event_, 0) != WAIT_OBJECT_0) {
    RefreshInteractiveState();
    // Only this worker replaces helper handles until shutdown joins it.
    HANDLE events[] = {stop_event_, session_state_event_, nullptr, nullptr};
    DWORD count = 2;
    DWORD interval = kIdleSessionPollMs;
    {
      std::lock_guard lock(state_mutex_);
      const auto now = GetTickCount64();
      if (now < fast_poll_until_) {
        interval = kActiveSessionPollMs;
      } else if ((!prelogin_ && !session_helper_status_ok_) ||
                 (ShouldKeepSecureInputHelperLocked(active_session_id_) &&
                  !secure_input_helper_running_) ||
                 (secure_input_helper_running_ && !prelogin_ &&
                  !GetEffectiveSessionLockedLocked())) {
        // Retry unavailable helpers and promptly release temporary UAC,
        // SAS or elevated-window input helpers on the unlocked desktop.
        interval = kSessionRetryMs;
      }
      // Watch established helpers for exit, but don't spin restarting one
      // that keeps failing during startup.
      const auto watch = [&](HANDLE process, ULONGLONG started) {
        if (!process) return;
        if (now - started < kSessionRetryMs) {
          interval = (std::min)(interval, kSessionRetryMs);
        } else {
          events[count++] = process;
        }
      };
      watch(session_helper_process_handle_, session_helper_started_at_tick_);
      watch(secure_input_helper_process_handle_,
            secure_input_helper_started_at_tick_);
    }
    if (WaitForMultipleObjects(count, events, FALSE, interval) == WAIT_OBJECT_0) break;
  }
}

void CrossDeskServiceHost::RefreshInteractiveState() {
  ReapSecureInputHelper();
  ReapSessionHelper();
  const auto sample_started = GetTickCount64();
  const auto sample_generation = RefreshSessionState();
  if (!sample_generation) return;
  EnsureSessionHelper();
  RefreshSessionHelperReportedState();
  bool keep_secure_input_helper = false;
  bool launch_secure_input_helper = false;
  DWORD secure_input_target_session_id = 0xFFFFFFFF;
  std::string secure_input_interactive_stage;
  std::string secure_input_interactive_desktop;
  {
    std::unique_lock lock(state_mutex_);
    if (sample_generation != session_state_generation_) return;
    const DWORD session = active_session_id_;
    // Reuse a complete, validated sample. Pre-login, older helpers and
    // failed process queries still need the service's own view.
    if (session_helper_status_ok_ &&
        session_helper_report_ui_processes_complete_) {
      logon_ui_visible_ = session_helper_report_logon_ui_visible_;
      consent_ui_visible_ = session_helper_report_consent_ui_visible_;
    } else {
      lock.unlock();
      const auto processes = QuerySessionUiProcesses(session);
      lock.lock();
      if (sample_generation != session_state_generation_) return;
      logon_ui_visible_ = processes.logon;
      consent_ui_visible_ = processes.consent;
    }
    if (session != WTSGetActiveConsoleSessionId()) return;
    if (!session_lock_state_known_) {
      session_locked_ = (logon_ui_visible_ || secure_desktop_active_) && !prelogin_;
    }
    last_sample_tick_ = sample_started;
    sample_ready_.notify_all();
    secure_input_target_session_id = active_session_id_;
    secure_input_interactive_stage = ResolveInteractiveStageLocked();
    secure_input_interactive_desktop =
        ResolveInteractiveDesktopLocked(secure_input_interactive_stage);
    keep_secure_input_helper =
        ShouldKeepSecureInputHelperLocked(secure_input_target_session_id);
    launch_secure_input_helper =
        keep_secure_input_helper &&
        (!secure_input_helper_running_ ||
         secure_input_helper_session_id_ != secure_input_target_session_id);
  }

  if (keep_secure_input_helper) {
    if (launch_secure_input_helper) {
      StopSecureInputHelper();
      LaunchSecureInputHelper(secure_input_target_session_id,
                              secure_input_interactive_stage,
                              secure_input_interactive_desktop);
    }
  } else {
    StopSecureInputHelper();
  }
}

std::string CrossDeskServiceHost::AwaitInteractiveSample(
    std::unique_lock<std::mutex>& lock, DWORD client_session_id) {
  if (client_session_id == 0xFFFFFFFF ||
      client_session_id != WTSGetActiveConsoleSessionId())
    return BuildErrorJson("service_session_mismatch");
  const auto now = GetTickCount64();
  const bool idle = now >= fast_poll_until_;
  fast_poll_until_ = now + kInteractiveActivityMs;
  const auto fresh = [&] {
    return last_sample_tick_ &&
           GetTickCount64() - last_sample_tick_ <= 2 * kActiveSessionPollMs;
  };
  const bool stale = !fresh();
  if (idle || stale) WakeSessionState();
  // Leave room for the pipe reply within the capture client's 500 ms deadline.
  if (stale && !sample_ready_.wait_for(lock, std::chrono::milliseconds(350), fresh))
    return BuildErrorJson("interactive_state_pending", ERROR_NOT_READY);
  if (active_session_id_ != client_session_id ||
      client_session_id != WTSGetActiveConsoleSessionId())
    return BuildErrorJson("service_session_mismatch");
  return {};
}

std::string CrossDeskServiceHost::BuildStatusResponse(
    DWORD client_session_id, bool include_helper_pipes) {
  std::unique_lock lock(state_mutex_);
  if (auto error = AwaitInteractiveSample(lock, client_session_id); !error.empty()) return error;
  std::string username_utf8 = EscapeJsonString(session_username_);
  std::string input_desktop = EscapeJsonString(input_desktop_name_);
  std::string last_sas_error = EscapeJsonString(last_sas_error_);
  std::string session_helper_last_error =
      EscapeJsonString(session_helper_last_error_);
  std::string session_helper_status_error =
      EscapeJsonString(session_helper_status_error_);
  std::string session_helper_path =
      EscapeJsonString(WideToUtf8(GetSessionHelperPath()));
  std::string secure_input_helper_path =
      EscapeJsonString(WideToUtf8(GetSecureInputHelperPath()));
  std::string helper_input_desktop =
      EscapeJsonString(session_helper_report_input_desktop_);
  std::string secure_input_helper_last_error =
      EscapeJsonString(secure_input_helper_last_error_);
  std::string secure_input_helper_interactive_stage =
      EscapeJsonString(secure_input_helper_interactive_stage_);
  std::string secure_input_helper_interactive_desktop =
      EscapeJsonString(secure_input_helper_interactive_desktop_);
  bool interactive_state_ready = session_helper_status_ok_;
  const bool sas_secure_desktop_grace_active =
      IsSasSecureDesktopGraceActiveLocked();
  const char* interactive_state_source =
      interactive_state_ready ? "session-helper" : "service-host";
  const bool effective_session_locked = GetEffectiveSessionLockedLocked();
  const bool interactive_lock_screen_visible =
      interactive_state_ready
          ? (effective_session_locked && IsHelperReportingLockScreenLocked())
          : false;
  const bool service_host_credential_ui_visible =
      IsCredentialUiVisible(prelogin_, session_locked_, logon_ui_visible_,
                            consent_ui_visible_,
                            input_desktop_available_,
                            secure_desktop_active_);
  bool credential_ui_visible =
      interactive_state_ready ? session_helper_report_credential_ui_visible_
                              : service_host_credential_ui_visible;
  bool unlock_ui_visible = interactive_state_ready
                               ? session_helper_report_unlock_ui_visible_
                               : (credential_ui_visible ||
                                  secure_desktop_active_);
  unlock_ui_visible = unlock_ui_visible || sas_secure_desktop_grace_active;
  bool interactive_secure_desktop_active =
      interactive_state_ready ? session_helper_report_secure_desktop_active_
                              : secure_desktop_active_;
  interactive_secure_desktop_active =
      interactive_secure_desktop_active || sas_secure_desktop_grace_active;
  bool interactive_logon_ui_visible =
      credential_ui_visible;
  bool interactive_session_locked = effective_session_locked ||
                                    interactive_lock_screen_visible ||
                                    unlock_ui_visible ||
                                    sas_secure_desktop_grace_active;
  std::string interactive_input_desktop = EscapeJsonString(
      interactive_state_ready ? session_helper_report_input_desktop_
                              : input_desktop_name_);
  std::string raw_interactive_stage = ResolveInteractiveStageLocked();
  std::string interactive_stage = EscapeJsonString(raw_interactive_stage);
  std::ostringstream stream;
  stream << "{\"ok\":true,\"service\":\"CrossDeckService\""
         << ",\"active_session_id\":" << active_session_id_
         << ",\"process_session_id\":" << process_session_id_
         << ",\"session_locked\":" << (session_locked_ ? "true" : "false")
         << ",\"interactive_state_ready\":"
         << (interactive_state_ready ? "true" : "false")
         << ",\"interactive_state_source\":\"" << interactive_state_source
         << "\""
         << ",\"interactive_session_locked\":"
         << (interactive_session_locked ? "true" : "false")
         << ",\"interactive_stage\":\"" << interactive_stage << "\""
         << ",\"interactive_input_desktop\":\"" << interactive_input_desktop
         << "\""
         << ",\"interactive_lock_screen_visible\":"
         << (interactive_lock_screen_visible ? "true" : "false")
         << ",\"interactive_logon_ui_visible\":"
         << (interactive_logon_ui_visible ? "true" : "false")
         << ",\"interactive_secure_desktop_active\":"
         << (interactive_secure_desktop_active ? "true" : "false")
         << ",\"sas_secure_desktop_grace_active\":"
         << (sas_secure_desktop_grace_active ? "true" : "false")
         << ",\"unlock_ui_visible\":" << (unlock_ui_visible ? "true" : "false")
         << ",\"credential_ui_visible\":"
         << (credential_ui_visible ? "true" : "false")
         << ",\"consent_ui_visible\":"
         << (consent_ui_visible_ ? "true" : "false")
         << ",\"password_box_visible\":"
         << (credential_ui_visible ? "true" : "false")
         << ",\"logon_ui_visible\":" << (logon_ui_visible_ ? "true" : "false")
         << ",\"secure_desktop_active\":"
         << (secure_desktop_active_ ? "true" : "false")
         << ",\"input_desktop_available\":"
         << (input_desktop_available_ ? "true" : "false")
         << ",\"input_desktop_error_code\":" << input_desktop_error_code_
         << ",\"input_desktop\":\"" << input_desktop << "\""
         << ",\"prelogin\":" << (prelogin_ ? "true" : "false")
         << ",\"session_user\":\"" << username_utf8 << "\""
         << ",\"session_helper_path\":\"" << session_helper_path << "\""
         << ",\"session_helper_running\":"
         << (session_helper_running_ ? "true" : "false")
         << ",\"session_helper_pid\":" << session_helper_process_id_
         << ",\"session_helper_session_id\":" << session_helper_session_id_
         << ",\"session_helper_exit_code\":" << session_helper_exit_code_
         << ",\"session_helper_last_error\":\"" << session_helper_last_error
         << "\""
         << ",\"session_helper_last_error_code\":"
         << session_helper_last_error_code_ << ",\"session_helper_status_ok\":"
         << (session_helper_status_ok_ ? "true" : "false")
         << ",\"session_helper_status_error\":\"" << session_helper_status_error
         << "\""
         << ",\"session_helper_status_error_code\":"
         << session_helper_status_error_code_
         << ",\"session_helper_report_session_id\":"
         << session_helper_report_session_id_
         << ",\"session_helper_report_process_id\":"
         << session_helper_report_process_id_
         << ",\"session_helper_report_session_locked\":"
         << (session_helper_report_session_locked_ ? "true" : "false")
         << ",\"session_helper_report_input_desktop_available\":"
         << (session_helper_report_input_desktop_available_ ? "true" : "false")
         << ",\"session_helper_report_input_desktop_error_code\":"
         << session_helper_report_input_desktop_error_code_
         << ",\"session_helper_report_input_desktop\":\""
         << helper_input_desktop << "\""
         << ",\"session_helper_report_lock_app_visible\":"
         << (session_helper_report_lock_app_visible_ ? "true" : "false")
         << ",\"session_helper_report_logon_ui_visible\":"
         << (session_helper_report_logon_ui_visible_ ? "true" : "false")
         << ",\"session_helper_report_consent_ui_visible\":"
         << (session_helper_report_consent_ui_visible_ ? "true" : "false")
         << ",\"session_helper_report_secure_desktop_active\":"
         << (session_helper_report_secure_desktop_active_ ? "true" : "false")
         << ",\"session_helper_report_credential_ui_visible\":"
         << (session_helper_report_credential_ui_visible_ ? "true" : "false")
         << ",\"session_helper_report_unlock_ui_visible\":"
         << (session_helper_report_unlock_ui_visible_ ? "true" : "false")
         << ",\"session_helper_report_interactive_stage\":\""
         << EscapeJsonString(session_helper_report_interactive_stage_) << "\""
         << ",\"session_helper_report_state_age_ms\":"
         << session_helper_report_state_age_ms_
         << ",\"session_helper_report_uptime_ms\":"
         << session_helper_report_uptime_ms_ << ",\"session_helper_uptime_ms\":"
         << (session_helper_started_at_tick_ >= started_at_tick_
                 ? (GetTickCount64() - session_helper_started_at_tick_)
                 : 0)
         << ",\"secure_input_helper_path\":\"" << secure_input_helper_path
         << "\""
         << ",\"secure_input_helper_running\":"
         << (secure_input_helper_running_ ? "true" : "false")
         << ",\"secure_input_helper_pid\":" << secure_input_helper_process_id_
         << ",\"secure_input_helper_session_id\":"
         << secure_input_helper_session_id_
         << ",\"secure_input_helper_exit_code\":"
         << secure_input_helper_exit_code_
         << ",\"secure_input_helper_last_error\":\""
         << secure_input_helper_last_error << "\""
         << ",\"secure_input_helper_last_error_code\":"
         << secure_input_helper_last_error_code_
         << ",\"secure_input_helper_stage\":\""
         << secure_input_helper_interactive_stage << "\""
         << ",\"secure_input_helper_desktop\":\""
         << secure_input_helper_interactive_desktop << "\""
         << ",\"secure_input_helper_uptime_ms\":"
         << (secure_input_helper_started_at_tick_ >= started_at_tick_
                 ? (GetTickCount64() - secure_input_helper_started_at_tick_)
                 : 0)
         << ",\"last_sas_success\":" << (last_sas_success_ ? "true" : "false")
         << ",\"last_sas_error\":\"" << last_sas_error << "\""
         << ",\"last_sas_error_code\":" << last_sas_error_code_
         << ",\"last_sas_uptime_ms\":"
         << (last_sas_tick_ >= started_at_tick_
                 ? (last_sas_tick_ - started_at_tick_)
                 : 0)
         << ",\"last_session_event\":\""
         << SessionEventToString(last_session_event_type_) << "\""
         << ",\"last_session_event_id\":" << last_session_event_type_
         << ",\"last_session_id\":" << last_session_event_session_id_
         << ",\"uptime_ms\":"
         << (GetTickCount64() >= started_at_tick_
                 ? (GetTickCount64() - started_at_tick_)
                 : 0);
  if (include_helper_pipes) {
    stream << ",\"session_helper_pipe_name\":\""
           << EscapeJsonString(WideToUtf8(session_helper_pipe_name_)) << "\""
           << ",\"secure_input_helper_pipe_name\":\""
           << EscapeJsonString(WideToUtf8(secure_input_helper_pipe_name_))
           << "\"";
  }
  stream << "}";
  return stream.str();
}

std::string CrossDeskServiceHost::SendSecureAttentionSequence(
    DWORD client_session_id) {
  if (client_session_id == 0xFFFFFFFF ||
      client_session_id != WTSGetActiveConsoleSessionId()) {
    return BuildErrorJson("service_session_mismatch");
  }
  LOG_INFO("Received SAS request for session_id={}", client_session_id);
  SasResult result = SendSasNow();
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    const ULONGLONG now = GetTickCount64();
    last_sas_tick_ = now;
    last_sas_success_ = result.success;
    if (result.success) fast_poll_until_ = now + kInteractiveActivityMs;
    last_sas_error_code_ = result.error_code;
    last_sas_error_ = result.error;
    sas_secure_desktop_until_tick_ =
        result.success ? now + kSasSecureDesktopGraceMs : 0;
    sas_secure_desktop_seen_ = false;
  }

  if (!result.success) {
    return BuildErrorJson(result.error.c_str(), result.error_code);
  }
  WakeSessionState();
  return "{\"ok\":true,\"sent\":\"sas\"}";
}

std::string CrossDeskServiceHost::ResolveSecureInputTarget(
    DWORD client_session_id, SecureInputTarget& target) {
  bool helper_running = false;
  bool can_inject = false;
  {
    std::unique_lock lock(state_mutex_);
    if (active_session_id_ == 0xFFFFFFFF) {
      return BuildErrorJson("no_active_console_session");
    }
    if (auto error = AwaitInteractiveSample(lock, client_session_id); !error.empty()) return error;
    target.session_id = active_session_id_;
    target.stage = ResolveInteractiveStageLocked();
    target.desktop = ResolveInteractiveDesktopLocked(target.stage);
    helper_running = secure_input_helper_running_ &&
                     secure_input_helper_session_id_ == target.session_id;
    can_inject = GetEffectiveSessionLockedLocked() || HasSecureInputUiLocked();
    if (target.stage == "user-desktop") {
      // Ordinary GUI input can be blocked by an elevated foreground window.
      // Only a Windows-validated client in the active console session may
      // start/retain this helper; do not misreport the desktop as UAC/locked.
      user_desktop_input_until_tick_ =
          GetTickCount64() + kUserDesktopInputIdleMs;
      can_inject = true;
    }
  }

  if (!can_inject) {
    WakeSessionState();
    return BuildErrorJson("secure_input_not_active");
  }

  if (!helper_running) {
    WakeSessionState();
    return BuildErrorJson("secure_input_helper_not_ready", ERROR_NOT_READY);
  }
  return {};
}

std::string CrossDeskServiceHost::SendSecureDesktopKeyboardInput(
    DWORD client_session_id, int key_code, bool is_down,
    uint32_t scan_code, bool extended) {
  SecureInputTarget target;
  const auto error = ResolveSecureInputTarget(client_session_id, target);
  if (!error.empty()) return error;

  std::wstring pipe_name;
  DWORD expected_pid = 0;
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    if (secure_input_helper_session_id_ == target.session_id &&
        !secure_input_helper_pipe_name_.empty()) {
      pipe_name = secure_input_helper_pipe_name_;
      expected_pid = secure_input_helper_process_id_;
    }
  }
  if (pipe_name.empty()) {
    pipe_name = GetCrossDeskSecureInputHelperPipeName(target.session_id);
  }
  return QueryNamedPipeMessage(
      pipe_name,
      BuildSecureInputHelperKeyboardCommand(key_code, is_down, scan_code,
                                            extended, target.stage,
                                            target.desktop),
      1000, expected_pid, /*require_local_system_server=*/!console_mode_);
}

std::string CrossDeskServiceHost::SendSecureDesktopMouseInput(
    DWORD client_session_id, int x, int y, int wheel, int flag, bool relative) {
  SecureInputTarget target;
  const auto error = ResolveSecureInputTarget(client_session_id, target);
  if (!error.empty()) return error;

  std::wstring pipe_name;
  DWORD expected_pid = 0;
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    if (secure_input_helper_session_id_ == target.session_id &&
        !secure_input_helper_pipe_name_.empty()) {
      pipe_name = secure_input_helper_pipe_name_;
      expected_pid = secure_input_helper_process_id_;
    }
  }
  if (pipe_name.empty()) {
    pipe_name = GetCrossDeskSecureInputHelperPipeName(target.session_id);
  }
  return QueryNamedPipeMessage(
      pipe_name,
      BuildSecureInputHelperMouseCommand(x, y, wheel, flag, relative, target.stage,
                                         target.desktop),
      1000, expected_pid, /*require_local_system_server=*/!console_mode_);
}

std::string CrossDeskServiceHost::SendSecureDesktopTextInput(
    DWORD client_session_id, const std::string& text) {
  SecureInputTarget target;
  const auto error = ResolveSecureInputTarget(client_session_id, target);
  if (!error.empty()) return error;
  std::wstring pipe_name;
  DWORD expected_pid = 0;
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    if (secure_input_helper_session_id_ == target.session_id &&
        !secure_input_helper_pipe_name_.empty()) {
      pipe_name = secure_input_helper_pipe_name_;
      expected_pid = secure_input_helper_process_id_;
    }
  }
  if (pipe_name.empty()) {
    pipe_name = GetCrossDeskSecureInputHelperPipeName(target.session_id);
  }
  return QueryNamedPipeMessage(
      pipe_name,
      BuildSecureTextInputCommand(text, target.stage, target.desktop), 1000,
      expected_pid, /*require_local_system_server=*/!console_mode_);
}

void CrossDeskServiceHost::StopPinUnlockWorker() {
  std::thread worker;
  {
    std::lock_guard<std::mutex> lock(pin_unlock_mutex_);
    if (pin_unlock_worker_.joinable() &&
        pin_unlock_worker_.get_id() != std::this_thread::get_id()) {
      worker = std::move(pin_unlock_worker_);
    }
  }
  if (worker.joinable()) {
    worker.join();
  }
}

std::string CrossDeskServiceHost::HandleUnlockProviderInfo(
    DWORD client_session_id) {
  if (client_session_id == 0xFFFFFFFF ||
      client_session_id != WTSGetActiveConsoleSessionId()) {
    return BuildErrorJson("service_session_mismatch");
  }
  const std::string last_provider = ReadLastLoggedOnProviderForService();
  const bool standard_pw = QueryRegistryCredentialProviderEnabled(
      windows_unlock::kWindowsPasswordProviderClsidW,
      /*check_disabled_value=*/true);
  const bool custom_cp = QueryRegistryCredentialProviderEnabled(
      windows_unlock::kProviderId, /*check_disabled_value=*/false);
  const std::wstring helper_path = GetSecureInputHelperPath();
  std::error_code ec;
  const bool pin_supported =
      !helper_path.empty() && std::filesystem::is_regular_file(helper_path, ec);
  const windows_unlock::UnlockMode detected =
      windows_unlock::DefaultUnlockModeForProviderClsid(last_provider);
  const windows_unlock::UnlockMode effective =
      windows_unlock::ResolveEffectiveDefaultUnlockMode(
          detected, standard_pw && custom_cp, pin_supported);

  Json reply;
  reply["ok"] = true;
  reply["default_mode"] = windows_unlock::UnlockModeToString(effective);
  reply["last_logged_on_provider"] = last_provider;
  reply["standard_password_provider_available"] = standard_pw;
  reply["custom_credential_provider_installed"] = custom_cp;
  reply["pin_unlock_supported"] = pin_supported;
  reply["cooldown_remaining_ms"] = pin_unlock_backoff_.RemainingCooldownMs();
  return reply.dump();
}

std::string CrossDeskServiceHost::HandlePinUnlockStart(
    const std::string& payload, DWORD client_session_id) {
  if (client_session_id == 0xFFFFFFFF ||
      client_session_id != WTSGetActiveConsoleSessionId()) {
    return Json{{"ok", false},
                {"status", "expired"},
                {"error", "service_session_mismatch"}}
        .dump();
  }
  if (payload.empty() || payload.size() > kSecureInputCommandBufferBytes ||
      !IsJsonNestingWithinLimit(payload)) {
    return Json{{"ok", false},
                {"status", "expired"},
                {"error", "invalid_pin_payload"}}
        .dump();
  }

  Json parsed = Json::parse(payload, nullptr, false);
  if (parsed.is_discarded() || !parsed.is_object() || !parsed.contains("pin") ||
      !parsed["pin"].is_string()) {
    return Json{{"ok", false},
                {"status", "expired"},
                {"error", "invalid_pin_payload"}}
        .dump();
  }

  auto pin_box = std::make_shared<ScopedZeroString>();
  {
    auto& pin_ref = parsed["pin"].get_ref<std::string&>();
    pin_box->value = pin_ref;
    if (!pin_ref.empty()) {
      SecureZeroMemory(pin_ref.data(), pin_ref.size());
      pin_ref.clear();
    }
  }
  DWORD expected_logon_pid = 0;
  if (parsed.contains("expected_logon_pid") &&
      parsed["expected_logon_pid"].is_number_unsigned()) {
    const uint64_t raw_pid = parsed["expected_logon_pid"].get<uint64_t>();
    if (raw_pid <= 0xFFFFFFFFull) {
      expected_logon_pid = static_cast<DWORD>(raw_pid);
    }
  }

  if (!windows_unlock::IsValidPinInput(pin_box->value)) {
    pin_box->Zero();
    return Json{{"ok", false},
                {"status", "expired"},
                {"error", "invalid_pin_input"}}
        .dump();
  }

  bool session_locked = false;
  if (!QuerySessionLockState(client_session_id, &session_locked)) {
    pin_box->Zero();
    return Json{{"ok", false},
                {"status", "expired"},
                {"error", "session_lock_state_unavailable"}}
        .dump();
  }
  if (!session_locked) {
    pin_box->Zero();
    pin_unlock_backoff_.RecordSuccess();
    return Json{{"ok", true},
                {"status", "accepted"},
                {"job_id", 0},
                {"reason", "already_unlocked"}}
        .dump();
  }

  const auto processes = QuerySessionUiProcesses(client_session_id);
  if (!processes.logon) {
    pin_box->Zero();
    return Json{{"ok", false},
                {"status", "expired"},
                {"error", "logon_ui_not_running"}}
        .dump();
  }

  uint64_t job_id = 0;
  std::thread finished_worker;
  {
    std::lock_guard<std::mutex> lock(pin_unlock_mutex_);
    if (pin_unlock_busy_) {
      pin_box->Zero();
      return Json{{"ok", false},
                  {"status", "expired"},
                  {"error", "pin_unlock_busy"}}
          .dump();
    }
    if (pin_unlock_backoff_.IsCoolingDown()) {
      pin_box->Zero();
      return Json{{"ok", false},
                  {"status", "expired"},
                  {"error", "pin_unlock_cooldown"},
                  {"cooldown_remaining_ms",
                   pin_unlock_backoff_.RemainingCooldownMs()}}
          .dump();
    }
    if (pin_unlock_worker_.joinable()) {
      finished_worker = std::move(pin_unlock_worker_);
    }
    job_id = ++pin_unlock_job_id_;
    pin_unlock_busy_ = true;
    pin_unlock_status_ = "pending";
    pin_unlock_reason_.clear();
  }
  if (finished_worker.joinable()) {
    finished_worker.join();
  }

  auto finish_job = [this, job_id](const std::string& status,
                                   const std::string& reason) {
    std::lock_guard<std::mutex> lock(pin_unlock_mutex_);
    if (pin_unlock_job_id_ == job_id) {
      pin_unlock_status_ = status;
      pin_unlock_reason_ = reason;
      pin_unlock_busy_ = false;
    }
  };

  std::thread worker([this, client_session_id, expected_logon_pid, pin_box,
                      finish_job]() {
    std::string helper_response;
    {
      ScopedAtomicCounterGuard helper_use_guard(
          pin_unlock_helper_in_use_, [this]() { WakeSessionState(); });

      // Ensure the SYSTEM Winlogon secure input helper is up for this session.
      const ULONGLONG helper_deadline = GetTickCount64() + 2000;
      bool helper_ready = false;
      while (stop_event_ == nullptr ||
             WaitForSingleObject(stop_event_, 0) != WAIT_OBJECT_0) {
        {
          std::lock_guard<std::mutex> lock(state_mutex_);
          helper_ready = secure_input_helper_running_ &&
                         secure_input_helper_session_id_ == client_session_id;
        }
        if (helper_ready) break;
        WakeSessionState();
        if (GetTickCount64() >= helper_deadline) break;
        if (stop_event_ != nullptr) {
          if (WaitForSingleObject(stop_event_, 50) == WAIT_OBJECT_0) break;
        } else {
          Sleep(50);
        }
      }

      if (!helper_ready) {
        pin_box->Zero();
        LOG_WARN("PIN unlock aborted: secure input helper not ready, session={}",
                 client_session_id);
        finish_job("expired", "secure_input_helper_not_ready");
        return;
      }

      ScopedZeroString helper_cmd;
      helper_cmd.value.reserve(64 + pin_box->value.size() * 2);
      helper_cmd.value = kCrossDeskPinUnlockCommandPrefix;
      helper_cmd.value += "{\"pin\":";
      windows_unlock::detail::AppendJsonEscapedString(helper_cmd.value,
                                                      pin_box->value);
      helper_cmd.value += ",\"expected_logon_pid\":";
      helper_cmd.value += std::to_string(expected_logon_pid);
      helper_cmd.value += "}";
      pin_box->Zero();

      // Allow enough pipe budget for lock-screen curtain wake + Winlogon focus
      // acquisition (~5.5s) + PIN typing + auto-submit wait (~0.7s).
      constexpr DWORD kPinUnlockHelperPipeTimeoutMs = 11500;
      static_assert(kPinUnlockHelperPipeTimeoutMs ==
                    pin_unlock_policy::kServiceHelperPinPipeTimeoutMs);
      std::wstring pin_pipe_name;
      DWORD pin_helper_pid = 0;
      {
        std::lock_guard<std::mutex> lock(state_mutex_);
        if (secure_input_helper_session_id_ == client_session_id &&
            !secure_input_helper_pipe_name_.empty()) {
          pin_pipe_name = secure_input_helper_pipe_name_;
          pin_helper_pid = secure_input_helper_process_id_;
        }
      }
      if (pin_pipe_name.empty()) {
        pin_pipe_name =
            GetCrossDeskSecureInputHelperPipeName(client_session_id);
      }
      helper_response = QueryNamedPipeMessage(
          pin_pipe_name, helper_cmd.value, kPinUnlockHelperPipeTimeoutMs,
          pin_helper_pid, /*require_local_system_server=*/!console_mode_);
      helper_cmd.Zero();
    }

    auto recheck_session_unlocked = [this, client_session_id]() -> bool {
      bool locked = true;
      if (QuerySessionLockState(client_session_id, &locked) && !locked) {
        return true;
      }
      const ULONGLONG recheck_deadline =
          GetTickCount64() +
          pin_unlock_policy::kServicePipeErrorRecheckBudgetMs;
      while (GetTickCount64() < recheck_deadline) {
        if (stop_event_ != nullptr) {
          if (WaitForSingleObject(
                  stop_event_,
                  static_cast<DWORD>(
                      pin_unlock_policy::kServicePipeErrorRecheckStepMs)) ==
              WAIT_OBJECT_0) {
            return false;
          }
        } else {
          Sleep(static_cast<DWORD>(
              pin_unlock_policy::kServicePipeErrorRecheckStepMs));
        }
        locked = true;
        if (QuerySessionLockState(client_session_id, &locked) && !locked) {
          return true;
        }
      }
      return false;
    };

    const Json reply = Json::parse(helper_response, nullptr, false);
    if (reply.is_discarded() || !reply.is_object()) {
      const std::string err = "invalid_helper_response";
      const bool unlocked =
          pin_unlock_policy::CanRecheckSessionUnlockAfterError(err) &&
          recheck_session_unlocked();
      const auto decision =
          pin_unlock_policy::DecideHelperErrorPolicyWithUnlockRecheck(
              err, false, unlocked);
      if (decision.clear_backoff_on_success &&
          std::string_view(decision.job_status) == "accepted") {
        pin_unlock_backoff_.RecordSuccess();
        LOG_INFO("PIN unlock verified accepted after invalid helper response, "
                 "session={}",
                 client_session_id);
        finish_job("accepted", "");
        return;
      }
      LOG_WARN("PIN unlock aborted: invalid helper response, session={}",
               client_session_id);
      finish_job(decision.job_status, err);
      return;
    }

    const bool reply_ok = reply.contains("ok") && reply["ok"].is_boolean() &&
                          reply["ok"].get<bool>();
    if (!reply_ok) {
      const std::string err =
          (reply.contains("error") && reply["error"].is_string())
              ? reply["error"].get<std::string>()
              : std::string("pin_injection_failed");
      const bool injected = reply.contains("injected") &&
                            reply["injected"].is_boolean() &&
                            reply["injected"].get<bool>();
      if (err == "session_already_unlocked") {
        pin_unlock_backoff_.RecordSuccess();
        finish_job("accepted", "already_unlocked");
        return;
      }
      const bool unlocked =
          pin_unlock_policy::CanRecheckSessionUnlockAfterError(err) &&
          recheck_session_unlocked();
      const auto decision =
          pin_unlock_policy::DecideHelperErrorPolicyWithUnlockRecheck(
              err, injected, unlocked);
      if (decision.clear_backoff_on_success &&
          std::string_view(decision.job_status) == "accepted") {
        pin_unlock_backoff_.RecordSuccess();
        LOG_INFO("PIN unlock verified accepted after helper/pipe error "
                 "(error={}, injected={}), session={}",
                 err, injected, client_session_id);
        finish_job("accepted", "");
        return;
      }
      if (decision.record_backoff_failure) {
        const auto cooldown = pin_unlock_backoff_.RecordFailure();
        LOG_WARN("PIN unlock failed (error={}, injected={}); status={}, "
                 "cooldown={}s, session={}",
                 err, injected, decision.job_status,
                 std::chrono::duration_cast<std::chrono::seconds>(cooldown)
                     .count(),
                 client_session_id);
      } else {
        LOG_WARN("PIN unlock aborted before injection: reason={}, session={}",
                 err, client_session_id);
      }
      finish_job(decision.job_status, err);
      return;
    }

    const bool reply_unlocked = reply.contains("unlocked") &&
                                reply["unlocked"].is_boolean() &&
                                reply["unlocked"].get<bool>();
    if (reply_unlocked) {
      pin_unlock_backoff_.RecordSuccess();
      LOG_INFO("PIN unlock succeeded via auto-submit, session={}",
               client_session_id);
      finish_job("accepted", "");
      return;
    }

    // Poll ConsoleLocked (WTS session lock state) every 100ms up to 4000ms.
    constexpr ULONGLONG kUnlockVerifyTimeoutMs = 4000;
    const ULONGLONG poll_deadline = GetTickCount64() + kUnlockVerifyTimeoutMs;
    while (GetTickCount64() < poll_deadline) {
      bool locked = true;
      if (QuerySessionLockState(client_session_id, &locked) && !locked) {
        pin_unlock_backoff_.RecordSuccess();
        LOG_INFO("PIN unlock verified accepted, session={}", client_session_id);
        finish_job("accepted", "");
        return;
      }
      if (stop_event_ != nullptr) {
        if (WaitForSingleObject(stop_event_, 100) == WAIT_OBJECT_0) {
          finish_job("expired", "service_stopping");
          return;
        }
      } else {
        Sleep(100);
      }
    }

    bool final_locked = true;
    if (QuerySessionLockState(client_session_id, &final_locked) &&
        !final_locked) {
      pin_unlock_backoff_.RecordSuccess();
      LOG_INFO("PIN unlock verified accepted at deadline, session={}",
               client_session_id);
      finish_job("accepted", "");
      return;
    }

    const auto cooldown = pin_unlock_backoff_.RecordFailure();
    LOG_WARN("PIN unlock rejected (session remained locked after 4s); "
             "session={}, failures={}, cooldown={}s",
             client_session_id, pin_unlock_backoff_.ConsecutiveFailures(),
             std::chrono::duration_cast<std::chrono::seconds>(cooldown)
                 .count());
    finish_job("rejected", "pin_rejected");
  });

  {
    std::lock_guard<std::mutex> lock(pin_unlock_mutex_);
    pin_unlock_worker_ = std::move(worker);
  }

  return Json{{"ok", true}, {"status", "pending"}, {"job_id", job_id}}.dump();
}

std::string CrossDeskServiceHost::HandlePinUnlockStatus(
    const std::string& job_id_str) {
  if (job_id_str.empty() ||
      !std::all_of(job_id_str.begin(), job_id_str.end(), [](unsigned char ch) {
        return std::isdigit(ch) != 0;
      })) {
    return Json{{"ok", false},
                {"status", "expired"},
                {"error", "invalid_pin_job_id"}}
        .dump();
  }
  uint64_t requested_id = 0;
  try {
    size_t consumed = 0;
    requested_id = std::stoull(job_id_str, &consumed);
    if (consumed == 0 || consumed != job_id_str.size()) {
      return Json{{"ok", false},
                  {"status", "expired"},
                  {"error", "invalid_pin_job_id"}}
          .dump();
    }
  } catch (...) {
    return Json{{"ok", false},
                {"status", "expired"},
                {"error", "invalid_pin_job_id"}}
        .dump();
  }

  std::lock_guard<std::mutex> lock(pin_unlock_mutex_);
  if (requested_id == 0 || requested_id != pin_unlock_job_id_) {
    return Json{{"ok", false},
                {"status", "expired"},
                {"error", "pin_unlock_job_not_found"}}
        .dump();
  }
  return Json{{"ok", true},
              {"job_id", pin_unlock_job_id_},
              {"status", pin_unlock_status_},
              {"reason", pin_unlock_reason_},
              {"cooldown_remaining_ms",
               pin_unlock_backoff_.RemainingCooldownMs()}}
      .dump();
}

namespace {

#if !(defined(CROSSDESK_PORTABLE) && CROSSDESK_PORTABLE)
std::wstring NormalizeCanonicalLowerPath(const std::filesystem::path& path) {
  std::error_code ec;
  std::filesystem::path canonical = std::filesystem::weakly_canonical(path, ec);
  std::wstring value = (ec || canonical.empty())
                           ? path.lexically_normal().wstring()
                           : canonical.wstring();
  std::transform(value.begin(), value.end(), value.begin(), [](wchar_t ch) {
    return static_cast<wchar_t>(towlower(static_cast<wint_t>(ch)));
  });
  return value;
}

bool IsRegularNonSymlinkFile(const std::filesystem::path& path) {
  const DWORD attrs = GetFileAttributesW(path.c_str());
  return attrs != INVALID_FILE_ATTRIBUTES &&
         (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0 &&
         (attrs & FILE_ATTRIBUTE_REPARSE_POINT) == 0;
}

bool VerifyInstalledServiceDirectory(const std::filesystem::path& application) {
  wchar_t directory[32768]{};
  DWORD bytes = sizeof(directory);
  if (RegGetValueW(
          HKEY_LOCAL_MACHINE,
          L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\CrossDeck",
          L"InstallLocation", RRF_RT_REG_SZ | RRF_SUBKEY_WOW6432KEY, nullptr,
          directory, &bytes) != ERROR_SUCCESS) {
    return false;
  }
  return NormalizeCanonicalLowerPath(std::filesystem::path(directory) /
                                     L"CrossDeck.exe") ==
         NormalizeCanonicalLowerPath(application);
}
#endif

bool ReadSharedSmallFile(const std::filesystem::path& path, size_t max_bytes,
                         std::string* content_out) {
  if (!content_out) return false;
  content_out->clear();
  HANDLE file = CreateFileW(
      path.c_str(), GENERIC_READ,
      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (file == INVALID_HANDLE_VALUE) return false;
  std::string buffer;
  buffer.resize(max_bytes + 1);
  DWORD bytes_read = 0;
  const BOOL ok = ReadFile(file, buffer.data(),
                           static_cast<DWORD>(buffer.size()), &bytes_read,
                           nullptr);
  CloseHandle(file);
  if (!ok || bytes_read == 0 || bytes_read > max_bytes) return false;
  buffer.resize(bytes_read);
  *content_out = std::move(buffer);
  return true;
}

bool WriteMarkerFile(const std::filesystem::path& path, const char* text) {
  HANDLE file = CreateFileW(
      path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS,
      FILE_ATTRIBUTE_NORMAL, nullptr);
  if (file == INVALID_HANDLE_VALUE) return false;
  const DWORD length = static_cast<DWORD>(std::strlen(text));
  DWORD written = 0;
  const BOOL ok = WriteFile(file, text, length, &written, nullptr);
  CloseHandle(file);
  return ok != FALSE && written == length;
}

}  // namespace

void CrossDeskServiceHost::ReapServiceUpdateProcessLocked() {
  if (service_update_process_handle_ == nullptr) return;
  if (WaitForSingleObject(service_update_process_handle_, 0) != WAIT_OBJECT_0) {
    return;
  }
  DWORD exit_code = 1;
  GetExitCodeProcess(service_update_process_handle_, &exit_code);
  CloseHandle(service_update_process_handle_);
  service_update_process_handle_ = nullptr;
  service_update_process_id_ = 0;
  service_update_exit_code_ = exit_code;
}

std::string CrossDeskServiceHost::HandleTriggerOfficialUpdate(
    const std::string& mirror_arg, DWORD client_session_id,
    HANDLE client_pipe) {
#if defined(CROSSDESK_PORTABLE) && CROSSDESK_PORTABLE
  (void)mirror_arg;
  (void)client_session_id;
  (void)client_pipe;
  return BuildErrorJson("portable_build", ERROR_NOT_SUPPORTED);
#else
  if (console_mode_ || !IsLocalSystemProcess()) {
    return BuildErrorJson("service_not_local_system", ERROR_ACCESS_DENIED);
  }

  updater::UpdateMirror mirror = updater::UpdateMirror::Auto;
  if (!mirror_arg.empty()) {
    const auto parsed = updater::TryParseUpdateMirror(mirror_arg);
    if (!parsed) {
      return BuildErrorJson("invalid_update_mirror", ERROR_INVALID_PARAMETER);
    }
    mirror = *parsed;
  }

  std::lock_guard<std::mutex> lock(service_update_mutex_);
  ReapServiceUpdateProcessLocked();
  if (service_update_process_handle_ != nullptr) {
    return BuildErrorJson("already_running", ERROR_BUSY);
  }
  const ULONGLONG now = GetTickCount64();
  if (service_update_last_trigger_tick_ != 0 &&
      now >= service_update_last_trigger_tick_ &&
      now - service_update_last_trigger_tick_ < kServiceUpdateCooldownMs) {
    return BuildErrorJson("update_rate_limited", ERROR_BUSY);
  }

  const std::wstring own_exe_str = platform::CurrentExecutablePath();
  if (own_exe_str.empty()) {
    return BuildErrorJson("service_path_unavailable", ERROR_PATH_NOT_FOUND);
  }
  const std::filesystem::path own_dir =
      std::filesystem::path(own_exe_str).parent_path();
  const std::filesystem::path app_exe = own_dir / L"CrossDeck.exe";
  const std::filesystem::path updater_exe = own_dir / L"crossdeck_updater.exe";
  if (!IsRegularNonSymlinkFile(app_exe) ||
      !IsRegularNonSymlinkFile(updater_exe) ||
      NormalizeCanonicalLowerPath(updater_exe.parent_path()) !=
          NormalizeCanonicalLowerPath(app_exe.parent_path()) ||
      !VerifyInstalledServiceDirectory(app_exe)) {
    return BuildErrorJson("unsupported_installation", ERROR_NOT_SUPPORTED);
  }

  if (!service_update_job_dir_.empty()) {
    const std::filesystem::path previous_dir(service_update_job_dir_);
    if (previous_dir.filename().wstring().rfind(L"CrossDeck-service-update-",
                                                0) == 0) {
      std::error_code ignored;
      std::filesystem::remove_all(previous_dir, ignored);
    }
    service_update_job_dir_.clear();
  }

  // Create a SY/BA-only private job directory in ProgramData.
  PWSTR program_data = nullptr;
  if (FAILED(SHGetKnownFolderPath(FOLDERID_ProgramData, 0, nullptr,
                                  &program_data)) ||
      program_data == nullptr) {
    return BuildErrorJson("program_data_unavailable", ERROR_PATH_NOT_FOUND);
  }
  const std::filesystem::path base_dir(program_data);
  CoTaskMemFree(program_data);

  GUID job_guid{};
  wchar_t guid_text[40]{};
  if (FAILED(CoCreateGuid(&job_guid)) ||
      StringFromGUID2(job_guid, guid_text, 40) == 0) {
    return BuildErrorJson("create_guid_failed", ERROR_GEN_FAILURE);
  }
  const std::filesystem::path job_dir =
      base_dir / (L"CrossDeck-service-update-" + std::wstring(guid_text));

  PSECURITY_DESCRIPTOR descriptor = nullptr;
  constexpr wchar_t kPrivateUpdateDirSddl[] =
      L"O:BAG:BAD:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)";
  if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
          kPrivateUpdateDirSddl, SDDL_REVISION_1, &descriptor, nullptr)) {
    return BuildErrorJson("update_dir_acl_failed", GetLastError());
  }
  SECURITY_ATTRIBUTES dir_sa{sizeof(dir_sa), descriptor, FALSE};
  const BOOL created_dir = CreateDirectoryW(job_dir.c_str(), &dir_sa);
  const DWORD dir_err = created_dir ? ERROR_SUCCESS : GetLastError();
  LocalFree(descriptor);
  if (!created_dir) {
    return BuildErrorJson("create_update_dir_failed", dir_err);
  }

  const DWORD dir_attrs = GetFileAttributesW(job_dir.c_str());
  if (dir_attrs == INVALID_FILE_ATTRIBUTES ||
      (dir_attrs & FILE_ATTRIBUTE_DIRECTORY) == 0 ||
      (dir_attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
    std::error_code ignored;
    std::filesystem::remove_all(job_dir, ignored);
    return BuildErrorJson("update_dir_reparse_rejected", ERROR_ACCESS_DENIED);
  }

  const std::filesystem::path relocated_updater =
      job_dir / L"crossdeck_updater.exe";
  if (!CopyFileW(updater_exe.c_str(), relocated_updater.c_str(), TRUE)) {
    const DWORD copy_err = GetLastError();
    std::error_code ignored;
    std::filesystem::remove_all(job_dir, ignored);
    return BuildErrorJson("stage_updater_failed", copy_err);
  }

  // Pin the relocated helper read-only while launching so it cannot be swapped.
  HANDLE pin_handle = CreateFileW(
      relocated_updater.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (pin_handle == INVALID_HANDLE_VALUE) {
    const DWORD pin_err = GetLastError();
    std::error_code ignored;
    std::filesystem::remove_all(job_dir, ignored);
    return BuildErrorJson("pin_updater_failed", pin_err);
  }

  ULONG caller_pid = 0;
  GetNamedPipeClientProcessId(client_pipe, &caller_pid);
  const bool service_restart_mode =
      (caller_pid != 0 && caller_pid == unattended_process_id_.load()) ||
      IsUnattendedEnabled();
  const std::wstring restart_mode =
      service_restart_mode ? L"service" : L"interactive";
  const std::string mirror_key(updater::UpdateMirrorToKey(mirror));

  std::wstring command_line =
      QuoteWindowsArgument(relocated_updater.wstring()) +
      L" --service-update " + QuoteWindowsArgument(job_dir.wstring()) + L" " +
      QuoteWindowsArgument(app_exe.wstring()) + L" --mirror=" +
      Utf8ToWide(mirror_key) + L" --restart-mode=" + restart_mode +
      L" --restart-session=" + std::to_wstring(client_session_id);

  STARTUPINFOW startup{};
  startup.cb = sizeof(startup);
  PROCESS_INFORMATION process{};
  const BOOL launched = CreateProcessW(
      relocated_updater.c_str(), command_line.data(), nullptr, nullptr, FALSE,
      CREATE_NO_WINDOW | DETACHED_PROCESS, nullptr, job_dir.c_str(), &startup,
      &process);
  const DWORD launch_err = launched ? ERROR_SUCCESS : GetLastError();
  CloseHandle(pin_handle);
  if (!launched) {
    std::error_code ignored;
    std::filesystem::remove_all(job_dir, ignored);
    return BuildErrorJson("launch_updater_failed", launch_err);
  }

  CloseHandle(process.hThread);
  service_update_process_handle_ = process.hProcess;
  service_update_process_id_ = process.dwProcessId;
  service_update_exit_code_ = STILL_ACTIVE;
  service_update_last_trigger_tick_ = now;
  service_update_job_dir_ = job_dir.wstring();

  LOG_INFO(
      "Started silent official service update: pid={}, mirror={}, "
      "restart_mode={}, session_id={}",
      process.dwProcessId, mirror_key,
      service_restart_mode ? "service" : "interactive", client_session_id);
  return Json{{"ok", true},
              {"started", true},
              {"pid", process.dwProcessId},
              {"mirror", mirror_key}}
      .dump();
#endif
}

std::string CrossDeskServiceHost::HandleServiceUpdateStatus() {
  std::lock_guard<std::mutex> lock(service_update_mutex_);
  ReapServiceUpdateProcessLocked();
  const bool active = service_update_process_handle_ != nullptr;

  if (service_update_job_dir_.empty()) {
    return Json{{"ok", true},
                {"active", false},
                {"stage", "idle"},
                {"progress", 0},
                {"current_version", ""},
                {"target_version", ""},
                {"estimated_restart_seconds", 0},
                {"error_code", ""},
                {"reason", ""}}
        .dump();
  }

  std::string raw;
  const std::filesystem::path status_path =
      std::filesystem::path(service_update_job_dir_) / L"status.json";
  if (ReadSharedSmallFile(status_path, 16384, &raw) &&
      IsJsonNestingWithinLimit(raw)) {
    auto parsed = Json::parse(raw, nullptr, false);
    if (parsed.is_object()) {
      std::string stage = parsed.value("stage", std::string("checking"));
      int progress = parsed.value("progress", 0);
      std::string current_version = parsed.value("current_version", std::string());
      std::string target_version = parsed.value("target_version", std::string());
      int restart_seconds = parsed.value("estimated_restart_seconds", 0);
      std::string error_code = parsed.value("error_code", std::string());
      std::string reason = parsed.value("reason", std::string());
      if (!active && stage != "up_to_date" && stage != "failed" &&
          stage != "idle" && service_update_exit_code_ != 0) {
        stage = "failed";
        if (error_code.empty()) error_code = "updater_exited";
        if (reason.empty()) {
          reason = "Service updater exited with code " +
                   std::to_string(service_update_exit_code_);
        }
      }
      return Json{{"ok", true},
                  {"active", active},
                  {"stage", stage},
                  {"progress", (std::max)(0, (std::min)(100, progress))},
                  {"current_version", current_version},
                  {"target_version", target_version},
                  {"estimated_restart_seconds", (std::max)(0, restart_seconds)},
                  {"error_code", error_code},
                  {"reason", reason}}
          .dump();
    }
  }

  if (active) {
    return Json{{"ok", true},
                {"active", true},
                {"stage", "checking"},
                {"progress", 0},
                {"current_version", ""},
                {"target_version", ""},
                {"estimated_restart_seconds", 0},
                {"error_code", ""},
                {"reason", ""}}
        .dump();
  }

  if (service_update_exit_code_ == 0) {
    return Json{{"ok", true},
                {"active", false},
                {"stage", "idle"},
                {"progress", 100},
                {"current_version", ""},
                {"target_version", ""},
                {"estimated_restart_seconds", 0},
                {"error_code", ""},
                {"reason", ""}}
        .dump();
  }

  return Json{{"ok", true},
              {"active", false},
              {"stage", "failed"},
              {"progress", 0},
              {"current_version", ""},
              {"target_version", ""},
              {"estimated_restart_seconds", 0},
              {"error_code", "updater_exited"},
              {"reason", "Service updater exited with code " +
                             std::to_string(service_update_exit_code_)}}
      .dump();
}

std::string CrossDeskServiceHost::HandleServiceUpdateCancel() {
  std::lock_guard<std::mutex> lock(service_update_mutex_);
  ReapServiceUpdateProcessLocked();
  if (service_update_job_dir_.empty()) {
    return Json{{"ok", true}, {"cancelled", false}}.dump();
  }
  const bool written = WriteMarkerFile(
      std::filesystem::path(service_update_job_dir_) / L"cancel", "cancel\n");
  return Json{{"ok", written}, {"cancelled", written}}.dump();
}

std::string CrossDeskServiceHost::HandleServiceUpdateAckRestart() {
  std::lock_guard<std::mutex> lock(service_update_mutex_);
  ReapServiceUpdateProcessLocked();
  if (service_update_job_dir_.empty()) {
    return Json{{"ok", true}, {"acked", false}}.dump();
  }
  const bool written = WriteMarkerFile(
      std::filesystem::path(service_update_job_dir_) / L"restart-acked",
      "acked\n");
  return Json{{"ok", written}, {"acked", written}}.dump();
}

ServiceRegistrationState QueryCrossDeskServiceRegistration(
    const std::wstring& binary_path, DWORD* error_code, DWORD* start_type,
    bool* matches_binary) {
  if (matches_binary) *matches_binary = false;
  if (error_code) *error_code = ERROR_SUCCESS;
  if (start_type) *start_type = SERVICE_DEMAND_START;
  const auto failed = [error_code](DWORD error) {
    if (error_code) *error_code = error;
    return ServiceRegistrationState::query_failed;
  };
  SC_HANDLE manager = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
  if (!manager) return failed(GetLastError());
  SC_HANDLE service =
      OpenServiceW(manager, kCrossDeskServiceName, SERVICE_QUERY_CONFIG);
  const DWORD open_error = service ? ERROR_SUCCESS : GetLastError();
  CloseServiceHandle(manager);
  if (!service) {
    return open_error == ERROR_SERVICE_DOES_NOT_EXIST
               ? ServiceRegistrationState::not_installed
               : failed(open_error);
  }

  // QueryServiceConfig documents an 8 KiB maximum. A single query also avoids
  // a size-query race with an installer changing the registration.
  alignas(QUERY_SERVICE_CONFIGW) BYTE buffer[8192]{};
  auto* config = reinterpret_cast<QUERY_SERVICE_CONFIGW*>(buffer);
  DWORD needed = 0;
  const bool queried = QueryServiceConfigW(service, config, sizeof(buffer),
                                           &needed) != FALSE;
  const DWORD query_error = queried ? ERROR_SUCCESS : GetLastError();
  CloseServiceHandle(service);
  if (!queried) return failed(query_error);
  if (start_type) *start_type = config->dwStartType;

  if (!config->lpBinaryPathName || binary_path.empty()) {
    return ServiceRegistrationState::repair_required;
  }
  const DWORD expanded_size =
      ExpandEnvironmentStringsW(config->lpBinaryPathName, nullptr, 0);
  if (!expanded_size) return failed(GetLastError());
  std::vector<wchar_t> expanded(expanded_size);
  const DWORD expanded_length = ExpandEnvironmentStringsW(
      config->lpBinaryPathName, expanded.data(), expanded_size);
  if (!expanded_length) return failed(GetLastError());
  if (expanded_length > expanded_size) return failed(ERROR_INSUFFICIENT_BUFFER);
  const std::wstring command(expanded.data());
  const auto first = command.find_first_not_of(L" \t");
  if (first == std::wstring::npos)
    return ServiceRegistrationState::repair_required;
  int argc = 0;
  LPWSTR* argv = CommandLineToArgvW(command.c_str() + first, &argc);
  if (!argv) return failed(GetLastError());
  const bool valid_command = argc == 2 && std::wstring(argv[1]) == L"--service";
  const std::filesystem::path registered = argc > 0 ? argv[0] : L"";
  LocalFree(argv);
  const std::filesystem::path expected(binary_path);
  const auto registered_path = registered.lexically_normal().make_preferred().wstring();
  const auto expected_path = expected.lexically_normal().make_preferred().wstring();
  if (!valid_command ||
      CompareStringOrdinal(registered_path.c_str(), -1, expected_path.c_str(),
                           -1, TRUE) != CSTR_EQUAL) {
    return ServiceRegistrationState::repair_required;
  }
  if (matches_binary) *matches_binary = true;
  std::error_code error;
  if (config->dwStartType == SERVICE_DISABLED ||
      !std::filesystem::is_regular_file(expected, error) ||
      !std::filesystem::is_regular_file(
          expected.parent_path() / L"crossdeck_session_helper.exe", error)) {
    return ServiceRegistrationState::repair_required;
  }
  return ServiceRegistrationState::current;
}

namespace {

using ServiceHandle = std::unique_ptr<std::remove_pointer_t<SC_HANDLE>,
                                      decltype(&CloseServiceHandle)>;

ServiceInstallResult RegisterService(const std::wstring& binary_path, DWORD start_type) {
  const std::wstring command = L"\"" + binary_path + L"\" --service";
  // Updating an existing registration does not require permission to create
  // services. Request only the rights used for configuration, ACL and recovery.
  constexpr DWORD access = SERVICE_CHANGE_CONFIG | SERVICE_START | READ_CONTROL | WRITE_DAC;
  ServiceHandle manager(OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT),
                        CloseServiceHandle);
  if (!manager) return {GetLastError(), "OpenSCManagerW"};

  ServiceHandle service(OpenServiceW(manager.get(), kCrossDeskServiceName, access),
                        CloseServiceHandle);
  if (!service) {
    const DWORD error = GetLastError();
    if (error != ERROR_SERVICE_DOES_NOT_EXIST) return {error, "OpenServiceW"};

    ServiceHandle creator(OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CREATE_SERVICE),
                          CloseServiceHandle);
    if (!creator) return {GetLastError(), "OpenSCManagerW (create)"};
    service.reset(CreateServiceW(
        creator.get(), kCrossDeskServiceName, kCrossDeskServiceDisplayName,
        access, SERVICE_WIN32_OWN_PROCESS, start_type, SERVICE_ERROR_NORMAL,
        command.c_str(), nullptr, nullptr, nullptr, nullptr, nullptr));
    if (!service) return {GetLastError(), "CreateServiceW"};
  } else if (!ChangeServiceConfigW(service.get(), SERVICE_NO_CHANGE, start_type,
                                   SERVICE_NO_CHANGE, command.c_str(),
                                   nullptr, nullptr, nullptr, nullptr, nullptr,
                                   kCrossDeskServiceDisplayName)) {
    return {GetLastError(), "ChangeServiceConfigW"};
  }

  const auto grant = GrantCrossDeskServiceStartAccessToAuthenticatedUsers(service.get());
  if (grant.error) return grant;

  SC_ACTION actions[] = {{SC_ACTION_RESTART, 5000},
                         {SC_ACTION_RESTART, 15000},
                         {SC_ACTION_RESTART, 60000}};
  SERVICE_FAILURE_ACTIONSW recovery{};
  recovery.dwResetPeriod = 86400;
  recovery.cActions = static_cast<DWORD>(sizeof(actions) / sizeof(actions[0]));
  recovery.lpsaActions = actions;
  if (!ChangeServiceConfig2W(service.get(), SERVICE_CONFIG_FAILURE_ACTIONS, &recovery)) {
    return {GetLastError(), "ChangeServiceConfig2W (recovery)"};
  }
  return {};
}

ServiceInstallResult InstallFromCommand(const std::wstring& binary_path) {
  if (binary_path.empty()) return {ERROR_PATH_NOT_FOUND, "Locate service executable"};
  const std::filesystem::path service(binary_path);
  std::error_code ec;
  if (!std::filesystem::is_regular_file(service, ec))
    return {ec ? static_cast<DWORD>(ec.value()) : ERROR_FILE_NOT_FOUND, "Check service executable"};
  if (!std::filesystem::is_regular_file(service.parent_path() / L"crossdeck_session_helper.exe", ec))
    return {ec ? static_cast<DWORD>(ec.value()) : ERROR_FILE_NOT_FOUND, "Check session helper"};

  // Wait out a concurrent CLI or the final handles of a previous uninstall.
  // Each SCM attempt releases all handles before sleeping.
  const auto deadline = GetTickCount64() + 5000;
  platform::SingleInstanceGuard guard;
  std::string reason;
  for (;;) {
    const auto state = guard.TryAcquire(platform::InstanceRole::kServiceCli, reason);
    if (state == platform::InstanceResult::kAcquired) break;
    if (state == platform::InstanceResult::kError) return {ERROR_GEN_FAILURE, reason};
    if (GetTickCount64() >= deadline) return {ERROR_BUSY, "Acquire service command lock"};
    Sleep(100);
  }

  const DWORD start_type = IsUnattendedEnabled() ? SERVICE_AUTO_START : SERVICE_DEMAND_START;
  for (;;) {
    const auto result = RegisterService(binary_path, start_type);
    if ((result.error != ERROR_SERVICE_MARKED_FOR_DELETE &&
         result.error != ERROR_SERVICE_DATABASE_LOCKED &&
         result.error != ERROR_SERVICE_EXISTS) || GetTickCount64() >= deadline) {
      return result;
    }
    Sleep(200);
  }
}

}  // namespace

int RunServiceInstallCommand(const std::wstring& binary_path) {
  // The installer captures console output even when the user log is unwritable.
  std::shared_ptr<spdlog::logger> logger;
  try {
    PathManager paths("CrossDeck");
    InitLogger(paths.GetLogPath(), "crossdesk-service-cli");
    logger = get_logger();
    logger->info("Registering CrossDeck service");
  } catch (const std::exception& error) {
    std::cerr << "Cannot open service command log: " << error.what() << '\n';
  }

  const auto result = InstallFromCommand(binary_path);
  if (result.error) {
    if (logger) logger->error("{} failed, error={}", result.step, result.error);
    else std::cerr << result.step << " failed, error=" << result.error << '\n';
  } else {
    if (logger) logger->info("CrossDeck service registered");
    std::cout << "install ok\n";
  }
  return static_cast<int>(result.error);
}

int RunServicePurgeCommand(bool include_app_data) {
  // Never open a log sink in the directories being removed.
  platform::SingleInstanceGuard command, gui;
  const auto service = platform::SiblingExecutablePath(L"crossdeck_service.exe");
  std::string error;
  if (command.TryAcquire(platform::InstanceRole::kServiceCli, error) !=
          platform::InstanceResult::kAcquired ||
      gui.TryAcquire(platform::InstanceRole::kClient, error) !=
          platform::InstanceResult::kAcquired ||
      SharedHostIdentity::GuiPresent() ||
      QueryCrossDeskServiceRegistration(service.wstring()) !=
          ServiceRegistrationState::not_installed) {
    std::cerr << "Close CrossDeck and remove its service before deleting the machine profile.\n";
    return 1;
  }
  const auto result = include_app_data
      ? RemoveUninstallData()
      : unattended_detail::RemovePrivateDirectory(UnattendedDataPath());
  if (result) std::cerr << "Could not delete CrossDeck data (Win32 " << result << ").\n";
  return static_cast<int>(result);
}

bool InstallCrossDeskService(const std::wstring& binary_path) {
  return InstallCrossDeskService(binary_path, IsUnattendedEnabled() ? SERVICE_AUTO_START
                                                                  : SERVICE_DEMAND_START);
}

bool InstallCrossDeskService(const std::wstring& binary_path, DWORD start_type) {
  const auto result = RegisterService(binary_path, start_type);
  if (result.error) LOG_ERROR("{} failed, error={}", result.step, result.error);
  return result.error == ERROR_SUCCESS;
}

bool SetCrossDeskServiceAutoStart(bool enabled) {
  return SetCrossDeskServiceStartType(enabled ? SERVICE_AUTO_START : SERVICE_DEMAND_START);
}

bool SetCrossDeskServiceStartType(DWORD start_type) {
  SC_HANDLE manager = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
  if (!manager) return false;
  SC_HANDLE service =
      OpenServiceW(manager, kCrossDeskServiceName, SERVICE_CHANGE_CONFIG);
  const DWORD open_error = service ? ERROR_SUCCESS : GetLastError();
  CloseServiceHandle(manager);
  if (!service) return start_type == SERVICE_DEMAND_START && open_error == ERROR_SERVICE_DOES_NOT_EXIST;
  const bool changed =
      ChangeServiceConfigW(service, SERVICE_NO_CHANGE, start_type,
                           SERVICE_NO_CHANGE, nullptr, nullptr, nullptr,
                           nullptr, nullptr, nullptr, nullptr) != FALSE;
  CloseServiceHandle(service);
  return changed;
}

bool RepairCrossDeskService(const std::wstring& binary_path) {
  const std::filesystem::path service_path(binary_path);
  std::error_code error;
  if (!std::filesystem::is_regular_file(service_path, error) ||
      !std::filesystem::is_regular_file(
          service_path.parent_path() / L"crossdeck_session_helper.exe", error)) {
    LOG_ERROR("Service repair failed: service binaries missing");
    return false;
  }
  // If the old process cannot stop, leave its path registered so the next
  // launch can still detect and retry the relocation.
  return StopCrossDeskService() && InstallCrossDeskService(binary_path) &&
         StartAndWaitForCrossDeskService() &&
         QueryCrossDeskServiceRegistration(binary_path) == ServiceRegistrationState::current;
}

bool StartAndWaitForCrossDeskService() {
  if (!StartCrossDeskService()) return false;
  const ULONGLONG deadline = GetTickCount64() + 10000;
  while (GetTickCount64() < deadline) {
    const auto response = Json::parse(QueryCrossDeskService("ping", 500),
                                      nullptr, false);
    if (response.is_object() && response.value("ok", false) &&
        response.value("reply", std::string{}) == "pong") {
      return true;
    }
    Sleep(100);
  }
  LOG_ERROR("Windows service did not become ready");
  return false;
}

bool StartCrossDeskService() {
  SC_HANDLE manager = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
  if (manager == nullptr) {
    LOG_ERROR("OpenSCManagerW failed, error={}", GetLastError());
    return false;
  }

  SC_HANDLE service =
      OpenServiceW(manager, kCrossDeskServiceName, SERVICE_START);
  if (service == nullptr) {
    DWORD error = GetLastError();
    if (error != ERROR_SERVICE_DOES_NOT_EXIST) {
      LOG_ERROR("OpenServiceW failed, error={}", error);
    }
    CloseServiceHandle(manager);
    return false;
  }

  bool success = StartServiceW(service, 0, nullptr) != FALSE;
  DWORD error = success ? ERROR_SUCCESS : GetLastError();
  if (!success && error != ERROR_SERVICE_ALREADY_RUNNING) {
    LOG_ERROR("StartServiceW failed, error={}", error);
  }

  CloseServiceHandle(service);
  CloseServiceHandle(manager);
  return success || error == ERROR_SERVICE_ALREADY_RUNNING;
}

bool StopCrossDeskService(DWORD timeout_ms) {
  SC_HANDLE manager = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
  if (manager == nullptr) {
    LOG_ERROR("OpenSCManagerW failed, error={}", GetLastError());
    return false;
  }

  SC_HANDLE service = OpenServiceW(manager, kCrossDeskServiceName,
                                   SERVICE_STOP | SERVICE_QUERY_STATUS);
  if (service == nullptr) {
    DWORD error = GetLastError();
    CloseServiceHandle(manager);
    if (error == ERROR_SERVICE_DOES_NOT_EXIST) {
      return true;
    }
    LOG_ERROR("OpenServiceW failed, error={}", error);
    return false;
  }

  SERVICE_STATUS_PROCESS status{};
  DWORD bytes_needed = 0;
  QueryServiceStatusEx(service, SC_STATUS_PROCESS_INFO,
                       reinterpret_cast<LPBYTE>(&status), sizeof(status),
                       &bytes_needed);

  if (status.dwCurrentState != SERVICE_STOPPED &&
      status.dwCurrentState != SERVICE_STOP_PENDING) {
    SERVICE_STATUS service_status{};
    if (!ControlService(service, SERVICE_CONTROL_STOP, &service_status)) {
      DWORD error = GetLastError();
      if (error != ERROR_SERVICE_NOT_ACTIVE) {
        LOG_ERROR("ControlService failed, error={}", error);
        CloseServiceHandle(service);
        CloseServiceHandle(manager);
        return false;
      }
    }
  }

  const auto deadline = GetTickCount64() + timeout_ms;
  while (GetTickCount64() < deadline) {
    if (!QueryServiceStatusEx(service, SC_STATUS_PROCESS_INFO,
                              reinterpret_cast<LPBYTE>(&status), sizeof(status),
                              &bytes_needed)) {
      LOG_ERROR("QueryServiceStatusEx failed, error={}", GetLastError());
      CloseServiceHandle(service);
      CloseServiceHandle(manager);
      return false;
    }

    if (status.dwCurrentState == SERVICE_STOPPED) {
      CloseServiceHandle(service);
      CloseServiceHandle(manager);
      return true;
    }
    Sleep(200);
  }

  CloseServiceHandle(service);
  CloseServiceHandle(manager);
  return false;
}

bool UninstallCrossDeskService() {
  if (!SetUnattendedEnabled(false)) return false;
  SC_HANDLE manager = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_ALL_ACCESS);
  if (manager == nullptr) {
    LOG_ERROR("OpenSCManagerW failed, error={}", GetLastError());
    return false;
  }

  SC_HANDLE service =
      OpenServiceW(manager, kCrossDeskServiceName,
                   DELETE | SERVICE_STOP | SERVICE_QUERY_STATUS);
  if (service == nullptr) {
    DWORD error = GetLastError();
    CloseServiceHandle(manager);
    if (error == ERROR_SERVICE_DOES_NOT_EXIST) {
      return true;
    }
    LOG_ERROR("OpenServiceW failed, error={}", error);
    return false;
  }

  if (!StopCrossDeskService()) {
    CloseServiceHandle(service);
    CloseServiceHandle(manager);
    return false;
  }

  bool success = DeleteService(service) != FALSE;
  if (!success) {
    LOG_ERROR("DeleteService failed, error={}", GetLastError());
  }

  CloseServiceHandle(service);
  CloseServiceHandle(manager);
  return success;
}

std::string QueryCrossDeskService(const std::string& command,
                                  DWORD timeout_ms) {
  return QueryNamedPipeMessage(kCrossDeskServicePipeName, command, timeout_ms);
}

namespace {
std::string QueryDesktopInput(const std::string& command, DWORD timeout_ms) {
  const ULONGLONG deadline = GetTickCount64() + timeout_ms;
  for (;;) {
    const auto now = GetTickCount64();
    if (now >= deadline) return BuildErrorJson("secure_input_helper_not_ready", ERROR_NOT_READY);
    const std::string response = QueryCrossDeskService(
        command, static_cast<DWORD>(deadline - now));
    const auto json = Json::parse(response, nullptr, false);
    if (!json.is_object() || json.value("ok", false)) return response;
    const std::string error = json.value("error", "");
    // Retry only explicit pre-injection rejections during helper startup.
    // Never replay an uncertain timeout or a partially injected mouse action.
    // The SYSTEM helper may now be starting for an elevated application on
    // Default too. Old services still reject that with secure_input_not_active;
    // preserve their ordinary-desktop return instead of retrying indefinitely.
    if (!IsDesktopInputSetupPending(error) ||
        (error == "secure_input_not_active" &&
         IsCurrentSessionUserDesktopActive())) {
      return response;
    }
    const auto remaining = pipe_deadline_detail::Remaining(deadline);
    if (remaining == 0) return response;
    Sleep((std::min)(DWORD{10}, remaining));
  }
}
}  // namespace

std::string SendCrossDeskSecureDesktopKeyInput(int key_code, bool is_down,
                                               uint32_t scan_code,
                                               bool extended,
                                               DWORD timeout_ms) {
  return QueryDesktopInput(BuildSecureDesktopKeyboardIpcCommand(
                                   key_code, is_down, scan_code, extended),
                               timeout_ms);
}

std::string SendCrossDeskSecureDesktopMouseInput(int x, int y, int wheel,
                                                 int flag, bool relative, DWORD timeout_ms) {
  return QueryDesktopInput(
      BuildSecureDesktopMouseIpcCommand(x, y, wheel, flag, relative), timeout_ms);
}

std::string SendCrossDeskSecureDesktopTextInput(const std::string& text,
                                                DWORD timeout_ms) {
  return QueryDesktopInput(BuildSecureTextInputCommand(text), timeout_ms);
}

std::string QueryCrossDeskUnlockProviderInfo(DWORD timeout_ms) {
  return QueryCrossDeskService(kCrossDeskUnlockProviderInfoCommand, timeout_ms);
}

bool SyncCrossDeskInjectedInputMarkersFromService(DWORD timeout_ms) {
  const std::string reply =
      QueryCrossDeskService(kInputMarkersCommand, timeout_ms);
  if (reply.empty() || !IsJsonNestingWithinLimit(reply)) return false;
  const Json parsed = Json::parse(reply, nullptr, false);
  if (!parsed.is_object() || !parsed.value("ok", false) ||
      !parsed.contains("keyboard_marker") || !parsed.contains("mouse_marker") ||
      !parsed["keyboard_marker"].is_number_unsigned() ||
      !parsed["mouse_marker"].is_number_unsigned()) {
    return false;
  }
  return SetInjectedInputMarkers(
      static_cast<std::uintptr_t>(parsed["keyboard_marker"].get<uint64_t>()),
      static_cast<std::uintptr_t>(parsed["mouse_marker"].get<uint64_t>()));
}

}  // namespace crossdesk
