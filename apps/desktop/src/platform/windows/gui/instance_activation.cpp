#include "platform/instance_activation.h"
#include "platform/single_instance.h"

#include <sddl.h>

#include <cstdlib>
#include <cstring>
#include <limits>
#include <mutex>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

namespace crossdesk::platform {
namespace {

constexpr wchar_t kWindowClass[] = L"CrossDeck.InstanceActivationWindow";
constexpr wchar_t kSenderWindowClass[] = L"CrossDeck.InstanceActivationSender";
constexpr wchar_t kActivationMessage[] = L"CrossDeck.ActivateMainWindow.v1";
constexpr ULONG_PTR kCopyDataMagic = 0x43444132u;  // "CDA2"
constexpr ULONGLONG kStartupWaitMs = 5000;
constexpr UINT kCopyDataTimeoutMs = 3000;

std::mutex g_launch_request_mutex;
std::optional<InstanceActivationRequest> g_pending_launch_request;

struct ScopedSensitiveString {
  std::string& value;
  ~ScopedSensitiveString() { SecureClearString(value); }
};

std::string TrimAscii(std::string_view input) {
  std::size_t begin = 0;
  std::size_t end = input.size();
  while (begin < end && (input[begin] == ' ' || input[begin] == '\t' ||
                         input[begin] == '\r' || input[begin] == '\n')) {
    ++begin;
  }
  while (end > begin && (input[end - 1] == ' ' || input[end - 1] == '\t' ||
                         input[end - 1] == '\r' || input[end - 1] == '\n')) {
    --end;
  }
  return std::string(input.substr(begin, end - begin));
}

void TrimTrailingLineEndings(std::string& text) {
  while (!text.empty() && (text.back() == '\n' || text.back() == '\r')) {
    text.back() = '\0';
    text.pop_back();
  }
}

bool ParseUnsignedHandleValue(std::string_view spec,
                              std::uintptr_t& out_value) {
  if (spec.empty()) return false;
  unsigned long long value = 0;
  for (char ch : spec) {
    if (ch < '0' || ch > '9') return false;
    const unsigned long long digit = static_cast<unsigned long long>(ch - '0');
    if (value > ((std::numeric_limits<std::uintptr_t>::max)() - digit) / 10) {
      return false;
    }
    value = value * 10 + digit;
  }
  out_value = static_cast<std::uintptr_t>(value);
  return true;
}

bool QueryTokenUserBuffer(HANDLE token, std::vector<unsigned char>& buffer,
                          DWORD& last_error) {
  DWORD size = 0;
  GetTokenInformation(token, TokenUser, nullptr, 0, &size);
  if (size == 0) {
    last_error = GetLastError();
    return false;
  }
  buffer.resize(size);
  if (!GetTokenInformation(token, TokenUser, buffer.data(), size, &size)) {
    last_error = GetLastError();
    return false;
  }
  return true;
}

bool QueryTokenIntegrityRid(HANDLE token, DWORD& out_rid) {
  DWORD size = 0;
  GetTokenInformation(token, TokenIntegrityLevel, nullptr, 0, &size);
  if (size == 0) return false;
  std::vector<unsigned char> buffer(size);
  if (!GetTokenInformation(token, TokenIntegrityLevel, buffer.data(), size,
                           &size)) {
    return false;
  }
  const auto* label =
      reinterpret_cast<const TOKEN_MANDATORY_LABEL*>(buffer.data());
  if (!label || !label->Label.Sid) return false;
  const PUCHAR count_ptr = GetSidSubAuthorityCount(label->Label.Sid);
  if (!count_ptr || *count_ptr == 0) return false;
  out_rid = *GetSidSubAuthority(label->Label.Sid,
                                static_cast<DWORD>(*count_ptr - 1));
  return true;
}

bool VerifySenderProcessToken(HWND sender_window) {
  if (!sender_window || !IsWindow(sender_window)) return false;
  DWORD sender_pid = 0;
  if (!GetWindowThreadProcessId(sender_window, &sender_pid) ||
      sender_pid == 0) {
    return false;
  }

  HANDLE self_token = nullptr;
  if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &self_token)) {
    return false;
  }
  std::vector<unsigned char> self_user_buf;
  DWORD err = 0;
  const bool self_ok = QueryTokenUserBuffer(self_token, self_user_buf, err);
  CloseHandle(self_token);
  if (!self_ok) return false;

  HANDLE sender_process =
      OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, sender_pid);
  if (!sender_process) return false;

  HANDLE sender_token = nullptr;
  const bool opened =
      OpenProcessToken(sender_process, TOKEN_QUERY, &sender_token) != FALSE;
  CloseHandle(sender_process);
  if (!opened) return false;

  std::vector<unsigned char> sender_user_buf;
  DWORD sender_integrity_rid = 0;
  const bool sender_user_ok =
      QueryTokenUserBuffer(sender_token, sender_user_buf, err);
  const bool sender_il_ok =
      sender_user_ok && QueryTokenIntegrityRid(sender_token, sender_integrity_rid);
  CloseHandle(sender_token);
  if (!sender_il_ok) return false;

  // Reject senders from a different user account or below Medium integrity
  // (e.g., Low Integrity / Untrusted / sandboxed processes).
  if (sender_integrity_rid < SECURITY_MANDATORY_MEDIUM_RID) return false;

  const auto* self_user =
      reinterpret_cast<const TOKEN_USER*>(self_user_buf.data());
  const auto* sender_user =
      reinterpret_cast<const TOKEN_USER*>(sender_user_buf.data());
  return EqualSid(sender_user->User.Sid, self_user->User.Sid) != FALSE;
}

std::wstring ActivationWindowName(const std::string& application,
                                  std::string& error) {
  if (!ValidInstanceApplication(application)) {
    error = "Invalid activation application name";
    return {};
  }
  HANDLE token = nullptr;
  if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) {
    error =
        "Cannot read activation user token: " + std::to_string(GetLastError());
    return {};
  }
  std::vector<unsigned char> buffer;
  DWORD code = 0;
  if (!QueryTokenUserBuffer(token, buffer, code)) {
    CloseHandle(token);
    error = "Cannot read activation user SID: " + std::to_string(code);
    return {};
  }
  CloseHandle(token);
  wchar_t* sid = nullptr;
  if (!ConvertSidToStringSidW(
          reinterpret_cast<TOKEN_USER*>(buffer.data())->User.Sid, &sid)) {
    error =
        "Cannot format activation user SID: " + std::to_string(GetLastError());
    return {};
  }
  const std::wstring name =
      std::wstring(application.begin(), application.end()) + L".Activation." + sid;
  LocalFree(sid);
  return name;
}

HWND CreateSenderMessageWindow(std::string& error) {
  WNDCLASSW sender_class{};
  sender_class.lpfnWndProc = DefWindowProcW;
  sender_class.hInstance = GetModuleHandleW(nullptr);
  sender_class.lpszClassName = kSenderWindowClass;
  if (!RegisterClassW(&sender_class) &&
      GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
    error = "Cannot register activation sender window: " +
            std::to_string(GetLastError());
    return nullptr;
  }
  HWND hwnd = CreateWindowExW(0, kSenderWindowClass, L"", 0, 0, 0, 0, 0,
                              HWND_MESSAGE, nullptr, sender_class.hInstance,
                              nullptr);
  if (!hwnd) {
    error = "Cannot create activation sender window: " +
            std::to_string(GetLastError());
  }
  return hwnd;
}

}  // namespace

bool ReadPasswordFromDescriptorSpec(std::string_view spec,
                                    std::string& out_password,
                                    std::string& error) {
  SecureClearString(out_password);
  error.clear();

  HANDLE handle = INVALID_HANDLE_VALUE;
  bool should_close = false;
  if (spec == "-" || spec == "0") {
    handle = GetStdHandle(STD_INPUT_HANDLE);
  } else {
    std::uintptr_t raw_handle = 0;
    if (!ParseUnsignedHandleValue(spec, raw_handle) || raw_handle == 0) {
      error = "Invalid --password-fd handle";
      return false;
    }
    handle = reinterpret_cast<HANDLE>(raw_handle);
    should_close = true;
  }

  if (!handle || handle == INVALID_HANDLE_VALUE) {
    error = "Unavailable --password-fd handle";
    return false;
  }
  if (GetFileType(handle) == FILE_TYPE_UNKNOWN &&
      GetLastError() != NO_ERROR) {
    error = "Invalid --password-fd handle type";
    return false;
  }

  std::string raw;
  ScopedSensitiveString raw_guard{raw};
  char chunk[512];
  bool read_ok = true;

  while (true) {
    DWORD bytes_read = 0;
    const BOOL ok = ReadFile(handle, chunk, static_cast<DWORD>(sizeof(chunk)),
                             &bytes_read, nullptr);
    if (ok && bytes_read > 0) {
      const auto count = static_cast<std::size_t>(bytes_read);
      if (std::memchr(chunk, '\0', count) != nullptr) {
        error = "Password from --password-fd must not contain NUL bytes";
        read_ok = false;
        break;
      }
      if (raw.size() + count > kMaxPasswordFdReadBytes) {
        error = "Password from --password-fd exceeds maximum size";
        read_ok = false;
        break;
      }
      raw.append(chunk, count);
      continue;
    }
    if (ok && bytes_read == 0) break;
    const DWORD last_err = GetLastError();
    if (last_err == ERROR_BROKEN_PIPE || last_err == ERROR_HANDLE_EOF) {
      break;
    }
    error = "Cannot read password from --password-fd: " +
            std::to_string(last_err);
    read_ok = false;
    break;
  }
  SecureCleanseMemory(chunk, sizeof(chunk));
  if (should_close) CloseHandle(handle);
  if (!read_ok) return false;

  TrimTrailingLineEndings(raw);
  if (raw.size() > kMaxActivationPasswordLength) {
    error = "Password from --password-fd exceeds maximum length";
    return false;
  }
  out_password = std::move(raw);
  return true;
}

CliConnectParseStatus ParseCliConnectArguments(
    int argc, const char* const* argv, InstanceActivationRequest& out_request,
    std::string& error, bool clear_password_env) {
  out_request.ClearSensitive();
  out_request = {};
  error.clear();

  bool has_connect = false;
  bool has_connect_option = false;
  bool has_password_fd = false;
  std::string password_fd_spec;

  for (int i = 1; i < argc; ++i) {
    if (!argv || !argv[i]) continue;
    const std::string_view arg(argv[i]);

    if (arg == "--password" || arg.rfind("--password=", 0) == 0) {
      error =
          "Plaintext --password on the command line is not allowed; use "
          "--password-fd or CROSSDECK_PASSWORD.";
      return CliConnectParseStatus::kError;
    }

    if (arg == "--connect" || arg.rfind("--connect=", 0) == 0) {
      std::string_view raw_target;
      if (arg == "--connect") {
        if (i + 1 >= argc || !argv[i + 1]) {
          error = "--connect requires a target device ID or address";
          return CliConnectParseStatus::kError;
        }
        raw_target = argv[++i];
      } else {
        raw_target = arg.substr(std::strlen("--connect="));
      }
      const std::string target = TrimAscii(raw_target);
      if (target.empty() || target.size() > kMaxActivationTargetLength ||
          detail::HasControlChars(target)) {
        error = "Invalid --connect target";
        return CliConnectParseStatus::kError;
      }
      has_connect = true;
      out_request.connect_target = target;
      continue;
    }

    if (arg == "--view-only") {
      has_connect_option = true;
      out_request.view_only = true;
      continue;
    }
    if (arg == "--file-transfer") {
      has_connect_option = true;
      out_request.file_transfer = true;
      continue;
    }
    if (arg == "--port-forward") {
      has_connect_option = true;
      out_request.port_forward = true;
      continue;
    }
    if (arg == "--remote-app" || arg.rfind("--remote-app=", 0) == 0) {
      has_connect_option = true;
      out_request.remote_app_mode = true;
      std::string_view app_name;
      if (arg.rfind("--remote-app=", 0) == 0) {
        app_name = arg.substr(std::strlen("--remote-app="));
      } else if (i + 1 < argc && argv[i + 1] && argv[i + 1][0] != '\0' &&
                 argv[i + 1][0] != '-') {
        app_name = argv[++i];
      }
      if (!app_name.empty()) {
        const std::string trimmed = TrimAscii(app_name);
        if (trimmed.size() > kMaxActivationRemoteAppLength ||
            detail::HasControlChars(trimmed)) {
          error = "Invalid --remote-app name";
          return CliConnectParseStatus::kError;
        }
        out_request.remote_app = trimmed;
      }
      continue;
    }
    if (arg == "--password-fd" || arg.rfind("--password-fd=", 0) == 0) {
      has_connect_option = true;
      std::string_view spec;
      if (arg == "--password-fd") {
        if (i + 1 >= argc || !argv[i + 1]) {
          error = "--password-fd requires a handle or '-'";
          return CliConnectParseStatus::kError;
        }
        spec = argv[++i];
      } else {
        spec = arg.substr(std::strlen("--password-fd="));
      }
      if (spec.empty()) {
        error = "--password-fd requires a handle or '-'";
        return CliConnectParseStatus::kError;
      }
      has_password_fd = true;
      password_fd_spec.assign(spec.data(), spec.size());
      continue;
    }
  }

  if (!has_connect && !has_connect_option) {
    return CliConnectParseStatus::kNone;
  }
  if (!has_connect) {
    out_request.ClearSensitive();
    out_request = {};
    error = "Connection options require --connect <target>";
    return CliConnectParseStatus::kError;
  }

  if (has_password_fd) {
    if (!ReadPasswordFromDescriptorSpec(password_fd_spec,
                                        out_request.connect_password, error)) {
      out_request.ClearSensitive();
      out_request = {};
      return CliConnectParseStatus::kError;
    }
    if (clear_password_env) {
      SetEnvironmentVariableA("CROSSDECK_PASSWORD", nullptr);
      SetEnvironmentVariableA("CROSSDESK_PASSWORD", nullptr);
    }
  } else {
    auto read_env = [](const char* name, std::string& out) -> bool {
      const DWORD needed = GetEnvironmentVariableA(name, nullptr, 0);
      if (needed <= 1) return false;
      std::string buf(needed, '\0');
      const DWORD written = GetEnvironmentVariableA(name, buf.data(), needed);
      if (written == 0 || written >= needed) {
        SecureClearString(buf);
        return false;
      }
      buf.resize(written);
      out = std::move(buf);
      return true;
    };
    std::string candidate;
    ScopedSensitiveString candidate_guard{candidate};
    if (read_env("CROSSDECK_PASSWORD", candidate) ||
        read_env("CROSSDESK_PASSWORD", candidate)) {
      TrimTrailingLineEndings(candidate);
      if (candidate.size() > kMaxActivationPasswordLength) {
        error = "Environment password exceeds maximum length";
        out_request.ClearSensitive();
        out_request = {};
        return CliConnectParseStatus::kError;
      }
      out_request.connect_password = std::move(candidate);
    }
    if (clear_password_env) {
      SetEnvironmentVariableA("CROSSDECK_PASSWORD", nullptr);
      SetEnvironmentVariableA("CROSSDESK_PASSWORD", nullptr);
    }
  }

  return CliConnectParseStatus::kOk;
}

void SetPendingLaunchActivationRequest(InstanceActivationRequest request) {
  std::lock_guard<std::mutex> lock(g_launch_request_mutex);
  if (g_pending_launch_request) g_pending_launch_request->ClearSensitive();
  g_pending_launch_request.emplace(std::move(request));
}

bool TakePendingLaunchActivationRequest(InstanceActivationRequest& out) {
  std::lock_guard<std::mutex> lock(g_launch_request_mutex);
  if (!g_pending_launch_request) return false;
  out = std::move(*g_pending_launch_request);
  g_pending_launch_request.reset();
  return true;
}

void ClearPendingLaunchActivationRequest() noexcept {
  std::lock_guard<std::mutex> lock(g_launch_request_mutex);
  if (g_pending_launch_request) {
    g_pending_launch_request->ClearSensitive();
    g_pending_launch_request.reset();
  }
}

InstanceActivationReceiver::InstanceActivationReceiver(std::string application)
    : application_(std::move(application)) {}

InstanceActivationReceiver::~InstanceActivationReceiver() {
  for (auto& pending : pending_requests_) pending.ClearSensitive();
  pending_requests_.clear();
  if (window_) DestroyWindow(window_);
}

void InstanceActivationReceiver::EnqueueRequest(
    InstanceActivationRequest request) {
  if (!request.HasConnectRequest() && !pending_requests_.empty() &&
      !pending_requests_.back().HasConnectRequest()) {
    return;
  }
  if (pending_requests_.size() >= kMaxQueuedActivationRequests) {
    pending_requests_.front().ClearSensitive();
    pending_requests_.pop_front();
  }
  pending_requests_.push_back(std::move(request));
}

bool InstanceActivationReceiver::Start(std::string& error) {
  error.clear();
  if (window_) return true;
  const auto name = ActivationWindowName(application_, error);
  if (name.empty()) return false;
  activation_message_ = RegisterWindowMessageW(kActivationMessage);
  if (!activation_message_) {
    error =
        "Cannot register activation message: " + std::to_string(GetLastError());
    return false;
  }
  WNDCLASSW window_class{};
  window_class.lpfnWndProc = WindowProc;
  window_class.hInstance = GetModuleHandleW(nullptr);
  window_class.lpszClassName = kWindowClass;
  if (!RegisterClassW(&window_class) &&
      GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
    error =
        "Cannot register activation window: " + std::to_string(GetLastError());
    return false;
  }
  window_ =
      CreateWindowExW(0, kWindowClass, name.c_str(), 0, 0, 0, 0, 0,
                      HWND_MESSAGE, nullptr, window_class.hInstance, this);
  if (!window_) {
    error =
        "Cannot create activation window: " + std::to_string(GetLastError());
    return false;
  }
  // An unelevated portable launch may need to activate an elevated installed
  // client. Allow only this payload-free notification through UIPI; WM_COPYDATA
  // keeps full UIPI protection and explicit same-SID + >=Medium IL checks.
  if (!ChangeWindowMessageFilterEx(window_, activation_message_, MSGFLT_ALLOW,
                                   nullptr)) {
    error =
        "Cannot allow activation message: " + std::to_string(GetLastError());
    DestroyWindow(window_);
    window_ = nullptr;
    return false;
  }
  return true;
}

bool InstanceActivationReceiver::TakeRequest(
    InstanceActivationRequest& request) {
  request.ClearSensitive();
  request = {};
  if (pending_requests_.empty()) return false;
  request = std::move(pending_requests_.front());
  pending_requests_.pop_front();
  return true;
}

bool InstanceActivationReceiver::TakeRequest(std::string* activation_token) {
  if (activation_token) activation_token->clear();
  InstanceActivationRequest request;
  if (!TakeRequest(request)) return false;
  if (activation_token) *activation_token = std::move(request.activation_token);
  request.ClearSensitive();
  return true;
}

LRESULT CALLBACK InstanceActivationReceiver::WindowProc(HWND window,
                                                        UINT message,
                                                        WPARAM wparam,
                                                        LPARAM lparam) {
  if (message == WM_NCCREATE) {
    const auto* create = reinterpret_cast<CREATESTRUCTW*>(lparam);
    SetWindowLongPtrW(window, GWLP_USERDATA,
                      reinterpret_cast<LONG_PTR>(create->lpCreateParams));
  }
  auto* receiver = reinterpret_cast<InstanceActivationReceiver*>(
      GetWindowLongPtrW(window, GWLP_USERDATA));
  if (receiver && message == receiver->activation_message_) {
    // Let the regular UI tick restore the window, rather than entering Slint
    // from a native message callback (which may run inside a nested event
    // loop).
    receiver->EnqueueRequest(InstanceActivationRequest{});
    return 0;
  }
  if (receiver && message == WM_COPYDATA) {
    const auto* cds = reinterpret_cast<const COPYDATASTRUCT*>(lparam);
    const HWND sender_window = reinterpret_cast<HWND>(wparam);
    if (!cds || cds->dwData != kCopyDataMagic || !cds->lpData ||
        cds->cbData == 0 || cds->cbData > kMaxActivationPayloadSize) {
      return FALSE;
    }
    if (!VerifySenderProcessToken(sender_window)) {
      return FALSE;
    }
    InstanceActivationRequest parsed;
    if (!DecodeActivationPayload(
            std::string_view(static_cast<const char*>(cds->lpData),
                             cds->cbData),
            parsed)) {
      return FALSE;
    }
    receiver->EnqueueRequest(std::move(parsed));
    return TRUE;
  }
  return DefWindowProcW(window, message, wparam, lparam);
}

bool RequestInstanceActivation(const InstanceActivationRequest& request,
                               std::string& error,
                               const std::string& application) {
  error.clear();
  const auto name = ActivationWindowName(application, error);
  if (name.empty()) return false;

  if (!request.HasConnectRequest()) {
    const UINT message = RegisterWindowMessageW(kActivationMessage);
    if (!message) {
      error = "Cannot register activation message: " +
              std::to_string(GetLastError());
      return false;
    }
    const ULONGLONG deadline = GetTickCount64() + kStartupWaitMs;
    DWORD last_error = ERROR_NOT_FOUND;
    do {
      if (const HWND window = FindWindowExW(HWND_MESSAGE, nullptr, kWindowClass,
                                            name.c_str())) {
        DWORD process_id = 0;
        if (GetWindowThreadProcessId(window, &process_id) && process_id != 0) {
          AllowSetForegroundWindow(process_id);
          if (PostMessageW(window, message, 0, 0)) return true;
          last_error = GetLastError();
        }
      }
      if (GetTickCount64() >= deadline) break;
      Sleep(50);
    } while (true);
    error = "Cannot notify the existing CrossDeck window on this desktop: " +
            std::to_string(last_error);
    return false;
  }

  std::string payload;
  ScopedSensitiveString payload_guard{payload};
  if (!EncodeActivationPayload(request, payload, error)) {
    return false;
  }

  HWND sender_window = CreateSenderMessageWindow(error);
  if (!sender_window) return false;

  struct SenderGuard {
    HWND hwnd;
    ~SenderGuard() {
      if (hwnd) DestroyWindow(hwnd);
    }
  } sender_guard{sender_window};

  COPYDATASTRUCT cds{};
  cds.dwData = kCopyDataMagic;
  cds.cbData = static_cast<DWORD>(payload.size());
  cds.lpData = payload.data();

  const ULONGLONG deadline = GetTickCount64() + kStartupWaitMs;
  DWORD last_error = ERROR_NOT_FOUND;
  do {
    if (const HWND window = FindWindowExW(HWND_MESSAGE, nullptr, kWindowClass,
                                          name.c_str())) {
      DWORD process_id = 0;
      if (GetWindowThreadProcessId(window, &process_id) && process_id != 0) {
        AllowSetForegroundWindow(process_id);
        DWORD_PTR result = 0;
        if (SendMessageTimeoutW(
                window, WM_COPYDATA, reinterpret_cast<WPARAM>(sender_window),
                reinterpret_cast<LPARAM>(&cds),
                SMTO_ABORTIFHUNG | SMTO_BLOCK, kCopyDataTimeoutMs, &result) !=
            0) {
          if (result != 0) return true;
          error = "Existing CrossDeck instance rejected activation payload";
          return false;
        }
        last_error = GetLastError();
        if (last_error == ERROR_ACCESS_DENIED) break;
      }
    }
    if (GetTickCount64() >= deadline) break;
    Sleep(50);
  } while (true);

  error = "Cannot forward connection request to existing CrossDeck window: " +
          std::to_string(last_error);
  return false;
}

bool RequestInstanceActivation(std::string& error,
                               const std::string& application) {
  InstanceActivationRequest empty_request;
  return RequestInstanceActivation(empty_request, error, application);
}

}  // namespace crossdesk::platform
