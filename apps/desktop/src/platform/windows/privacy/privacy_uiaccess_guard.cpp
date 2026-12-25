/*
 * Copyright (c) 2026 CrossDeck. All Rights Reserved.
 */

#include "privacy_uiaccess_guard.h"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <vector>

#include "../service/named_pipe_deadline.h"
#include "privacy_backend.h"
#include "privacy_uiaccess_policy.h"
#include "rd_log.h"

namespace crossdesk {
namespace {

PrivacyUiAccessCoverStyle ToUiAccessCoverStyle(const PrivacyScreenText& text) {
  if (text.black_screen) return PrivacyUiAccessCoverStyle::black;
  return text.allow_local_unlock ? PrivacyUiAccessCoverStyle::unlock_hint
                                 : PrivacyUiAccessCoverStyle::branded;
}

PrivacyOverlayTextPayload BuildTextPayload(const PrivacyScreenText& text) {
  PrivacyOverlayTextPayload payload;
  payload.style = ToUiAccessCoverStyle(text);
  payload.unlock_hint = text.unlock_hint;
  payload.locked_hint = text.locked_hint;
  return payload;
}

std::wstring Utf8ToWideString(const std::string& utf8) {
  if (utf8.empty()) return {};
  const int needed = MultiByteToWideChar(
      CP_UTF8, MB_ERR_INVALID_CHARS, utf8.c_str(),
      static_cast<int>(utf8.size()), nullptr, 0);
  if (needed <= 0) return {};
  std::wstring out(static_cast<size_t>(needed), L'\0');
  if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8.c_str(),
                          static_cast<int>(utf8.size()), out.data(),
                          needed) != needed) {
    return {};
  }
  return out;
}

bool TryParseDuplicatedHandleToken(const std::string& token,
                                   HANDLE* handle_out) {
  if (handle_out) *handle_out = nullptr;
  constexpr char kPrefix[] = "handle:";
  constexpr size_t kPrefixLen = sizeof(kPrefix) - 1;
  if (token.size() <= kPrefixLen || token.rfind(kPrefix, 0) != 0) {
    return false;
  }
  uint64_t raw = 0;
  for (size_t i = kPrefixLen; i < token.size(); ++i) {
    const unsigned char ch = static_cast<unsigned char>(token[i]);
    if (ch < '0' || ch > '9') return false;
    const uint64_t digit = static_cast<uint64_t>(ch - '0');
    if (raw > ((std::numeric_limits<uint64_t>::max)() - digit) / 10u) {
      return false;
    }
    raw = raw * 10u + digit;
  }
  if (raw == 0u ||
      raw > static_cast<uint64_t>(
                (std::numeric_limits<uintptr_t>::max)())) {
    return false;
  }
  if (handle_out) {
    *handle_out = reinterpret_cast<HANDLE>(static_cast<uintptr_t>(raw));
  }
  return true;
}

bool Failed(const char* operation, std::string& error,
            DWORD code = GetLastError()) {
  error =
      std::string(operation) + " (Windows error " + std::to_string(code) + ")";
  LOG_ERROR("Privacy UIAccess: {}", error);
  return false;
}

bool IsServicePipePresentQuick(DWORD* error_out) {
  if (WaitNamedPipeW(kPrivacyOverlayServicePipeName, 20)) {
    if (error_out) *error_out = ERROR_SUCCESS;
    return true;
  }
  const DWORD err = GetLastError();
  if (error_out) *error_out = err;
  // ERROR_PIPE_BUSY / ERROR_SEM_TIMEOUT means the pipe exists, just busy.
  return err != ERROR_FILE_NOT_FOUND && err != ERROR_PATH_NOT_FOUND;
}

bool QueryServiceOverlayPipe(const std::string& command, DWORD timeout_ms,
                             std::string* response_out, std::string* error_out,
                             DWORD* code_out) {
  std::vector<uint8_t> raw;
  std::string pipe_error;
  DWORD pipe_code = ERROR_SUCCESS;
  if (!QueryNamedPipeWithDeadline(kPrivacyOverlayServicePipeName, command,
                                  timeout_ms, &raw, &pipe_error, &pipe_code)) {
    if (error_out) *error_out = pipe_error;
    if (code_out) *code_out = pipe_code;
    return false;
  }
  if (response_out) response_out->assign(raw.begin(), raw.end());
  if (error_out) error_out->clear();
  if (code_out) *code_out = ERROR_SUCCESS;
  return true;
}

}  // namespace

PrivacyUiAccessGuard::~PrivacyUiAccessGuard() {
  std::string error;
  if (!Stop(error)) {
    ReleaseLocalHandles();
  }
}

void PrivacyUiAccessGuard::ReleaseLocalHandles() {
  if (shared_ != nullptr) {
    UnmapViewOfFile(shared_);
    shared_ = nullptr;
  }
  if (mapping_ != nullptr) {
    CloseHandle(mapping_);
    mapping_ = nullptr;
  }
  active_ = false;
  overlay_pid_ = 0;
  has_last_sent_text_ = false;
}

bool PrivacyUiAccessGuard::Available(std::string& error) {
  const HMODULE user = GetModuleHandleW(L"user32.dll");
  if (!GetProcAddress(user, "GetWindowBand")) {
    error = "Windows Z-band query API is unavailable";
    return false;
  }

  DWORD quick_err = ERROR_SUCCESS;
  if (!IsServicePipePresentQuick(&quick_err)) {
    error = "CrossDeck Service is not running";
    return false;
  }

  std::string response;
  std::string pipe_error;
  DWORD pipe_code = ERROR_SUCCESS;
  if (!QueryServiceOverlayPipe(kPrivacyOverlayStatusCommand, 300, &response,
                               &pipe_error, &pipe_code)) {
    error = "CrossDeck Service unreachable (" + pipe_error + ")";
    return false;
  }

  PrivacyOverlayStatusReply reply;
  if (!ParsePrivacyOverlayStatusReplyJson(response, reply)) {
    error = "Invalid CrossDeck Service privacy overlay status response";
    return false;
  }
  if (!reply.ok) {
    error = reply.error.empty()
                ? "CrossDeck Service rejected UIAccess privacy status query"
                : reply.error;
    return false;
  }
  if (!reply.supported) {
    error = reply.reason.empty()
                ? "UIAccess privacy overlay is not supported in this session"
                : reply.reason;
    return false;
  }
  error.clear();
  return true;
}

bool PrivacyUiAccessGuard::Start(const PrivacyScreenText& text,
                                 std::string& error) {
  if (!stopped()) {
    return Failed("UIAccess privacy overlay is already active", error,
                  ERROR_BUSY);
  }
  const HMODULE user = GetModuleHandleW(L"user32.dll");
  if (!GetProcAddress(user, "GetWindowBand")) {
    error = "Windows Z-band query API is unavailable";
    return false;
  }

  DWORD quick_err = ERROR_SUCCESS;
  if (!IsServicePipePresentQuick(&quick_err)) {
    error = "CrossDeck Service is not running";
    return false;
  }

  const PrivacyOverlayTextPayload payload = BuildTextPayload(text);
  const std::string command = BuildPrivacyOverlayStartCommand(payload);

  std::string response;
  std::string pipe_error;
  DWORD pipe_code = ERROR_SUCCESS;
  if (!QueryServiceOverlayPipe(command, 3000, &response, &pipe_error,
                               &pipe_code)) {
    error = "CrossDeck Service UIAccess start IPC failed (" + pipe_error +
            ", Windows error " + std::to_string(pipe_code) + ")";
    return false;
  }

  PrivacyOverlayStartReply reply;
  if (!ParsePrivacyOverlayStartReplyJson(response, reply)) {
    error = "Invalid CrossDeck Service UIAccess start response";
    return false;
  }
  if (!reply.ok) {
    error = "CrossDeck Service failed to start UIAccess overlay: " +
            (reply.error.empty() ? std::string("unknown") : reply.error);
    if (reply.code != 0) {
      error += " (Windows error " + std::to_string(reply.code) + ")";
    }
    return false;
  }
  if (reply.pid == 0 || reply.shared_name.empty()) {
    error = "CrossDeck Service returned incomplete UIAccess overlay metadata";
    return false;
  }

  // Acquire duplicated anonymous handles when provided by the service (eliminates
  // \BaseNamedObjects exposure); keep named fallback for legacy compatibility.
  HANDLE dup_ready_handle = nullptr;
  const bool has_dup_ready =
      TryParseDuplicatedHandleToken(reply.ready_event_name, &dup_ready_handle);
  struct ReadyHandleGuard {
    HANDLE value = nullptr;
    ~ReadyHandleGuard() {
      if (value != nullptr && value != INVALID_HANDLE_VALUE) {
        CloseHandle(value);
      }
    }
  } ready_guard{has_dup_ready ? dup_ready_handle : nullptr};

  HANDLE dup_mapping_handle = nullptr;
  if (TryParseDuplicatedHandleToken(reply.shared_name, &dup_mapping_handle)) {
    mapping_ = dup_mapping_handle;
  } else {
    const std::wstring shared_name_w = Utf8ToWideString(reply.shared_name);
    if (shared_name_w.empty()) {
      std::string stop_err;
      Stop(stop_err);
      error = "Invalid UIAccess shared mapping name";
      return false;
    }
    // CrossDeck.exe (SY or elevated BA) has GA on the per-session shared mapping.
    // Mapping READ|WRITE makes InterlockedCompareExchange* tear-free and safe on
    // both x64 and x86 without access-violation faults on read-only pages.
    mapping_ = OpenFileMappingW(FILE_MAP_READ | FILE_MAP_WRITE, FALSE,
                                shared_name_w.c_str());
    if (mapping_ == nullptr) {
      const DWORD err = GetLastError();
      std::string ignored;
      QueryServiceOverlayPipe(kPrivacyOverlayStopCommand, 1500, nullptr,
                              &ignored, nullptr);
      return Failed("Open UIAccess overlay shared memory", error, err);
    }
  }
  shared_ = static_cast<PrivacyUiAccessShared*>(
      MapViewOfFile(mapping_, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0,
                    sizeof(PrivacyUiAccessShared)));
  if (shared_ == nullptr) {
    const DWORD err = GetLastError();
    ReleaseLocalHandles();
    std::string ignored;
    QueryServiceOverlayPipe(kPrivacyOverlayStopCommand, 1500, nullptr, &ignored,
                            nullptr);
    return Failed("Map UIAccess overlay shared memory", error, err);
  }

  if (shared_->magic != kPrivacyUiAccessMagic ||
      shared_->version != kPrivacyUiAccessVersion ||
      shared_->size != sizeof(PrivacyUiAccessShared)) {
    ReleaseLocalHandles();
    std::string ignored;
    QueryServiceOverlayPipe(kPrivacyOverlayStopCommand, 1500, nullptr, &ignored,
                            nullptr);
    return Failed("Validate UIAccess overlay shared header", error,
                  ERROR_INVALID_DATA);
  }

  if (!reply.ready) {
    HANDLE wait_ready = ready_guard.value;
    HANDLE opened_ready = nullptr;
    if (wait_ready == nullptr && !reply.ready_event_name.empty()) {
      const std::wstring ready_name_w = Utf8ToWideString(reply.ready_event_name);
      if (!ready_name_w.empty()) {
        opened_ready = OpenEventW(SYNCHRONIZE, FALSE, ready_name_w.c_str());
        wait_ready = opened_ready;
      }
    }
    if (wait_ready != nullptr) {
      const DWORD wait = WaitForSingleObject(wait_ready, 4500);
      if (opened_ready != nullptr) CloseHandle(opened_ready);
      if (wait != WAIT_OBJECT_0) {
        std::string stop_err;
        active_ = true;
        overlay_pid_ = reply.pid;
        Stop(stop_err);
        return Failed("UIAccess overlay did not become ready in time", error,
                      ERROR_TIMEOUT);
      }
    }
  }

  active_ = true;
  overlay_pid_ = reply.pid;
  last_sent_text_ = payload;
  has_last_sent_text_ = true;

  std::vector<PrivacyBandWindow> windows;
  const ULONGLONG snapshot_deadline = GetTickCount64() + 500;
  bool got_windows = false;
  while (true) {
    if (Windows(windows, error)) {
      got_windows = true;
      break;
    }
    if (GetLastError() != ERROR_RETRY ||
        GetTickCount64() >= snapshot_deadline) {
      break;
    }
    Sleep(10);
  }
  if (!got_windows) {
    std::string stop_err;
    Stop(stop_err);
    return false;
  }

  LOG_INFO(
      "Privacy UIAccess guard ready: tier=uiaccess_zbid2, pid={}, band={}, "
      "monitors={}",
      overlay_pid_, kPrivacyUiAccessBand, windows.size());
  return true;
}

void PrivacyUiAccessGuard::UpdateCoverStyle(const PrivacyScreenText& text) {
  if (!active_) return;
  const PrivacyOverlayTextPayload payload = BuildTextPayload(text);
  if (has_last_sent_text_ && payload.style == last_sent_text_.style &&
      payload.unlock_hint == last_sent_text_.unlock_hint &&
      payload.locked_hint == last_sent_text_.locked_hint) {
    return;
  }
  const std::string command = BuildPrivacyOverlayUpdateCommand(payload);
  std::string response;
  std::string pipe_error;
  DWORD pipe_code = ERROR_SUCCESS;
  if (!QueryServiceOverlayPipe(command, 500, &response, &pipe_error,
                               &pipe_code)) {
    LOG_WARN("Privacy UIAccess update IPC failed: {}, code={}", pipe_error,
             pipe_code);
    return;
  }
  PrivacyOverlaySimpleReply reply;
  if (!ParsePrivacyOverlaySimpleReplyJson(response, reply) || !reply.ok) {
    LOG_WARN("Privacy UIAccess update rejected: error={}, code={}", reply.error,
             reply.code);
    return;
  }
  last_sent_text_ = payload;
  has_last_sent_text_ = true;
}

DWORD PrivacyUiAccessGuard::LastSharedError() const {
  if (!active_ || shared_ == nullptr) return ERROR_SUCCESS;
  return static_cast<DWORD>(InterlockedCompareExchange(&shared_->error, 0, 0));
}

bool PrivacyUiAccessGuard::Healthy(std::string& error) {
  if (!active_ || shared_ == nullptr) {
    return Failed("UIAccess overlay is not initialized", error,
                  ERROR_INVALID_HANDLE);
  }
  const LONG code = InterlockedCompareExchange(&shared_->error, 0, 0);
  if (code != ERROR_SUCCESS) {
    char operation[256]{};
    WideCharToMultiByte(CP_UTF8, 0, shared_->operation, -1, operation,
                        static_cast<int>(sizeof(operation)), nullptr, nullptr);
    return Failed(operation[0] ? operation : "UIAccess overlay fault", error,
                  static_cast<DWORD>(code));
  }
  if (InterlockedCompareExchange(&shared_->uiaccess_verified, 0, 0) == 0) {
    return Failed("UIAccess token verification lost", error,
                  ERROR_ACCESS_DENIED);
  }
  const LONG band = InterlockedCompareExchange(&shared_->window_band, 0, 0);
  if (band != static_cast<LONG>(kPrivacyUiAccessBand)) {
    return Failed("UIAccess overlay window band mismatch", error,
                  ERROR_INVALID_STATE);
  }
  const bool running =
      InterlockedCompareExchange(&shared_->active, 0, 0) != 0;
  const ULONGLONG now = GetTickCount64();
  const ULONGLONG heartbeat = static_cast<ULONGLONG>(
      InterlockedCompareExchange64(&shared_->heartbeat, 0, 0));
  if (!IsOverlayHeartbeatHealthy(running, now, heartbeat, 1500)) {
    const ULONGLONG age_ms = now >= heartbeat ? (now - heartbeat) : 0;
    LOG_WARN(
        "Privacy UIAccess health check failed: heartbeat_age_ms={}, active={}",
        age_ms, running);
    return Failed("UIAccess privacy overlay stopped responding", error,
                  ERROR_TIMEOUT);
  }
  return true;
}

bool PrivacyUiAccessGuard::Windows(std::vector<PrivacyBandWindow>& windows,
                                   std::string& error) {
  if (!Healthy(error)) return false;
  const auto retry = [&] {
    error = "UIAccess monitor snapshot is being updated";
    SetLastError(ERROR_RETRY);
    return false;
  };
  if (InterlockedCompareExchange(&shared_->topology_pending, 0, 0) != 0) {
    return retry();
  }
  for (int attempt = 0; attempt < 4; ++attempt) {
    const LONG before = InterlockedCompareExchange(&shared_->sequence, 0, 0);
    if (before & 1) continue;
    const uint32_t count = shared_->count;
    if (count > kPrivacyMaxMonitors) break;
    windows.assign(shared_->windows, shared_->windows + count);
    if (before == InterlockedCompareExchange(&shared_->sequence, 0, 0) &&
        InterlockedCompareExchange(&shared_->topology_pending, 0, 0) == 0) {
      for (const auto& w : windows) {
        DWORD pid = 0;
        GetWindowThreadProcessId(PrivacyU64ToHwnd(w.hwnd), &pid);
        if (pid != overlay_pid_) return retry();
      }
      return true;
    }
  }
  return retry();
}

bool PrivacyUiAccessGuard::Stop(std::string& error) {
  if (stopped()) return true;

  std::string response;
  std::string pipe_error;
  DWORD pipe_code = ERROR_SUCCESS;
  const bool pipe_ok = QueryServiceOverlayPipe(kPrivacyOverlayStopCommand, 3000,
                                               &response, &pipe_error,
                                               &pipe_code);
  if (pipe_ok) {
    PrivacyOverlaySimpleReply reply;
    if (ParsePrivacyOverlaySimpleReplyJson(response, reply) && reply.ok) {
      ReleaseLocalHandles();
      return true;
    }
    LOG_WARN("Privacy UIAccess stop reply error: {}, code={}", reply.error,
             reply.code);
  } else {
    LOG_WARN("Privacy UIAccess stop IPC failed: {}, code={}", pipe_error,
             pipe_code);
  }

  // If CrossDeckService died or closed its Job Object, the overlay process is
  // terminated by the kernel + ServiceLifetimeWatcher. Confirm no live cover
  // remains before reporting recovery complete.
  if (shared_ != nullptr) {
    const ULONGLONG deadline = GetTickCount64() + 500;
    while (GetTickCount64() < deadline) {
      if (InterlockedCompareExchange(&shared_->active, 0, 0) == 0) {
        ReleaseLocalHandles();
        return true;
      }
      Sleep(20);
    }
    bool any_visible_cover = false;
    const uint32_t count =
        (std::min)(shared_->count, static_cast<uint32_t>(kPrivacyMaxMonitors));
    for (uint32_t i = 0; i < count; ++i) {
      const HWND hwnd = PrivacyU64ToHwnd(shared_->windows[i].hwnd);
      DWORD pid = 0;
      if (hwnd != nullptr && IsWindow(hwnd) && IsWindowVisible(hwnd) &&
          GetWindowThreadProcessId(hwnd, &pid) != 0 && pid == overlay_pid_) {
        any_visible_cover = true;
        break;
      }
    }
    if (!any_visible_cover) {
      ReleaseLocalHandles();
      return true;
    }
  }

  error = "Failed to stop UIAccess privacy overlay via CrossDeck Service";
  return false;
}

}  // namespace crossdesk
