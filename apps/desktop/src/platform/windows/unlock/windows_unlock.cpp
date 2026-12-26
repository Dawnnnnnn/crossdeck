#include "windows_unlock.h"

#include <sddl.h>
#include <aclapi.h>
#include <dpapi.h>
#include <wtsapi32.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

#include "../service/named_pipe_deadline.h"

#define CROSSDESK_PIN_UNLOCK_POLICY_ONLY
#include "../service/session_helper_main.cpp"
#undef CROSSDESK_PIN_UNLOCK_POLICY_ONLY

namespace crossdesk::windows_unlock {
namespace {
constexpr wchar_t kMapping[] = L"Local\\CrossDeck.Unlock.Handoff.v2";
constexpr wchar_t kServicePipeName[] = L"\\\\.\\pipe\\CrossDeckService";
constexpr char kServiceUnlockProviderInfoCmd[] = "unlock-provider-info";
constexpr char kServicePinUnlockCmdPrefix[] = "pin-unlock:";
constexpr char kServicePinUnlockStatusCmdPrefix[] = "pin-unlock-status:";
constexpr DWORD kServiceProviderProbeTimeoutMs = 250;
constexpr DWORD kServicePinStartTimeoutMs = 1500;
constexpr DWORD kServicePinStatusTimeoutMs = 1000;
constexpr ULONGLONG kPinWorkerPollBudgetMs = 20000;
constexpr ULONGLONG kPinRequestLifetimeMs = 24000;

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

std::string WideToUtf8Local(const std::wstring& wide) {
  if (wide.empty()) return {};
  const int needed = WideCharToMultiByte(CP_UTF8, 0, wide.data(),
                                         static_cast<int>(wide.size()), nullptr,
                                         0, nullptr, nullptr);
  if (needed <= 0) return {};
  std::string result(static_cast<size_t>(needed), '\0');
  if (WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()),
                          result.data(), needed, nullptr, nullptr) != needed) {
    return {};
  }
  return result;
}

std::string ReadLastLoggedOnProviderFromRegistry() {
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
  std::wstring wide(buffer);
  return WideToUtf8Local(wide);
}

bool QueryServicePipe(const std::string& command, DWORD timeout_ms,
                      std::string* response_out, std::string* error_out) {
  std::vector<uint8_t> bytes;
  std::string err;
  DWORD code = ERROR_SUCCESS;
  if (!crossdesk::QueryNamedPipeWithDeadline(kServicePipeName, command,
                                             timeout_ms, &bytes, &err, &code)) {
    if (error_out) *error_out = err;
    return false;
  }
  if (response_out) {
    response_out->assign(reinterpret_cast<const char*>(bytes.data()),
                         bytes.size());
  }
  return true;
}

enum Phase : LONG { preparing, ready, consumed, rejected, completed, cancelled };
struct Grant {
  LONG phase;
  DWORD logon_pid;
  ULONGLONG issued;
  char nonce[64];
  DWORD password_size;
  BYTE encrypted[1024];  // Multiple of CRYPTPROTECTMEMORY_BLOCK_SIZE.
};
static_assert(sizeof(PasswordBuffer::text) <= sizeof(Grant::encrypted));

struct Mapping {
  HANDLE handle = nullptr;
  Grant* grant = nullptr;
  ~Mapping() {
    if (grant) UnmapViewOfFile(grant);
    if (handle) CloseHandle(handle);
  }
  bool Open() {
    handle = OpenFileMappingW(FILE_MAP_READ | FILE_MAP_WRITE | READ_CONTROL, FALSE, kMapping);
    if (handle) grant = static_cast<Grant*>(MapViewOfFile(handle, FILE_MAP_WRITE, 0, 0, sizeof(Grant)));
    return grant != nullptr;
  }
};

bool ValidKey(const std::string& key) {
  return key.size() == 64 && std::all_of(key.begin(), key.end(), [](char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
  });
}

DWORD LogonProcess(DWORD session) {
  WTS_PROCESS_INFOW* processes = nullptr;
  DWORD count = 0;
  if (!WTSEnumerateProcessesW(WTS_CURRENT_SERVER_HANDLE, 0, 1, &processes, &count)) return 0;
  DWORD pid = 0;
  for (DWORD i = 0; i < count; ++i) {
    const auto& process = processes[i];
    if (process.SessionId == session && process.pProcessName &&
        _wcsicmp(process.pProcessName, L"LogonUI.exe") == 0) {
      pid = process.ProcessId;
      break;
    }
  }
  WTSFreeMemory(processes);
  return pid;
}

bool CurrentConsole(DWORD& session) {
  return ProcessIdToSessionId(GetCurrentProcessId(), &session) && session != 0 &&
         session == WTSGetActiveConsoleSessionId();
}

std::vector<BYTE> TokenUserInfo(HANDLE token) {
  DWORD size = 0;
  GetTokenInformation(token, TokenUser, nullptr, 0, &size);
  std::vector<BYTE> info(size);
  if (!size || !GetTokenInformation(token, TokenUser, info.data(), size, &size))
    info.clear();
  return info;
}

std::vector<BYTE> EffectiveUser() {
  HANDLE token = nullptr;
  if (!OpenThreadToken(GetCurrentThread(), TOKEN_QUERY, TRUE, &token) &&
      (GetLastError() != ERROR_NO_TOKEN ||
       !OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token))) return {};
  auto info = TokenUserInfo(token);
  CloseHandle(token);
  return info;
}

}  // namespace

ConsoleUser::ConsoleUser() {
  DWORD session;
  if (!CurrentConsole(session)) return;
  auto info = EffectiveUser();
  if (info.empty()) return;
  if (IsWellKnownSid(reinterpret_cast<TOKEN_USER*>(info.data())->User.Sid, WinLocalSystemSid)) {
    HANDLE token = nullptr;
    if (!WTSQueryUserToken(session, &token)) return;
    impersonating_ = ImpersonateLoggedOnUser(token) != FALSE;
    CloseHandle(token);
    valid_ = impersonating_;
  } else {
    valid_ = true;
  }
}

ConsoleUser::~ConsoleUser() {
  if (impersonating_ && !RevertToSelf()) std::terminate();
}

std::wstring AccountSid() {
  auto info = EffectiveUser();
  LPWSTR text = nullptr;
  if (info.empty() || !ConvertSidToStringSidW(
      reinterpret_cast<TOKEN_USER*>(info.data())->User.Sid, &text)) return {};
  std::wstring value(text);
  LocalFree(text);
  return value;
}

bool ConsoleLocked() {
  DWORD session;
  if (!CurrentConsole(session)) return false;
  LPWSTR data = nullptr;
  DWORD bytes = 0;
  if (!WTSQuerySessionInformationW(WTS_CURRENT_SERVER_HANDLE, session,
                                   WTSSessionInfoEx, &data, &bytes)) return false;
  const auto* info = reinterpret_cast<WTSINFOEXW*>(data);
  const bool locked = info && bytes >= sizeof(*info) && info->Level == 1 &&
      info->Data.WTSInfoExLevel1.SessionId == session &&
      info->Data.WTSInfoExLevel1.SessionState == WTSActive &&
      info->Data.WTSInfoExLevel1.SessionFlags == WTS_SESSIONSTATE_LOCK &&
      info->Data.WTSInfoExLevel1.UserName[0];
  WTSFreeMemory(data);
  return locked;
}

bool ProviderInstalled() {
  const std::wstring path = std::wstring(L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Authentication\\Credential Providers\\") + kProviderId;
  HKEY key;
  if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, path.c_str(), 0,
                    KEY_READ | KEY_WOW64_64KEY, &key) != ERROR_SUCCESS) return false;
  RegCloseKey(key);
  return true;
}

bool StandardPasswordProviderAvailable() {
  const std::wstring path =
      std::wstring(L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Authentication\\Credential Providers\\") +
      kWindowsPasswordProviderClsidW;
  HKEY key = nullptr;
  if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, path.c_str(), 0,
                    KEY_READ | KEY_WOW64_64KEY, &key) != ERROR_SUCCESS) {
    return false;
  }
  DWORD disabled = 0;
  DWORD type = 0;
  DWORD bytes = sizeof(disabled);
  const LONG rc = RegQueryValueExW(key, L"Disabled", nullptr, &type,
                                   reinterpret_cast<LPBYTE>(&disabled), &bytes);
  RegCloseKey(key);
  return !(rc == ERROR_SUCCESS && type == REG_DWORD && disabled != 0);
}

UnlockProviderInfo QueryUnlockProviderInfo(bool probe_service) {
  UnlockProviderInfo info;
  info.last_logged_on_provider = ReadLastLoggedOnProviderFromRegistry();
  info.standard_password_provider_available =
      StandardPasswordProviderAvailable();
  info.custom_credential_provider_installed = ProviderInstalled();

  if (probe_service) {
    std::string reply;
    if (QueryServicePipe(kServiceUnlockProviderInfoCmd,
                         kServiceProviderProbeTimeoutMs, &reply, nullptr) &&
        detail::ExtractFlatJsonBool(reply, "ok", false)) {
      info.pin_unlock_supported =
          detail::ExtractFlatJsonBool(reply, "pin_unlock_supported", false);
      info.cooldown_remaining_ms =
          detail::ExtractFlatJsonUint64(reply, "cooldown_remaining_ms", 0);
      if (info.last_logged_on_provider.empty()) {
        info.last_logged_on_provider =
            detail::ExtractFlatJsonString(reply, "last_logged_on_provider");
      }
    }
  }

  const UnlockMode detected =
      DefaultUnlockModeForProviderClsid(info.last_logged_on_provider);
  info.default_mode = ResolveEffectiveDefaultUnlockMode(
      detected, info.PasswordUnlockAvailable(), info.pin_unlock_supported);
  return info;
}

struct PinRequestState {
  std::atomic<Outcome> outcome{Outcome::pending};
  std::atomic<bool> cancelled{false};
  std::mutex mutex;
  std::string reason;
  uint64_t cooldown_remaining_ms = 0;

  void Complete(Outcome result, std::string why = {},
                uint64_t cooldown_ms = 0) {
    {
      std::lock_guard<std::mutex> lock(mutex);
      reason = std::move(why);
      cooldown_remaining_ms = cooldown_ms;
    }
    outcome.store(result, std::memory_order_release);
  }
};

struct HostRequest {
  UnlockMode mode = UnlockMode::password;
  Mapping mapping;
  ULONGLONG issued = 0;
  std::shared_ptr<PinRequestState> pin_state;
  ~HostRequest() {
    if (pin_state) {
      pin_state->cancelled.store(true, std::memory_order_release);
    }
    if (auto* grant = mapping.grant) {
      InterlockedExchange(&grant->phase, cancelled);
      SecureZeroMemory(grant->encrypted, sizeof(grant->encrypted));
    }
  }
};

namespace {
std::wstring SessionString(DWORD session, WTS_INFO_CLASS field) {
  LPWSTR text = nullptr;
  DWORD bytes;
  if (!WTSQuerySessionInformationW(WTS_CURRENT_SERVER_HANDLE, session, field, &text, &bytes))
    return {};
  std::wstring result(text ? text : L"");
  WTSFreeMemory(text);
  return result;
}

bool LocalAccount(DWORD session) {
  wchar_t computer[MAX_COMPUTERNAME_LENGTH + 1];
  DWORD length = MAX_COMPUTERNAME_LENGTH + 1;
  return GetComputerNameW(computer, &length) && length &&
         _wcsicmp(SessionString(session, WTSDomainName).c_str(), computer) == 0;
}

RequestInfo Identify(Mapping& mapping) {
  RequestInfo info;
  auto* grant = mapping.grant;
  if (InterlockedCompareExchange(&grant->phase, ready, ready) != ready ||
      grant->logon_pid != GetCurrentProcessId() || !ConsoleLocked() ||
      GetTickCount64() - grant->issued >= kRequestLifetimeMs) return {};
  const auto session = WTSGetActiveConsoleSessionId();
  const auto user = SessionString(session, WTSUserName);
  const auto domain = SessionString(session, WTSDomainName);
  if (user.empty() || domain.empty()) return {};
  info.account = domain + L"\\" + user;
  BYTE sid[SECURITY_MAX_SID_SIZE];
  DWORD sid_bytes = sizeof(sid), domain_chars = 256;
  wchar_t resolved_domain[256];
  SID_NAME_USE use;
  if (!LookupAccountNameW(nullptr, info.account.c_str(), sid, &sid_bytes,
                          resolved_domain, &domain_chars, &use) || use != SidTypeUser) return {};
  PSID owner = nullptr;
  PSECURITY_DESCRIPTOR security = nullptr;
  if (GetSecurityInfo(mapping.handle, SE_KERNEL_OBJECT, OWNER_SECURITY_INFORMATION,
                      &owner, nullptr, nullptr, nullptr, &security) != ERROR_SUCCESS) return {};
  const bool matches = owner && EqualSid(owner, sid);
  LocalFree(security);
  LPWSTR text = nullptr;
  if (!matches || !ConvertSidToStringSidW(sid, &text)) return {};
  info.sid = text;
  LocalFree(text);
  info.nonce.assign(grant->nonce, sizeof(grant->nonce));
  info.expires = grant->issued + kRequestLifetimeMs;
  return info;
}
}  // namespace

LockedConsole CurrentLock() {
  std::wstring sid;
  DWORD pid = 0;
  bool local_account = false;
  {
    ConsoleUser user;
    if (!user || !ConsoleLocked()) return {};
    const DWORD session = WTSGetActiveConsoleSessionId();
    sid = AccountSid();
    pid = LogonProcess(session);
    local_account = LocalAccount(session);
  }
  if (sid.empty() || !pid) return {};

  // Query service outside ConsoleUser impersonation so pipe client identity
  // reflects this host process's real SYSTEM / elevated token.
  const UnlockProviderInfo provider =
      QueryUnlockProviderInfo(/*probe_service=*/true);
  const bool password_supported = provider.PasswordUnlockAvailable();
  const bool pin_supported = provider.pin_unlock_supported;
  if (!password_supported && !pin_supported) return {};

  LockedConsole console;
  console.sid = std::move(sid);
  console.pid = pid;
  console.local_account = local_account;
  console.default_mode = provider.default_mode;
  console.password_supported = password_supported;
  console.pin_supported = pin_supported;
  return console;
}

std::shared_ptr<HostRequest> Request(const LockedConsole& expected, const std::string& nonce,
                                     std::string_view utf8_password, bool blank) {
  return Request(expected, nonce, utf8_password, blank, UnlockMode::password);
}

std::shared_ptr<HostRequest> Request(const LockedConsole& expected, const std::string& nonce,
                                     std::string_view utf8_secret, bool blank, UnlockMode mode) {
  if (mode == UnlockMode::pin) {
    if (!ValidKey(nonce) || !expected.pid || blank ||
        !IsValidPinInput(utf8_secret)) {
      return {};
    }
    {
      ConsoleUser user;
      if (!user || !ConsoleLocked() || AccountSid() != expected.sid ||
          LogonProcess(WTSGetActiveConsoleSessionId()) != expected.pid) {
        return {};
      }
    }

    auto request = std::make_shared<HostRequest>();
    request->mode = UnlockMode::pin;
    request->issued = GetTickCount64();
    request->pin_state = std::make_shared<PinRequestState>();

    auto pin_copy = std::make_shared<ScopedZeroString>();
    pin_copy->value.assign(utf8_secret.data(), utf8_secret.size());
    const DWORD expected_pid = expected.pid;
    auto state = request->pin_state;

    std::thread([state, pin_copy, expected_pid]() {
      ScopedZeroString command;
      command.value.reserve(64 + pin_copy->value.size() * 2);
      command.value = kServicePinUnlockCmdPrefix;
      command.value += "{\"pin\":";
      detail::AppendJsonEscapedString(command.value, pin_copy->value);
      command.value += ",\"expected_logon_pid\":";
      command.value += std::to_string(expected_pid);
      command.value += "}";
      pin_copy->Zero();

      std::string start_reply;
      std::string pipe_error;
      const bool sent = QueryServicePipe(command.value, kServicePinStartTimeoutMs,
                                         &start_reply, &pipe_error);
      command.Zero();

      if (!sent) {
        state->Complete(Outcome::expired,
                        pipe_error.empty() ? "service_pipe_failed" : pipe_error);
        return;
      }

      const std::string start_status =
          detail::ExtractFlatJsonString(start_reply, "status");
      const std::string start_error =
          detail::ExtractFlatJsonString(start_reply, "error");
      const std::string start_reason =
          detail::ExtractFlatJsonString(start_reply, "reason");
      const uint64_t cooldown_ms =
          detail::ExtractFlatJsonUint64(start_reply, "cooldown_remaining_ms", 0);
      const uint64_t job_id =
          detail::ExtractFlatJsonUint64(start_reply, "job_id", 0);
      const std::string effective_reason =
          !start_reason.empty() ? start_reason : start_error;

      if (start_status == "accepted") {
        state->Complete(Outcome::accepted, effective_reason, 0);
        return;
      }
      if (start_status == "rejected") {
        state->Complete(Outcome::rejected, effective_reason, cooldown_ms);
        return;
      }
      if (start_status != "pending" || job_id == 0) {
        if (crossdesk::pin_unlock_policy::ShouldPromoteClientExpiredToAccepted(
                start_status, effective_reason, cooldown_ms, ConsoleLocked())) {
          state->Complete(Outcome::accepted, "", 0);
          return;
        }
        state->Complete(Outcome::expired,
                        effective_reason.empty() ? "pin_unlock_unavailable"
                                                 : effective_reason,
                        cooldown_ms);
        return;
      }

      const std::string status_cmd =
          std::string(kServicePinUnlockStatusCmdPrefix) + std::to_string(job_id);
      const ULONGLONG deadline = GetTickCount64() + kPinWorkerPollBudgetMs;
      while (!state->cancelled.load(std::memory_order_acquire) &&
             GetTickCount64() < deadline) {
        for (int step = 0; step < 3; ++step) {
          if (state->cancelled.load(std::memory_order_acquire) ||
              GetTickCount64() >= deadline) {
            break;
          }
          Sleep(50);
        }
        if (state->cancelled.load(std::memory_order_acquire)) return;

        std::string poll_reply;
        if (!QueryServicePipe(status_cmd, kServicePinStatusTimeoutMs,
                              &poll_reply, nullptr)) {
          continue;
        }
        const std::string status =
            detail::ExtractFlatJsonString(poll_reply, "status");
        const std::string reason =
            detail::ExtractFlatJsonString(poll_reply, "reason");
        const std::string error =
            detail::ExtractFlatJsonString(poll_reply, "error");
        const uint64_t poll_cooldown = detail::ExtractFlatJsonUint64(
            poll_reply, "cooldown_remaining_ms", 0);
        const std::string detail_reason = !reason.empty() ? reason : error;

        if (status == "pending") continue;
        if (status == "accepted") {
          state->Complete(Outcome::accepted, detail_reason, 0);
          return;
        }
        if (status == "rejected") {
          state->Complete(Outcome::rejected,
                          detail_reason.empty() ? "pin_rejected" : detail_reason,
                          poll_cooldown);
          return;
        }
        if (crossdesk::pin_unlock_policy::ShouldPromoteClientExpiredToAccepted(
                status, detail_reason, poll_cooldown, ConsoleLocked())) {
          state->Complete(Outcome::accepted, "", 0);
          return;
        }
        state->Complete(Outcome::expired,
                        detail_reason.empty() ? "pin_unlock_aborted"
                                              : detail_reason,
                        poll_cooldown);
        return;
      }

      if (!state->cancelled.load(std::memory_order_acquire)) {
        if (!ConsoleLocked()) {
          state->Complete(Outcome::accepted, "", 0);
        } else {
          state->Complete(Outcome::expired, "pin_unlock_timeout", 0);
        }
      }
    }).detach();

    return request;
  }

  ConsoleUser user;
  if (!user || !ValidKey(nonce) || !expected.pid || !ConsoleLocked() ||
      !ProviderInstalled() ||
      AccountSid() != expected.sid || LogonProcess(WTSGetActiveConsoleSessionId()) != expected.pid ||
      (blank && (!expected.local_account || !LocalAccount(WTSGetActiveConsoleSessionId()))) ||
      blank != utf8_secret.empty() || utf8_secret.size() > 1024 ||
      utf8_secret.find('\0') != std::string_view::npos) return {};
  PasswordBuffer password;
  // An explicit blank is one encrypted UTF-16 NUL. A missing grant still has size zero.
  const int length = blank ? 1 : MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8_secret.data(),
      static_cast<int>(utf8_secret.size()), password.text.data(), CREDUI_MAX_PASSWORD_LENGTH);
  if (!length) return {};
  const DWORD bytes = length * sizeof(wchar_t);
  BYTE encrypted[sizeof(Grant::encrypted)]{};
  memcpy(encrypted, password.text.data(), bytes);
  if (!CryptProtectMemory(encrypted, sizeof(encrypted), CRYPTPROTECTMEMORY_CROSS_PROCESS)) {
    SecureZeroMemory(encrypted, sizeof(encrypted));
    return {};
  }
  auto request = std::make_shared<HostRequest>();
  request->mode = UnlockMode::password;
  auto& mapping = request->mapping;
  const auto& sid = expected.sid;
  const auto sddl = L"O:" + sid + L"D:P(A;;GA;;;SY)(A;;GA;;;" + sid + L")";
  PSECURITY_DESCRIPTOR sd = nullptr;
  if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1,
                                                            &sd, nullptr)) return {};
  SECURITY_ATTRIBUTES attributes{sizeof(attributes), sd, FALSE};
  mapping.handle = CreateFileMappingW(INVALID_HANDLE_VALUE, &attributes, PAGE_READWRITE,
                                      0, sizeof(Grant), kMapping);
  const DWORD error = GetLastError();
  LocalFree(sd);
  if (!mapping.handle || error == ERROR_ALREADY_EXISTS) return {};
  mapping.grant = static_cast<Grant*>(MapViewOfFile(mapping.handle, FILE_MAP_WRITE, 0, 0, sizeof(Grant)));
  if (!mapping.grant) return {};
  auto& grant = *mapping.grant;
  request->issued = grant.issued = GetTickCount64();
  grant.logon_pid = expected.pid;
  memcpy(grant.nonce, nonce.data(), sizeof(grant.nonce));
  grant.password_size = bytes;
  memcpy(grant.encrypted, encrypted, sizeof(encrypted));
  SecureZeroMemory(encrypted, sizeof(encrypted));
  InterlockedExchange(&grant.phase, ready);

  // Wake sleeping display and gently dismiss any LockApp curtain before
  // signaling the credential provider so LogonUI immediately processes the grant.
  SetThreadExecutionState(ES_DISPLAY_REQUIRED | ES_SYSTEM_REQUIRED);
  INPUT wake_inputs[2]{};
  wake_inputs[0].type = INPUT_KEYBOARD;
  wake_inputs[0].ki.wVk = VK_SHIFT;
  wake_inputs[1].type = INPUT_KEYBOARD;
  wake_inputs[1].ki.wVk = VK_SHIFT;
  wake_inputs[1].ki.dwFlags = KEYEVENTF_KEYUP;
  SendInput(2, wake_inputs, sizeof(INPUT));

  if (HANDLE event = OpenEventW(EVENT_MODIFY_STATE, FALSE, kNotifyEvent)) {
    SetEvent(event);
    CloseHandle(event);
  }
  return request;
}

PollResult PollDetailed(const std::shared_ptr<HostRequest>& request) {
  if (!request) return {Outcome::expired, "invalid_request", 0};
  if (request->mode == UnlockMode::pin) {
    if (!request->pin_state) return {Outcome::expired, "invalid_pin_state", 0};
    const Outcome current =
        request->pin_state->outcome.load(std::memory_order_acquire);
    if (current == Outcome::pending &&
        GetTickCount64() - request->issued >= kPinRequestLifetimeMs) {
      return {Outcome::expired, "pin_unlock_timeout", 0};
    }
    std::lock_guard<std::mutex> lock(request->pin_state->mutex);
    return {current, request->pin_state->reason,
            request->pin_state->cooldown_remaining_ms};
  }
  if (!request->mapping.grant) return {Outcome::expired, "invalid_grant", 0};
  const LONG phase = InterlockedCompareExchange(&request->mapping.grant->phase, preparing, preparing);
  if (phase == completed) return {Outcome::accepted, "", 0};
  if (phase == rejected) return {Outcome::rejected, "password_rejected", 0};
  if (phase == cancelled || GetTickCount64() - request->issued >=
      (phase == consumed ? 30000 : kRequestLifetimeMs)) {
    return {Outcome::expired, "password_expired", 0};
  }
  return {Outcome::pending, "", 0};
}

Outcome Poll(const std::shared_ptr<HostRequest>& request) {
  return PollDetailed(request).outcome;
}

RequestInfo PendingRequest() {
  Mapping mapping;
  return mapping.Open() ? Identify(mapping) : RequestInfo{};
}

bool Consume(const RequestInfo& request, PasswordBuffer& password) {
  Mapping mapping;
  if (request.nonce.empty() || !mapping.Open()) return false;
  auto& grant = *mapping.grant;
  const auto current = Identify(mapping);
  if (current.nonce != request.nonce || current.sid != request.sid ||
      current.account != request.account ||
      InterlockedCompareExchange(&grant.phase, consumed, ready) != ready) return false;
  const DWORD size = grant.password_size;
  if (!size || size % sizeof(wchar_t) != 0 || size >= sizeof(password.text)) return false;
  BYTE local[sizeof(grant.encrypted)];
  memcpy(local, grant.encrypted, sizeof(local));
  SecureZeroMemory(grant.encrypted, sizeof(grant.encrypted));
  const bool ok = CryptUnprotectMemory(local, sizeof(local), CRYPTPROTECTMEMORY_CROSS_PROCESS) &&
      InterlockedCompareExchange(&grant.phase, consumed, consumed) == consumed;
  if (ok) memcpy(password.text.data(), local, size);
  SecureZeroMemory(local, sizeof(local));
  if (!ok) return false;
  if (password.text[0] == L'\0')
    return size == sizeof(wchar_t) && LocalAccount(WTSGetActiveConsoleSessionId());
  return wcslen(password.text.data()) == size / sizeof(wchar_t);
}

void Report(const RequestInfo& request, bool accepted) {
  Mapping mapping;
  if (mapping.Open() && request.nonce.size() == sizeof(Grant::nonce) &&
      memcmp(request.nonce.data(), mapping.grant->nonce, sizeof(Grant::nonce)) == 0)
    InterlockedCompareExchange(&mapping.grant->phase, accepted ? completed : rejected, consumed);
}

}  // namespace crossdesk::windows_unlock
