#ifndef CROSSDESK_PIN_UNLOCK_POLICY_GUARD_
#define CROSSDESK_PIN_UNLOCK_POLICY_GUARD_

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace crossdesk::pin_unlock_policy {

inline constexpr uint64_t kLockCurtainWakeBudgetMs = 5500;
inline constexpr uint64_t kLockCurtainPollStepMs = 100;
inline constexpr uint64_t kLockCurtainSecondWakeMs = 900;
inline constexpr uint64_t kLockCurtainSecondWakeEscapeDelayMs = 80;
inline constexpr uint64_t kLockCurtainThirdWakeClickMs = 1600;
inline constexpr uint64_t kUiaSetFocusSettleMs = 100;
inline constexpr uint64_t kUiaSetFocusRetryCooldownMs = 300;
inline constexpr int kUiaMaxSetFocusAttempts = 4;

// Tightened auto-submit unlock polling in ExecuteSecurePinUnlock (35 x 20ms = 700ms).
inline constexpr int kPinAutoSubmitPollTicks = 35;
inline constexpr uint64_t kPinAutoSubmitPollStepMs = 20;

// Post-pipe-error WTS lock-state recheck window in CrossDeskServiceHost.
inline constexpr uint64_t kServicePipeErrorRecheckBudgetMs = 500;
inline constexpr uint64_t kServicePipeErrorRecheckStepMs = 25;

// Graceful drain bound for in-flight secure-input pipe workers on helper stop.
inline constexpr uint64_t kPipeClientDrainTimeoutMs = 3000;

// Maximum allowed size for ProgramData\CrossDeck\last_service_update_result.json.
inline constexpr size_t kMaxServiceUpdateResultBytes = 64 * 1024;

// Coordinated timeout budgets across helper -> service -> windows_unlock.
inline constexpr uint64_t kServiceHelperPinPipeTimeoutMs = 11500;
inline constexpr uint64_t kServiceUnlockVerifyTimeoutMs = 4000;
inline constexpr uint64_t kUnlockWorkerPollBudgetMs = 20000;
inline constexpr uint64_t kUnlockRequestLifetimeMs = 24000;

enum class LockDesktopKind {
  other = 0,
  default_desktop = 1,
  winlogon_desktop = 2,
};

enum class FocusCheckState {
  none = 0,
  confirmed_logon_edit = 1,
  non_edit_clickable = 2,
  non_edit_container = 3,
  wrong_process = 4,
};

struct SafeClickPoint {
  int x = 0;
  int y = 0;
};

struct UiaCandidateMetrics {
  bool pid_matches = false;
  bool is_edit = false;
  bool is_password = false;
  bool is_enabled = false;
  bool is_offscreen = false;
  bool is_keyboard_focusable = false;
};

struct WakeLoopState {
  bool primary_space_sent = false;
  bool second_escape_space_sent = false;
  bool third_top_click_sent = false;
  bool winlogon_space_sent = false;
  int uia_focus_attempts = 0;
  uint64_t last_uia_focus_attempt_ms = 0;
  bool has_attempted_uia_focus = false;
};

struct WakeObservation {
  uint64_t elapsed_ms = 0;
  bool session_locked = true;
  bool logon_ui_matches = true;
  LockDesktopKind desktop = LockDesktopKind::other;
  FocusCheckState focus = FocusCheckState::none;
};

enum class WakeAction {
  ready_to_inject = 0,
  abort_already_unlocked = 1,
  abort_logon_ui_lost = 2,
  abort_timeout_desktop_not_winlogon = 3,
  abort_timeout_focus_not_edit = 4,
  abort_timeout_focus_not_logon_ui = 5,
  send_space_on_default = 6,
  send_escape_then_space_on_default = 7,
  click_safe_top_center_on_default = 8,
  attempt_uia_focus_on_winlogon = 9,
  send_space_on_winlogon_curtain = 10,
  wait_poll_step = 11,
};

struct PinFailurePolicyDecision {
  bool record_backoff_failure = false;
  bool clear_backoff_on_success = false;
  const char* job_status = "expired";
};

inline bool EqualsIgnoreCaseAscii(std::string_view a, std::string_view b) {
  if (a.size() != b.size()) return false;
  for (size_t i = 0; i < a.size(); ++i) {
    unsigned char ca = static_cast<unsigned char>(a[i]);
    unsigned char cb = static_cast<unsigned char>(b[i]);
    if (ca >= 'A' && ca <= 'Z') ca = static_cast<unsigned char>(ca - 'A' + 'a');
    if (cb >= 'A' && cb <= 'Z') cb = static_cast<unsigned char>(cb - 'A' + 'a');
    if (ca != cb) return false;
  }
  return true;
}

inline bool ContainsIgnoreCaseAscii(std::string_view haystack,
                                    std::string_view needle) {
  if (needle.empty()) return true;
  if (needle.size() > haystack.size()) return false;
  for (size_t i = 0; i + needle.size() <= haystack.size(); ++i) {
    if (EqualsIgnoreCaseAscii(haystack.substr(i, needle.size()), needle)) {
      return true;
    }
  }
  return false;
}

inline bool IsCredentialRejectionError(std::string_view error) {
  return EqualsIgnoreCaseAscii(error, "pin_rejected") ||
         EqualsIgnoreCaseAscii(error, "rejected") ||
         EqualsIgnoreCaseAscii(error, "password_rejected") ||
         ContainsIgnoreCaseAscii(error, "rejected");
}

inline bool IsCooldownError(std::string_view error) {
  return EqualsIgnoreCaseAscii(error, "cooldown") ||
         EqualsIgnoreCaseAscii(error, "pin_unlock_cooldown") ||
         ContainsIgnoreCaseAscii(error, "cooldown");
}

// Explicit credential rejections and anti-lockout cooldowns must NEVER be
// exempted by a session lock-state recheck.
inline bool CanRecheckSessionUnlockAfterError(std::string_view error) {
  return !IsCredentialRejectionError(error) && !IsCooldownError(error);
}

inline LockDesktopKind ClassifyLockDesktop(bool bound_and_active,
                                           std::string_view desktop_name) {
  if (!bound_and_active) return LockDesktopKind::other;
  if (EqualsIgnoreCaseAscii(desktop_name, "Winlogon")) {
    return LockDesktopKind::winlogon_desktop;
  }
  if (EqualsIgnoreCaseAscii(desktop_name, "Default")) {
    return LockDesktopKind::default_desktop;
  }
  return LockDesktopKind::other;
}

// Targets the upper-center blank region of the primary display (w/2, h*0.12),
// staying clear of bottom/corner Spotlight links and bottom-right power icons.
inline SafeClickPoint ComputeSafeLockCurtainClickPoint(int primary_width,
                                                       int primary_height) {
  if (primary_width <= 0 || primary_height <= 0) {
    return {0, 0};
  }
  int x = primary_width / 2;
  int y = static_cast<int>((static_cast<int64_t>(primary_height) * 12) / 100);
  if (x >= primary_width) x = primary_width - 1;
  if (x < 0) x = 0;
  if (y >= primary_height) y = primary_height - 1;
  if (y < 0) y = 0;
  return {x, y};
}

// Scores candidate LogonUI controls for active UIA SetFocus().
// Returns 0 for ineligible controls; higher positive scores indicate better
// PIN/password edit candidates (prioritizing IsPassword + Edit + focusable).
inline int ScorePinEditCandidate(const UiaCandidateMetrics& candidate) {
  if (!candidate.pid_matches || !candidate.is_enabled ||
      candidate.is_offscreen) {
    return 0;
  }
  if (!candidate.is_edit && !candidate.is_password) {
    return 0;
  }
  int score = 1;
  if (candidate.is_edit) score += 1;
  if (candidate.is_password) score += 4;
  if (candidate.is_keyboard_focusable) score += 2;
  return score;
}

inline WakeAction DecideNextWakeStep(const WakeObservation& obs,
                                     const WakeLoopState& state) {
  if (!obs.session_locked) {
    return WakeAction::abort_already_unlocked;
  }
  if (!obs.logon_ui_matches) {
    return WakeAction::abort_logon_ui_lost;
  }
  if (obs.desktop == LockDesktopKind::winlogon_desktop &&
      obs.focus == FocusCheckState::confirmed_logon_edit) {
    return WakeAction::ready_to_inject;
  }
  if (obs.elapsed_ms >= kLockCurtainWakeBudgetMs) {
    if (obs.desktop != LockDesktopKind::winlogon_desktop) {
      return WakeAction::abort_timeout_desktop_not_winlogon;
    }
    if (obs.focus == FocusCheckState::non_edit_clickable ||
        obs.focus == FocusCheckState::non_edit_container) {
      return WakeAction::abort_timeout_focus_not_edit;
    }
    return WakeAction::abort_timeout_focus_not_logon_ui;
  }

  if (obs.desktop == LockDesktopKind::default_desktop) {
    if (!state.primary_space_sent) {
      return WakeAction::send_space_on_default;
    }
    if (!state.second_escape_space_sent &&
        obs.elapsed_ms >= kLockCurtainSecondWakeMs) {
      return WakeAction::send_escape_then_space_on_default;
    }
    if (!state.third_top_click_sent &&
        obs.elapsed_ms >= kLockCurtainThirdWakeClickMs) {
      return WakeAction::click_safe_top_center_on_default;
    }
    return WakeAction::wait_poll_step;
  }

  if (obs.desktop == LockDesktopKind::winlogon_desktop) {
    const bool uia_cooldown_elapsed =
        !state.has_attempted_uia_focus ||
        obs.elapsed_ms >=
            state.last_uia_focus_attempt_ms + kUiaSetFocusRetryCooldownMs;
    if (state.uia_focus_attempts < kUiaMaxSetFocusAttempts &&
        uia_cooldown_elapsed) {
      return WakeAction::attempt_uia_focus_on_winlogon;
    }
    // On builds where a curtain lives on Winlogon itself (and no wake key was
    // sent on Default), send at most one Space only if focus is NOT on a
    // clickable control (Button/Hyperlink/ListItem) or another process.
    if (!state.primary_space_sent && !state.winlogon_space_sent &&
        state.has_attempted_uia_focus &&
        obs.focus != FocusCheckState::non_edit_clickable &&
        obs.focus != FocusCheckState::wrong_process) {
      return WakeAction::send_space_on_winlogon_curtain;
    }
    return WakeAction::wait_poll_step;
  }

  return WakeAction::wait_poll_step;
}

// Pre-injection failures (injected == false) must NEVER trigger anti-lockout
// backoff or cause clients to discard a saved PIN. Non-rejection pipe/helper
// errors may be resolved as accepted when WTS confirms the session unlocked.
inline PinFailurePolicyDecision DecideHelperErrorPolicyWithUnlockRecheck(
    std::string_view error, bool injected, bool session_verified_unlocked) {
  if (IsCredentialRejectionError(error)) {
    return {true, false, "rejected"};
  }
  if (IsCooldownError(error)) {
    return {false, false, "expired"};
  }
  if (error == "session_already_unlocked" || session_verified_unlocked) {
    return {false, true, "accepted"};
  }
  if (injected) {
    return {true, false, "expired"};
  }
  return {false, false, "expired"};
}

inline PinFailurePolicyDecision DecideHelperErrorPolicy(std::string_view error,
                                                        bool injected) {
  return DecideHelperErrorPolicyWithUnlockRecheck(error, injected, false);
}

inline bool CanRecheckClientExpiredStatus(std::string_view status,
                                          std::string_view reason,
                                          uint64_t cooldown_remaining_ms) {
  if (status != "expired") {
    return false;
  }
  if (cooldown_remaining_ms > 0) {
    return false;
  }
  if (IsCredentialRejectionError(reason) || IsCooldownError(reason)) {
    return false;
  }
  return true;
}

inline bool ShouldPromoteClientExpiredToAccepted(std::string_view status,
                                                 std::string_view reason,
                                                 uint64_t cooldown_remaining_ms,
                                                 bool console_locked) {
  return CanRecheckClientExpiredStatus(status, reason, cooldown_remaining_ms) &&
         !console_locked;
}

inline bool IsLastServiceUpdateResultFailure(std::string_view stage,
                                             std::string_view error,
                                             int64_t exit_code) {
  return !error.empty() || exit_code != 0 ||
         ContainsIgnoreCaseAscii(stage, "fail") ||
         ContainsIgnoreCaseAscii(stage, "error");
}

}  // namespace crossdesk::pin_unlock_policy

#endif  // CROSSDESK_PIN_UNLOCK_POLICY_GUARD_

#if !defined(CROSSDESK_PIN_UNLOCK_POLICY_ONLY)

#include <Windows.h>
#include <TlHelp32.h>
#include <objbase.h>
#include <UIAutomation.h>
#include <WtsApi32.h>
#include <libyuv.h>
#include <sddl.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <filesystem>
#include <functional>
#include <iostream>
#include <limits>
#include <memory>
#include <mutex>
#include <nlohmann/json.hpp>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "absolute_mouse_coordinates.h"
#include "interactive_desktop.h"
#include "named_pipe_deadline.h"
#include "pipe_security.h"
#include "path_manager.h"
#include "platform/path_backend.h"
#include "rd_log.h"
#include "relative_mouse_injection.h"
#include "session_helper_shared.h"
#include "session_ui_processes.h"
#include "secure_text_input.h"
#include "secure_desktop_dxgi_capture.h"
#include "secure_desktop_wgc_capture.h"
#include "capture_backend_policy.h"
#include "capture_frame_pacer.h"
#include "secure_desktop_nv12_cache.h"
#include "service_lifetime.h"
#include "shutdown_order.h"
#include "shared_capture_lifecycle.h"
#include "shared_capture_configuration.h"
#include "extended_display_topology_win.h"
#include "usbmmidd_policy.h"
#include "usbmmidd_virtual_display.h"
#include "windows_cursor_state.h"
#include "cursor_draw.h"
#include "windows_keyboard_input.h"
#include "windows_text_input.h"
#include "../unlock/windows_unlock.h"
#include "../windows_thread_dpi.h"
#include "../privacy/privacy_uiaccess_overlay.h"

namespace {

using crossdesk::get_logger;
using crossdesk::InitLogger;
using crossdesk::ScopedInteractiveDesktop;
using Json = nlohmann::json;

constexpr DWORD kSessionHelperStatePollMs = 1000;
constexpr ULONGLONG kCaptureOwnerLeaseMs = 4000;

std::atomic<HANDLE> g_session_helper_desktop_switch_event{nullptr};

struct InputDesktopInfo {
  bool available = false;
  DWORD error_code = 0;
  std::string name;
};

struct HelperState {
  std::mutex mutex;
  DWORD session_id = 0xFFFFFFFF;
  DWORD process_id = 0;
  bool session_locked = false;
  bool input_desktop_available = false;
  DWORD input_desktop_error_code = 0;
  std::string input_desktop_name;
  bool lock_app_visible = false;
  bool logon_ui_visible = false;
  bool consent_ui_visible = false;
  bool ui_processes_complete = false;
  bool secure_desktop_active = false;
  HWND foreground_window = nullptr;
  ULONGLONG started_at_tick = 0;
  ULONGLONG last_update_tick = 0;
};

struct SecureCaptureRequest : crossdesk::SharedCaptureConfiguration {
  std::string interactive_stage;
  std::string interactive_desktop;
  std::shared_ptr<void> owner_process;
  DWORD owner_pid = 0;
};

struct SecureMouseRequest {
  bool relative = false;
  int x = 0;
  int y = 0;
  int wheel = 0;
  int flag = 0;
  std::string interactive_stage;
  std::string interactive_desktop;
};

struct SecureSharedCaptureState {
  DWORD session_id = 0xFFFFFFFF;
  SecureCaptureRequest request;
  HANDLE frame_mapping = nullptr;
  HANDLE frame_ready_event = nullptr;
  uint8_t* frame_view = nullptr;
  uint32_t sequence = 0;
  std::atomic<ULONGLONG> last_owner_refresh{0};
  std::atomic<int> frame_rate{30};
  // Last member: joins/cleans the producer before any captured state is destroyed.
  crossdesk::SharedCaptureLifecycle lifecycle;
};

struct IpcSecurityAttributes {
  IpcSecurityAttributes() = default;
  ~IpcSecurityAttributes() {
    if (security_descriptor_ != nullptr) {
      LocalFree(security_descriptor_);
    }
  }

  bool Initialize(const wchar_t* sddl =
                      crossdesk::kCrossDeskPrivilegedPipeSddl) {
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

void InitializeHelperLogger() {
  static std::once_flag once_flag;
  std::call_once(once_flag, []() {
    crossdesk::PathManager path_manager("CrossDeck");
    const auto initialize = [&](const std::filesystem::path& log_path) {
      if (log_path.empty() || !path_manager.CreateDirectories(log_path)) return false;
      try {
        InitLogger(log_path);
        // Creating a directory does not prove its existing log is writable.
        // Force lazy sink creation here so an access failure can be recovered.
        get_logger();
        return true;
      } catch (const spdlog::spdlog_ex&) {
        return false;
      }
    };
    if (initialize(path_manager.GetLogPath() / "session_helper")) return;
    // The ordinary session helper uses the user's token. A portable helper
    // installed in Program Files cannot append to a SYSTEM-owned capture log.
    if (initialize(crossdesk::platform::GetLogPath("CrossDeck") /
                   "session_helper")) return;
    InitLogger("logs/session_helper");
  });
}

void EnablePerMonitorDpiAwareness() {
  SetProcessDpiAwarenessContext(
      DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
}

void CALLBACK SessionHelperDesktopSwitchWinEventProc(
    HWINEVENTHOOK, DWORD event, HWND, LONG, LONG, DWORD, DWORD) {
  if (event != EVENT_SYSTEM_DESKTOPSWITCH) {
    return;
  }

  HANDLE event_handle =
      g_session_helper_desktop_switch_event.load(std::memory_order_relaxed);
  if (event_handle != nullptr) {
    SetEvent(event_handle);
  }
}

void EnsureSessionHelperMessageQueue() {
  MSG message{};
  PeekMessageW(&message, nullptr, WM_USER, WM_USER, PM_NOREMOVE);
}

void PumpSessionHelperMessages() {
  MSG message{};
  while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
    TranslateMessage(&message);
    DispatchMessageW(&message);
  }
}

DWORD WaitForSessionHelperStateChange(HANDLE stop_event,
                                      HANDLE desktop_switch_event) {
  std::vector<HANDLE> wait_handles;
  if (stop_event != nullptr) {
    wait_handles.push_back(stop_event);
  }
  if (desktop_switch_event != nullptr) {
    wait_handles.push_back(desktop_switch_event);
  }

  const DWORD handle_count = static_cast<DWORD>(wait_handles.size());
  // A working hook wakes us on desktop changes. Status requests refresh
  // independently, so idle message traffic need not trigger a process scan.
  for (;;) {
    const DWORD wait_result = MsgWaitForMultipleObjects(
        handle_count, wait_handles.empty() ? nullptr : wait_handles.data(), FALSE,
        INFINITE, QS_ALLINPUT);
    if (wait_result != WAIT_OBJECT_0 + handle_count) return wait_result;
    PumpSessionHelperMessages();
  }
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

bool IsCredentialUiVisible(bool session_locked, bool logon_ui_running,
                           bool consent_ui_visible,
                           bool input_desktop_available,
                           bool secure_desktop_active) {
  return consent_ui_visible ||
         ((session_locked || secure_desktop_active) &&
          (logon_ui_running || !input_desktop_available));
}

std::string BuildErrorJson(const char* error, DWORD error_code = 0) {
  Json json;
  json["ok"] = false;
  json["error"] = error;
  if (error_code != 0) {
    json["code"] = error_code;
  }
  return json.dump();
}

// Serialize event and IPC probes so an older observation cannot overwrite a
// desktop switch that occurred while enumerating processes.
void UpdateHelperStateLocked(HelperState* helper_state) {
  const ULONGLONG sample_started = GetTickCount64();
  helper_state->foreground_window = GetForegroundWindow();
  const auto processes = crossdesk::QuerySessionUiProcesses(helper_state->session_id);
  // Process enumeration can straddle an unlock. Observe the input desktop
  // afterwards, and expose the sample's start time for service-side rejection.
  InputDesktopInfo desktop_info = GetInputDesktopInfo();
  const bool secure_desktop_active = crossdesk::IsSecureInputDesktop(
      desktop_info.available, desktop_info.name, desktop_info.error_code);
  bool session_locked = false;
  if (!QuerySessionLockState(helper_state->session_id, &session_locked)) {
    session_locked =
        processes.lock_app || processes.logon || secure_desktop_active;
  }
  const bool lock_app_visible = session_locked && processes.lock_app;

  if (!helper_state->last_update_tick ||
      helper_state->input_desktop_name != desktop_info.name ||
      helper_state->input_desktop_available != desktop_info.available ||
      helper_state->input_desktop_error_code != desktop_info.error_code ||
      helper_state->session_locked != session_locked ||
      helper_state->lock_app_visible != lock_app_visible ||
      helper_state->logon_ui_visible != processes.logon ||
      helper_state->consent_ui_visible != processes.consent ||
      helper_state->secure_desktop_active != secure_desktop_active) {
    const bool credential_ui_visible = IsCredentialUiVisible(
        session_locked, processes.logon, processes.consent,
        desktop_info.available, secure_desktop_active);
    LOG_INFO(
        "Session helper state: session_id={}, input_desktop='{}', "
        "input_desktop_available={}, input_desktop_error={}, "
        "session_locked={}, lock_app_visible={}, logon_ui_running={}, "
        "consent_ui_visible={}, secure_desktop_active={}, stage={}",
        helper_state->session_id, desktop_info.name, desktop_info.available,
        desktop_info.error_code, session_locked, lock_app_visible,
        processes.logon, processes.consent, secure_desktop_active,
        DetermineInteractiveStage(lock_app_visible, credential_ui_visible,
                                  secure_desktop_active));
  }
  helper_state->session_locked = session_locked;
  helper_state->input_desktop_available = desktop_info.available;
  helper_state->input_desktop_error_code = desktop_info.error_code;
  helper_state->input_desktop_name = desktop_info.name;
  helper_state->lock_app_visible = lock_app_visible;
  helper_state->logon_ui_visible = processes.logon;
  helper_state->consent_ui_visible = processes.consent;
  helper_state->ui_processes_complete = processes.complete;
  helper_state->secure_desktop_active = secure_desktop_active;
  helper_state->last_update_tick = sample_started;
}

bool NeedsHelperStateRefresh(const HelperState& state) {
  const auto age = GetTickCount64() - state.last_update_tick;
  if (age >= kSessionHelperStatePollMs) return true;
  if (age < crossdesk::kActiveSessionPollMs) return false;

  // Reuse a stable user desktop for at most one second. A UAC prompt can
  // take focus on Default without triggering a desktop switch.
  return !state.ui_processes_complete || !state.input_desktop_available ||
         state.session_locked || state.secure_desktop_active ||
         state.consent_ui_visible || state.foreground_window != GetForegroundWindow() ||
         !crossdesk::IsDefaultDesktopReceivingInput();
}

std::string BuildHelperStatusResponse(HelperState* helper_state) {
  if (helper_state == nullptr) {
    return BuildErrorJson("invalid_state");
  }

  Json json;
  std::lock_guard<std::mutex> lock(helper_state->mutex);
  if (NeedsHelperStateRefresh(*helper_state)) UpdateHelperStateLocked(helper_state);
  const bool credential_ui_visible = IsCredentialUiVisible(
      helper_state->session_locked, helper_state->logon_ui_visible,
      helper_state->consent_ui_visible,
      helper_state->input_desktop_available,
      helper_state->secure_desktop_active);
  const bool unlock_ui_visible =
      credential_ui_visible || helper_state->secure_desktop_active;
  json["ok"] = true;
  json["session_id"] = helper_state->session_id;
  json["process_id"] = helper_state->process_id;
  json["session_locked"] = helper_state->session_locked;
  json["sample_started_tick"] = helper_state->last_update_tick;
  json["input_desktop_available"] = helper_state->input_desktop_available;
  json["input_desktop_error_code"] = helper_state->input_desktop_error_code;
  json["input_desktop"] = helper_state->input_desktop_name;
  json["lock_app_visible"] = helper_state->lock_app_visible;
  json["logon_ui_visible"] = helper_state->logon_ui_visible;
  json["consent_ui_visible"] = helper_state->consent_ui_visible;
  json["ui_processes_complete"] = helper_state->ui_processes_complete;
  json["secure_desktop_active"] = helper_state->secure_desktop_active;
  json["credential_ui_visible"] = credential_ui_visible;
  json["unlock_ui_visible"] = unlock_ui_visible;
  json["interactive_stage"] = DetermineInteractiveStage(
      helper_state->lock_app_visible, credential_ui_visible,
      helper_state->secure_desktop_active);
  json["uptime_ms"] = GetTickCount64() >= helper_state->started_at_tick
                          ? (GetTickCount64() - helper_state->started_at_tick)
                          : 0;
  json["state_age_ms"] =
      GetTickCount64() >= helper_state->last_update_tick
          ? (GetTickCount64() - helper_state->last_update_tick)
          : 0;
  return json.dump();
}

// Driver install and monitor plug/unplug take seconds. They run on a worker
// so the status pipe stays responsive;
// the GUI polls the status command until |busy| clears.
enum class VirtualDisplaySlot { headless, privacy, extended, driver_install };

struct VirtualDisplayJobState {
  std::mutex mutex;
  std::thread worker;
  bool busy = false;
  // Monitors this helper plugged and has not yet unplugged. Unplug releases
  // only these, so a monitor the user plugged for other software survives.
  int plugged_by_helper = 0;
  int plugged_for_privacy = 0;
  int plugged_for_extended = 0;
  crossdesk::UsbmmiddPlug privacy_plug;
  crossdesk::UsbmmiddPlug extended_plug;
  DWORD extended_owner_pid = 0;
  HANDLE extended_owner_process = nullptr;
  HANDLE extended_watchdog_stop = nullptr;
  std::thread extended_watchdog;
  std::filesystem::path extended_recovery_path =
      crossdesk::DefaultExtendedDisplayRecoveryPath(
          L"extended_display_helper_recovery.json");

  int* OwnedMonitorsPtr(VirtualDisplaySlot slot) {
    switch (slot) {
      case VirtualDisplaySlot::headless:
        return &plugged_by_helper;
      case VirtualDisplaySlot::privacy:
        return &plugged_for_privacy;
      case VirtualDisplaySlot::extended:
        return &plugged_for_extended;
      case VirtualDisplaySlot::driver_install:
        return nullptr;
    }
    return nullptr;
  }

  crossdesk::UsbmmiddPlug* PlugOwnerPtr(VirtualDisplaySlot slot) {
    switch (slot) {
      case VirtualDisplaySlot::privacy:
        return &privacy_plug;
      case VirtualDisplaySlot::extended:
        return &extended_plug;
      case VirtualDisplaySlot::headless:
      case VirtualDisplaySlot::driver_install:
        return nullptr;
    }
    return nullptr;
  }

  // An unplug that arrived while a plug was running; the plug worker honours
  // it on completion so a cancelled session never leaves a monitor behind.
  bool unplug_queued = false;
  std::string last_action;
  std::string last_error;

  void StopExtendedWatchdog() {
    HANDLE stop_event = nullptr;
    std::thread watchdog;
    {
      std::lock_guard<std::mutex> lock(mutex);
      stop_event = extended_watchdog_stop;
      if (stop_event != nullptr) SetEvent(stop_event);
      if (extended_watchdog.joinable() &&
          extended_watchdog.get_id() != std::this_thread::get_id()) {
        watchdog = std::move(extended_watchdog);
      }
    }
    if (watchdog.joinable()) watchdog.join();
    HANDLE owner_to_close = nullptr;
    HANDLE stop_to_close = nullptr;
    {
      std::lock_guard<std::mutex> lock(mutex);
      if (!extended_watchdog.joinable()) {
        owner_to_close = extended_owner_process;
        extended_owner_process = nullptr;
        stop_to_close = extended_watchdog_stop;
        extended_watchdog_stop = nullptr;
      }
    }
    if (owner_to_close != nullptr) CloseHandle(owner_to_close);
    if (stop_to_close != nullptr) CloseHandle(stop_to_close);
  }

  ~VirtualDisplayJobState() {
    {
      std::lock_guard<std::mutex> lock(mutex);
      if (busy && last_action == "extended-plug") {
        unplug_queued = true;
      }
    }
    StopExtendedWatchdog();
    if (worker.joinable()) worker.join();
    // An in-flight extended-plug worker may have armed a watchdog just before
    // exiting; stop and join it so no joinable std::thread or handle leaks.
    StopExtendedWatchdog();
    if (plugged_for_extended > 0) {
      std::string release_error;
      if (crossdesk::ReleaseUsbmmiddDisplays(plugged_for_extended,
                                             &release_error, &extended_plug)) {
        crossdesk::RemoveExtendedDisplayRecoveryRecord(extended_recovery_path);
        plugged_for_extended = 0;
      } else {
        LOG_WARN("Session helper shutdown: extended display release failed, "
                 "error={}",
                 release_error);
      }
    }
  }
};

// Virtual display commands install/control a display driver and alter desktop
// topology, so they are accepted only from an elevated or SYSTEM CrossDeck.exe
// in this helper's own installation directory.
bool IsTrustedVirtualDisplayClient(HANDLE pipe) {
  return crossdesk::VerifyPrivilegedPipeClient(
      pipe, /*allow_client_exe=*/true, /*allow_service_exe=*/false,
      /*allow_impersonation_fallback_for_user_server=*/false);
}

void ArmExtendedOwnerWatchdog(VirtualDisplayJobState* job, HANDLE caller_handle,
                              DWORD caller_pid) {
  job->StopExtendedWatchdog();
  if (caller_handle == nullptr) return;
  HANDLE stop_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  if (stop_event == nullptr) {
    CloseHandle(caller_handle);
    return;
  }
  std::lock_guard<std::mutex> lock(job->mutex);
  job->extended_owner_process = caller_handle;
  job->extended_watchdog_stop = stop_event;
  job->extended_owner_pid = caller_pid;
  job->extended_watchdog = std::thread([job, stop_event, caller_handle,
                                        caller_pid]() {
    HANDLE wait_handles[2] = {stop_event, caller_handle};
    const DWORD wait_res =
        WaitForMultipleObjects(2, wait_handles, FALSE, INFINITE);
    if (wait_res != WAIT_OBJECT_0 + 1) {
      return;
    }
    LOG_WARN("Session helper: extended display caller process (pid={}) exited "
             "unexpectedly; auto-releasing extended virtual display",
             caller_pid);
    while (true) {
      std::unique_lock<std::mutex> lock(job->mutex);
      if (job->extended_watchdog_stop != stop_event) return;
      if (job->plugged_for_extended <= 0 &&
          !(job->busy && job->last_action == "extended-plug")) {
        return;
      }
      if (job->busy) {
        if (job->last_action == "extended-plug") {
          job->unplug_queued = true;
          return;
        }
        lock.unlock();
        Sleep(50);
        continue;
      }
      job->busy = true;
      job->last_action = "extended-crash-cleanup";
      job->last_error.clear();
      const int count = job->plugged_for_extended;
      const auto recovery_path = job->extended_recovery_path;
      lock.unlock();

      std::string release_error;
      const bool released = crossdesk::ReleaseUsbmmiddDisplays(
          count, &release_error, &job->extended_plug);
      if (released) {
        crossdesk::RemoveExtendedDisplayRecoveryRecord(recovery_path);
      }

      lock.lock();
      if (released) {
        job->plugged_for_extended = 0;
        job->extended_owner_pid = 0;
        LOG_INFO("Session helper: auto-released extended display after caller "
                 "pid={} exit",
                 caller_pid);
      } else {
        job->last_error = release_error.empty() ? "extended_crash_cleanup_failed"
                                                : release_error;
        LOG_WARN("Session helper: failed to auto-release extended display for "
                 "exited pid={}, error={}",
                 caller_pid, job->last_error);
      }
      job->busy = false;
      return;
    }
  });
}

std::string BuildVirtualDisplayStatusResponse(VirtualDisplayJobState* job) {
  const crossdesk::UsbmmiddStatus status = crossdesk::QueryUsbmmiddStatus();
  const bool vda_eligible =
      !crossdesk::IsCrossDeckVdaPolicyBlocked() &&
      crossdesk::vda::IsCurrentSystemEligibleForCrossDeckVda();
  const bool vda_package_available =
      vda_eligible && crossdesk::vda::LocateCrossDeckVdaPackage().Available();
  const bool vda_interface_ready =
      vda_eligible && crossdesk::vda::ProbeCrossDeckVdaInterface();
  const bool vda_driver_installed =
      vda_interface_ready ||
      (vda_eligible && crossdesk::vda::IsCrossDeckVdaDriverInstalled());

  crossdesk::VirtualDisplayBackendSelectionInput sel{};
#if defined(_WIN64)
  sel.is_64bit_build = true;
#endif
  sel.is_os_eligible_for_vda = vda_eligible;
  sel.vda_interface_ready = vda_interface_ready;
  sel.vda_package_available = vda_package_available;
  sel.vda_blocked_by_policy = crossdesk::IsCrossDeckVdaPolicyBlocked();
  sel.usbmmidd_package_available = status.package_available;
  sel.usbmmidd_driver_installed = status.driver_installed;
  const auto active_backend = crossdesk::SelectVirtualDisplayBackend(sel);

  Json json;
  json["ok"] = true;
  json["backend"] = crossdesk::VirtualDisplayBackendName(active_backend);
  json["vda_package_available"] = vda_package_available;
  json["vda_driver_installed"] = vda_driver_installed;
  json["vda_interface_ready"] = vda_interface_ready;
  json["package_available"] =
      vda_interface_ready || vda_package_available || status.package_available;
  json["package_directory"] = status.package_directory;
  json["driver_installed"] = vda_driver_installed || status.driver_installed;
  json["plugged_monitors"] = crossdesk::CountManagedVirtualMonitors();
  std::lock_guard<std::mutex> lock(job->mutex);
  json["busy"] = job->busy;
  json["last_action"] = job->last_action;
  json["last_error"] = job->last_error;
  json["extended_plugged"] = job->plugged_for_extended;
  json["extended_owner_pid"] = job->extended_owner_pid;
  if (job->extended_plug.added) {
    json["extended_target_luid_high"] = std::get<0>(*job->extended_plug.added);
    json["extended_target_luid_low"] = std::get<1>(*job->extended_plug.added);
    json["extended_target_id"] = std::get<2>(*job->extended_plug.added);
  }
  return json.dump();
}

std::string StartVirtualDisplayJob(
    VirtualDisplayJobState* job, const char* action, VirtualDisplaySlot slot,
    std::function<bool(std::string*)> work) {
  std::lock_guard<std::mutex> lock(job->mutex);
  if (job->busy) return BuildErrorJson("virtual_display_busy");
  // A finished worker no longer touches the mutex; joining under it is safe.
  if (job->worker.joinable()) job->worker.join();
  job->busy = true;
  job->unplug_queued = false;
  job->last_action = action;
  job->last_error.clear();
  LOG_INFO("Session helper virtual display job started: {}", action);
  job->worker = std::thread([job, action, slot, work = std::move(work)]() {
    std::string error;
    bool ok = work(&error);
    // Consume cancellation and publish completion under the same lock. An
    // unplug that arrives later will start its own job and see the final count.
    std::unique_lock<std::mutex> lock(job->mutex);
    int* owned = job->OwnedMonitorsPtr(slot);
    if (job->unplug_queued && owned != nullptr && *owned > 0) {
      const int count = *owned;
      crossdesk::UsbmmiddPlug* plug_owner = job->PlugOwnerPtr(slot);
      const auto recovery_path = job->extended_recovery_path;
      lock.unlock();
      std::string release_error;
      const bool released =
          crossdesk::ReleaseUsbmmiddDisplays(count, &release_error, plug_owner);
      if (released && slot == VirtualDisplaySlot::extended) {
        crossdesk::RemoveExtendedDisplayRecoveryRecord(recovery_path);
      }
      lock.lock();
      if (released) {
        *owned = 0;
        if (slot == VirtualDisplaySlot::extended) {
          job->extended_owner_pid = 0;
          if (job->extended_watchdog_stop != nullptr) {
            SetEvent(job->extended_watchdog_stop);
          }
        }
      } else {
        ok = false;
        error = release_error;
      }
    }
    job->unplug_queued = false;
    if (ok) {
      LOG_INFO("Session helper virtual display job finished: {}", action);
    } else {
      LOG_WARN("Session helper virtual display job failed: {}, error={}",
               action, error);
    }
    job->busy = false;
    job->last_error = ok ? std::string() : (error.empty() ? "unknown" : error);
  });
  Json json;
  json["ok"] = true;
  json["pending"] = true;
  return json.dump();
}

std::string HandleVirtualDisplayCommand(const std::string& command,
                                       HANDLE pipe,
                                       VirtualDisplayJobState* job,
                                       bool* handled) {
  *handled = true;
  if (command == crossdesk::kCrossDeskVirtualDisplayStatusCommand) {
    return BuildVirtualDisplayStatusResponse(job);
  }
  const bool extended_unplug =
      command == crossdesk::kCrossDeskExtendedDisplayUnplugCommand;
  const bool privacy_unplug =
      command == crossdesk::kCrossDeskPrivacyDisplayUnplugCommand;
  const bool unplug =
      extended_unplug || privacy_unplug ||
      command == crossdesk::kCrossDeskVirtualDisplayUnplugCommand;
  const bool install_driver =
      command == crossdesk::kCrossDeskVirtualDisplayInstallDriverCommand;
  const bool mutating =
      unplug || install_driver ||
      command.rfind(crossdesk::kCrossDeskVirtualDisplayPlugCommandPrefix, 0) ==
          0;
  if (mutating && !IsTrustedVirtualDisplayClient(pipe)) {
    LOG_WARN("Session helper rejected virtual display command '{}' from an "
             "untrusted client",
             command);
    return BuildErrorJson("virtual_display_client_not_allowed",
                          ERROR_ACCESS_DENIED);
  }
  if (install_driver) {
    return StartVirtualDisplayJob(
        job, "install-driver", VirtualDisplaySlot::driver_install,
        [](std::string* error) {
          crossdesk::VirtualDisplayBackendKind installed_kind =
              crossdesk::VirtualDisplayBackendKind::kNone;
          const DWORD rc = crossdesk::InstallPreferredVirtualDisplayDriver(
              error, &installed_kind);
          if (rc == ERROR_SUCCESS) {
            LOG_INFO("Session helper installed virtual display driver ({})",
                     crossdesk::VirtualDisplayBackendName(installed_kind));
            return true;
          }
          return false;
        });
  }
  if (extended_unplug) {
    {
      std::lock_guard<std::mutex> lock(job->mutex);
      if (job->busy && job->last_action == "extended-plug") {
        job->unplug_queued = true;
        Json json;
        json["ok"] = true;
        json["pending"] = true;
        json["queued"] = true;
        return json.dump();
      }
    }
    job->StopExtendedWatchdog();
    return StartVirtualDisplayJob(
        job, "extended-unplug", VirtualDisplaySlot::extended,
        [job](std::string* error) {
          int count = 0;
          std::filesystem::path recovery_path;
          {
            std::lock_guard<std::mutex> lock(job->mutex);
            count = job->plugged_for_extended;
            recovery_path = job->extended_recovery_path;
          }
          if (!crossdesk::ReleaseUsbmmiddDisplays(count, error,
                                                  &job->extended_plug)) {
            return false;
          }
          crossdesk::RemoveExtendedDisplayRecoveryRecord(recovery_path);
          std::lock_guard<std::mutex> lock(job->mutex);
          job->plugged_for_extended = 0;
          job->extended_owner_pid = 0;
          return true;
        });
  }
  if (unplug) {
    const VirtualDisplaySlot slot =
        privacy_unplug ? VirtualDisplaySlot::privacy
                       : VirtualDisplaySlot::headless;
    {
      std::lock_guard<std::mutex> lock(job->mutex);
      if (job->busy &&
          job->last_action == (privacy_unplug ? "privacy-plug" : "plug")) {
        job->unplug_queued = true;
        Json json;
        json["ok"] = true;
        json["pending"] = true;
        json["queued"] = true;
        return json.dump();
      }
    }
    return StartVirtualDisplayJob(
        job, "unplug", slot, [job, slot](std::string* error) {
          int count = 0;
          {
            std::lock_guard<std::mutex> lock(job->mutex);
            int* owned = job->OwnedMonitorsPtr(slot);
            count = owned != nullptr ? *owned : 0;
          }
          if (!crossdesk::ReleaseUsbmmiddDisplays(count, error,
                                                  job->PlugOwnerPtr(slot))) {
            return false;
          }
          std::lock_guard<std::mutex> lock(job->mutex);
          if (int* owned = job->OwnedMonitorsPtr(slot)) *owned = 0;
          return true;
        });
  }

  crossdesk::VirtualDisplayMode mode;
  uint32_t requested_caller_pid = 0;
  if (crossdesk::ParseExtendedDisplayPlugCommand(command, &mode,
                                                 &requested_caller_pid)) {
    ULONG pipe_client_pid = 0;
    if (!GetNamedPipeClientProcessId(pipe, &pipe_client_pid) ||
        pipe_client_pid == 0) {
      return BuildErrorJson("client_pid_unavailable", ERROR_ACCESS_DENIED);
    }
    if (requested_caller_pid != 0 &&
        requested_caller_pid != static_cast<uint32_t>(pipe_client_pid)) {
      LOG_WARN("Session helper rejected extended plug with mismatched caller "
               "PID: requested={}, actual={}",
               requested_caller_pid, pipe_client_pid);
      return BuildErrorJson("caller_pid_mismatch", ERROR_ACCESS_DENIED);
    }
    {
      std::lock_guard<std::mutex> lock(job->mutex);
      if (job->plugged_for_privacy > 0) {
        return BuildErrorJson("privacy_display_active");
      }
      if (job->plugged_for_extended > 0) {
        return BuildErrorJson("extended_display_already_active");
      }
    }
    HANDLE caller_handle = OpenProcess(SYNCHRONIZE, FALSE, pipe_client_pid);
    if (caller_handle == nullptr) {
      return BuildErrorJson("caller_process_open_failed", GetLastError());
    }
    const DWORD verified_pid = static_cast<DWORD>(pipe_client_pid);
    const std::string reply = StartVirtualDisplayJob(
        job, "extended-plug", VirtualDisplaySlot::extended,
        [job, mode, caller_handle, verified_pid](std::string* error) {
          std::filesystem::path recovery_path;
          {
            std::lock_guard<std::mutex> lock(job->mutex);
            recovery_path = job->extended_recovery_path;
          }
          crossdesk::ExtendedDisplayRecoveryRecord rec{};
          rec.version = crossdesk::kExtendedDisplayRecoveryVersion;
          rec.owner_pid = static_cast<uint32_t>(verified_pid);
          rec.plugged_count = 1;
          rec.via_helper = true;
          crossdesk::WriteExtendedDisplayRecoveryRecord(recovery_path, rec);

          int plugged = 0;
          crossdesk::ExtendedDisplayTargetInfo target{};
          const bool ok = crossdesk::ProvisionExtendedUsbmmiddMonitorRaw(
              mode, &plugged, &job->extended_plug, &target, error,
              /*allow_driver_install=*/false);
          if (!ok || plugged <= 0) {
            crossdesk::RemoveExtendedDisplayRecoveryRecord(recovery_path);
            CloseHandle(caller_handle);
            return false;
          }

          if (target.Valid()) {
            rec.target_luid_high =
                static_cast<int32_t>(target.adapter_luid_high);
            rec.target_luid_low =
                static_cast<uint32_t>(target.adapter_luid_low);
            rec.target_id = static_cast<uint32_t>(target.target_id);
            crossdesk::WriteExtendedDisplayRecoveryRecord(recovery_path, rec);
          }

          // If the caller already exited while we were plugging, immediately
          // release so no ghost display can survive a mid-plug crash.
          if (WaitForSingleObject(caller_handle, 0) == WAIT_OBJECT_0) {
            CloseHandle(caller_handle);
            std::string release_err;
            if (crossdesk::ReleaseUsbmmiddDisplays(plugged, &release_err,
                                                   &job->extended_plug)) {
              crossdesk::RemoveExtendedDisplayRecoveryRecord(recovery_path);
            }
            if (error) *error = "caller_exited_during_plug";
            return false;
          }

          bool queued_unplug = false;
          {
            std::lock_guard<std::mutex> lock(job->mutex);
            job->plugged_for_extended += plugged;
            job->extended_owner_pid = verified_pid;
            queued_unplug = job->unplug_queued;
          }
          if (queued_unplug) {
            CloseHandle(caller_handle);
          } else {
            ArmExtendedOwnerWatchdog(job, caller_handle, verified_pid);
          }
          return true;
        });
    if (reply.find("\"ok\":true") == std::string::npos) {
      CloseHandle(caller_handle);
    }
    return reply;
  }

  const bool for_privacy =
      command == crossdesk::kCrossDeskPrivacyDisplayPlugCommand ||
      crossdesk::ParseVirtualDisplayPlugCommand(command, &mode, true);
  if (for_privacy || crossdesk::ParseVirtualDisplayPlugCommand(command, &mode)) {
    if (for_privacy) {
      std::lock_guard<std::mutex> lock(job->mutex);
      if (job->plugged_for_extended > 0) {
        return BuildErrorJson("extended_display_active");
      }
    }
    const VirtualDisplaySlot slot =
        for_privacy ? VirtualDisplaySlot::privacy
                    : VirtualDisplaySlot::headless;
    const char* action = for_privacy ? "privacy-plug" : "plug";
    return StartVirtualDisplayJob(
        job, action, slot, [job, mode, for_privacy, slot](std::string* error) {
          int plugged = 0;
          const bool ok = crossdesk::ProvisionUsbmmiddDisplay(
              mode, &plugged, error, job->PlugOwnerPtr(slot), for_privacy);
          std::lock_guard<std::mutex> lock(job->mutex);
          if (int* owned = job->OwnedMonitorsPtr(slot)) *owned += plugged;
          return ok;
        });
  }
  if (command.rfind(crossdesk::kCrossDeskVirtualDisplayPlugCommandPrefix, 0) ==
      0) {
    return BuildErrorJson("invalid_virtual_display_mode");
  }
  *handled = false;
  return {};
}

void HelperIpcServerLoop(HANDLE stop_event, DWORD session_id,
                         const std::wstring& configured_pipe_name,
                         HelperState* helper_state,
                         VirtualDisplayJobState* virtual_display_job) {
  IpcSecurityAttributes security_attributes;
  if (!security_attributes.Initialize(crossdesk::kCrossDeskPrivilegedPipeSddl)) {
    LOG_ERROR("Helper IPC security initialization failed, error={}",
              GetLastError());
    return;
  }
  SECURITY_ATTRIBUTES* pipe_attributes = security_attributes.get();

  crossdesk::pipe_deadline_detail::Handle event(
      CreateEventW(nullptr, TRUE, FALSE, nullptr));
  if (event.value == nullptr) {
    LOG_ERROR("CreateEventW failed in helper IPC loop, error={}",
              GetLastError());
    return;
  }

  HANDLE pipe = INVALID_HANDLE_VALUE;
  std::wstring pipe_name =
      !configured_pipe_name.empty()
          ? configured_pipe_name
          : crossdesk::GetCrossDeskSessionHelperPipeName(session_id);
  while (stop_event == nullptr ||
         WaitForSingleObject(stop_event, 0) != WAIT_OBJECT_0) {
    if (pipe == INVALID_HANDLE_VALUE) {
      pipe = CreateNamedPipeW(
          pipe_name.c_str(),
          PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED |
              FILE_FLAG_FIRST_PIPE_INSTANCE,
          PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT |
              PIPE_REJECT_REMOTE_CLIENTS,
          1, 4096, 4096, 0, pipe_attributes);
    }
    if (pipe == INVALID_HANDLE_VALUE) {
      const DWORD pipe_err = GetLastError();
      LOG_ERROR("CreateNamedPipeW failed in helper, error={}", pipe_err);
      if (pipe_err == ERROR_ACCESS_DENIED) {
        LOG_ERROR("Session helper pipe already exists (possible squatting); "
                  "refusing to start");
        break;
      }
      if (stop_event != nullptr) {
        WaitForSingleObject(stop_event, 1000);
      }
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
      CloseHandle(pipe);
      pipe = INVALID_HANDLE_VALUE;
      continue;
    }

    if (!connected) {
      if (stop_event != nullptr) {
        HANDLE wait_handles[] = {stop_event, overlapped.hEvent};
        DWORD wait_result =
            WaitForMultipleObjects(2, wait_handles, FALSE, INFINITE);
        if (wait_result != WAIT_OBJECT_0 + 1) {
          CancelIoEx(pipe, &overlapped);
          DWORD ignored = 0;
          GetOverlappedResult(pipe, &overlapped, &ignored, TRUE);
          break;
        }
      } else {
        WaitForSingleObject(overlapped.hEvent, INFINITE);
      }
    }

    char buffer[1024] = {0};
    DWORD bytes_read = 0;
    DWORD transfer_error = ERROR_SUCCESS;
    if (crossdesk::pipe_deadline_detail::Transfer(
            pipe, event.value, false, buffer, sizeof(buffer) - 1,
            GetTickCount64() + 1000, &bytes_read, &transfer_error) &&
        bytes_read > 0) {
      std::string command(buffer, buffer + bytes_read);
      std::string response;
      std::string auth_reason;
      DWORD auth_error = ERROR_SUCCESS;
      if (!crossdesk::VerifyPrivilegedPipeClient(
              pipe, /*allow_client_exe=*/true, /*allow_service_exe=*/true,
              /*allow_impersonation_fallback_for_user_server=*/true,
              &auth_reason, &auth_error)) {
        LOG_WARN("Session helper rejected IPC client: reason={}, error={}",
                 auth_reason, auth_error);
        response = BuildErrorJson("client_not_authorized",
                                  auth_error != ERROR_SUCCESS
                                      ? auth_error
                                      : ERROR_ACCESS_DENIED);
      } else {
        bool handled = false;
        if (command == crossdesk::kCrossDeskSessionHelperStatusCommand) {
          response = BuildHelperStatusResponse(helper_state);
        } else if (command == "ping") {
          response = "{\"ok\":true,\"reply\":\"pong\"}";
        } else if (response = HandleVirtualDisplayCommand(
                       command, pipe, virtual_display_job, &handled);
                   !handled) {
          response = BuildErrorJson("unknown_command");
        }
      }

      DWORD bytes_written = 0;
      if (crossdesk::pipe_deadline_detail::Transfer(
              pipe, event.value, true, const_cast<char*>(response.data()),
              static_cast<DWORD>(response.size()), GetTickCount64() + 1000,
              &bytes_written, &transfer_error)) {
        FlushFileBuffers(pipe);
      }
    }

    DisconnectNamedPipe(pipe);
  }
  if (pipe != INVALID_HANDLE_VALUE) {
    CloseHandle(pipe);
  }
}

std::wstring GetCurrentThreadDesktopNameW() {
  return crossdesk::GetDesktopNameW(GetThreadDesktop(GetCurrentThreadId()));
}

std::wstring DesktopNameForInteractiveStage(
    const std::string& interactive_stage,
    const std::string& interactive_desktop) {
  if (!interactive_desktop.empty()) {
    return Utf8ToWide(interactive_desktop);
  }
  if (interactive_stage == "credential-ui" ||
      interactive_stage == "secure-desktop") {
    return L"Winlogon";
  }
  if (interactive_stage == "lock-screen") {
    return L"Default";
  }
  return {};
}

struct DesktopSwitchDetails {
  std::string stage;
  std::string target_desktop;
  std::string current_desktop;
  DWORD error_code = ERROR_SUCCESS;
};

struct InputInjectionResult {
  bool ok = true;
  std::string error;
  DWORD error_code = ERROR_SUCCESS;
  DesktopSwitchDetails desktop;
};

DesktopSwitchDetails BuildDesktopSwitchDetails(
    const std::string& interactive_stage,
    const std::string& interactive_desktop) {
  DesktopSwitchDetails details;
  details.stage = interactive_stage;
  const std::wstring desktop_name =
      DesktopNameForInteractiveStage(interactive_stage, interactive_desktop);
  details.target_desktop =
      !desktop_name.empty() ? WideToUtf8(desktop_name) : "input-or-Winlogon";
  details.current_desktop = WideToUtf8(GetCurrentThreadDesktopNameW());
  return details;
}

InputInjectionResult BuildInputSuccess(DesktopSwitchDetails desktop) {
  InputInjectionResult result;
  result.desktop = std::move(desktop);
  return result;
}

InputInjectionResult BuildInputFailure(const char* error, DWORD error_code,
                                       DesktopSwitchDetails desktop) {
  desktop.error_code = error_code;
  desktop.current_desktop = WideToUtf8(GetCurrentThreadDesktopNameW());

  InputInjectionResult result;
  result.ok = false;
  result.error = error != nullptr ? error : "input_failed";
  result.error_code =
      error_code != ERROR_SUCCESS ? error_code : ERROR_GEN_FAILURE;
  result.desktop = std::move(desktop);
  return result;
}

Json BuildInputFailureJson(const InputInjectionResult& result) {
  Json json;
  json["ok"] = false;
  json["error"] = result.error;
  json["code"] = result.error_code;
  json["stage"] = result.desktop.stage;
  json["target_desktop"] = result.desktop.target_desktop;
  json["current_desktop"] = result.desktop.current_desktop;
  return json;
}

bool EnsureThreadInteractiveDesktopForStage(
    const std::string& interactive_stage,
    const std::string& interactive_desktop,
    ScopedInteractiveDesktop* desktop,
    DesktopSwitchDetails* switch_details = nullptr) {
  DesktopSwitchDetails local_details =
      BuildDesktopSwitchDetails(interactive_stage, interactive_desktop);
  if (switch_details != nullptr) {
    *switch_details = local_details;
  }

  std::wstring desktop_name =
      DesktopNameForInteractiveStage(interactive_stage, interactive_desktop);
  if (desktop_name.empty()) {
    desktop_name = L"Winlogon";
  }
  if (desktop->Bind(desktop_name)) {
    if (!desktop->IsReceivingInput()) {
      if (switch_details != nullptr) {
        switch_details->error_code = ERROR_REQUIRES_INTERACTIVE_WINDOWSTATION;
      }
      SetLastError(ERROR_REQUIRES_INTERACTIVE_WINDOWSTATION);
      return false;
    }
    if (switch_details != nullptr) {
      switch_details->target_desktop = WideToUtf8(desktop->name());
      switch_details->current_desktop = switch_details->target_desktop;
    }
    return true;
  }

  const DWORD error = GetLastError();
  if (switch_details != nullptr) {
    switch_details->error_code = error;
    switch_details->current_desktop = WideToUtf8(GetCurrentThreadDesktopNameW());
  }
  LOG_WARN(
      "Failed to switch secure input helper desktop, stage='{}', "
      "fallback='{}', error={}, current='{}'",
      interactive_stage, WideToUtf8(desktop_name), error,
      WideToUtf8(GetCurrentThreadDesktopNameW()));
  SetLastError(error);
  return false;
}

InputInjectionResult InjectKeyboardInput(
    int key_code, bool is_down, uint32_t scan_code, bool extended,
    const std::string& interactive_stage,
    const std::string& interactive_desktop) {
  ScopedInteractiveDesktop desktop;
  DesktopSwitchDetails desktop_switch;
  if (!EnsureThreadInteractiveDesktopForStage(interactive_stage,
                                              interactive_desktop,
                                              &desktop,
                                              &desktop_switch)) {
    const DWORD error = GetLastError();
    return BuildInputFailure("switch_interactive_desktop_failed",
                             error != ERROR_SUCCESS ? error : ERROR_GEN_FAILURE,
                             desktop_switch);
  }

  INPUT input =
      crossdesk::BuildWindowsKeyboardInput(key_code, is_down, scan_code,
                                           extended);

  SetLastError(ERROR_SUCCESS);
  UINT sent = SendInput(1, &input, sizeof(INPUT));
  if (sent != 1) {
    const DWORD error = GetLastError();
    return BuildInputFailure("send_input_failed",
                             error != ERROR_SUCCESS ? error : ERROR_GEN_FAILURE,
                             desktop_switch);
  }

  return BuildInputSuccess(std::move(desktop_switch));
}

InputInjectionResult InjectTextInput(
    const crossdesk::SecureTextInputRequest& request) {
  std::vector<INPUT> inputs;
  if (!crossdesk::BuildWindowsTextInputs(request.text, inputs)) {
    return BuildInputFailure("invalid_text_input", ERROR_INVALID_PARAMETER,
                            BuildDesktopSwitchDetails(request.stage,
                                                       request.desktop));
  }
  ScopedInteractiveDesktop desktop;
  DesktopSwitchDetails desktop_switch;
  if (!EnsureThreadInteractiveDesktopForStage(request.stage, request.desktop,
                                               &desktop, &desktop_switch)) {
    return BuildInputFailure("switch_interactive_desktop_failed", GetLastError(),
                             desktop_switch);
  }
  const UINT sent = crossdesk::SendWindowsTextInputs(
      inputs, [](INPUT* batch, UINT count) {
        return SendInput(count, batch, sizeof(INPUT));
      });
  if (sent != inputs.size()) {
    return BuildInputFailure("send_input_failed", GetLastError(), desktop_switch);
  }
  return BuildInputSuccess(std::move(desktop_switch));
}

struct ScopedZeroPinString {
  std::string value;
  void Zero() {
    if (!value.empty()) {
      SecureZeroMemory(value.data(), value.size());
      value.clear();
    }
  }
  ~ScopedZeroPinString() { Zero(); }
};

struct ScopedZeroPinWString {
  std::wstring value;
  void Zero() {
    if (!value.empty()) {
      SecureZeroMemory(value.data(), value.size() * sizeof(wchar_t));
      value.clear();
    }
  }
  ~ScopedZeroPinWString() { Zero(); }
};

template <typename T>
struct ScopedComPtr {
  T* ptr = nullptr;
  ~ScopedComPtr() { Reset(); }
  ScopedComPtr() = default;
  ScopedComPtr(const ScopedComPtr&) = delete;
  ScopedComPtr& operator=(const ScopedComPtr&) = delete;
  void Reset(T* next = nullptr) {
    if (ptr != nullptr) {
      ptr->Release();
    }
    ptr = next;
  }
  T* Detach() {
    T* out = ptr;
    ptr = nullptr;
    return out;
  }
};

DWORD FindLogonUiPidInSession(DWORD session_id) {
  if (session_id == 0xFFFFFFFF) return 0;
  HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
  if (snapshot == INVALID_HANDLE_VALUE) return 0;

  PROCESSENTRY32W entry{};
  entry.dwSize = sizeof(entry);
  DWORD found_pid = 0;
  for (BOOL more = Process32FirstW(snapshot, &entry); more;
       more = Process32NextW(snapshot, &entry)) {
    if (_wcsicmp(entry.szExeFile, L"LogonUI.exe") != 0) continue;
    DWORD pid_session = 0xFFFFFFFF;
    if (ProcessIdToSessionId(entry.th32ProcessID, &pid_session) &&
        pid_session == session_id &&
        crossdesk::IsVerifiedSystemUiProcess(
            entry.th32ProcessID, L"LogonUI.exe",
            /*require_system32_and_system_sid=*/true)) {
      found_pid = entry.th32ProcessID;
      break;
    }
  }
  CloseHandle(snapshot);
  return found_pid;
}

bool IsPidLogonUiInSession(DWORD pid, DWORD session_id,
                           DWORD expected_logon_pid) {
  if (pid == 0 || session_id == 0xFFFFFFFF) return false;
  if (expected_logon_pid != 0 && pid != expected_logon_pid) return false;
  DWORD pid_session = 0xFFFFFFFF;
  if (!ProcessIdToSessionId(pid, &pid_session) || pid_session != session_id) {
    return false;
  }
  return crossdesk::IsVerifiedSystemUiProcess(
      pid, L"LogonUI.exe", /*require_system32_and_system_sid=*/true);
}

bool SendVkTap(WORD vk) {
  INPUT inputs[2]{};
  inputs[0].type = INPUT_KEYBOARD;
  inputs[0].ki.wVk = vk;
  inputs[0].ki.wScan = static_cast<WORD>(MapVirtualKeyW(vk, MAPVK_VK_TO_VSC));
  inputs[0].ki.dwExtraInfo =
      static_cast<ULONG_PTR>(crossdesk::kInjectedKeyboardInputMarker);
  inputs[1] = inputs[0];
  inputs[1].ki.dwFlags = KEYEVENTF_KEYUP;
  return SendInput(2, inputs, sizeof(INPUT)) == 2;
}

bool SendCtrlA() {
  INPUT inputs[4]{};
  inputs[0].type = INPUT_KEYBOARD;
  inputs[0].ki.wVk = VK_CONTROL;
  inputs[0].ki.wScan =
      static_cast<WORD>(MapVirtualKeyW(VK_CONTROL, MAPVK_VK_TO_VSC));
  inputs[0].ki.dwExtraInfo =
      static_cast<ULONG_PTR>(crossdesk::kInjectedKeyboardInputMarker);

  inputs[1].type = INPUT_KEYBOARD;
  inputs[1].ki.wVk = 'A';
  inputs[1].ki.wScan = static_cast<WORD>(MapVirtualKeyW('A', MAPVK_VK_TO_VSC));
  inputs[1].ki.dwExtraInfo =
      static_cast<ULONG_PTR>(crossdesk::kInjectedKeyboardInputMarker);

  inputs[2] = inputs[1];
  inputs[2].ki.dwFlags = KEYEVENTF_KEYUP;

  inputs[3] = inputs[0];
  inputs[3].ki.dwFlags = KEYEVENTF_KEYUP;
  return SendInput(4, inputs, sizeof(INPUT)) == 4;
}

INPUT BuildAbsoluteMouseMoveInput(int x, int y);

bool SendSafeLockCurtainTopCenterClick() {
  crossdesk::ScopedWindowsPhysicalCoordinates physical_coordinates;
  const int primary_width = GetSystemMetrics(SM_CXSCREEN);
  const int primary_height = GetSystemMetrics(SM_CYSCREEN);
  if (primary_width <= 0 || primary_height <= 0) {
    return false;
  }
  const auto target =
      crossdesk::pin_unlock_policy::ComputeSafeLockCurtainClickPoint(
          primary_width, primary_height);
  INPUT down_inputs[2]{};
  down_inputs[0] = BuildAbsoluteMouseMoveInput(target.x, target.y);
  down_inputs[1].type = INPUT_MOUSE;
  down_inputs[1].mi.dwFlags = MOUSEEVENTF_LEFTDOWN;
  down_inputs[1].mi.dwExtraInfo = crossdesk::kInjectedMouseInputMarker;
  if (SendInput(2, down_inputs, sizeof(INPUT)) != 2) {
    return false;
  }
  Sleep(20);
  INPUT up_input{};
  up_input.type = INPUT_MOUSE;
  up_input.mi.dwFlags = MOUSEEVENTF_LEFTUP;
  up_input.mi.dwExtraInfo = crossdesk::kInjectedMouseInputMarker;
  return SendInput(1, &up_input, sizeof(INPUT)) == 1;
}

// POD VARIANT builders avoid VariantInit/VariantClear and keep zero static
// OleAut32.lib link dependency in crossdeck_session_helper.
VARIANT MakeUiaInt32Variant(LONG value) {
  VARIANT v{};
  v.vt = VT_I4;
  v.lVal = value;
  return v;
}

VARIANT MakeUiaBoolVariant(bool value) {
  VARIANT v{};
  v.vt = VT_BOOL;
  v.boolVal = value ? VARIANT_TRUE : VARIANT_FALSE;
  return v;
}

// Dynamically loads UIAutomation + OLE32 without statically linking
// Uiautomationcore.lib, Ole32.lib, OleAut32.lib, or Uuid.lib.
struct DynamicUiaSession {
  // Explicit standard Windows SDK GUIDs avoid static Uuid.lib / Uiautomationcore.lib.
  static constexpr GUID kClsidCUIAutomation8 = {
      0xe22ad333, 0xb25f, 0x460c,
      {0x83, 0xd0, 0x05, 0x81, 0x10, 0x73, 0x95, 0xc9}};
  static constexpr GUID kClsidCUIAutomation = {
      0xff48dba4, 0x60ef, 0x4201,
      {0xaa, 0x87, 0x54, 0x10, 0x3e, 0xef, 0x59, 0x4e}};
  static constexpr GUID kIidIUIAutomation = {
      0x30cbe57d, 0xd9d0, 0x452a,
      {0xab, 0x13, 0x7a, 0xc5, 0xac, 0x48, 0x25, 0xee}};
  static constexpr GUID kIidIUIAutomation2 = {
      0x34723aff, 0x0c9d, 0x49d0,
      {0x98, 0x96, 0x7a, 0xb5, 0x2d, 0xf8, 0xcd, 0x8a}};

  using CoInitExFn = HRESULT(WINAPI*)(LPVOID, DWORD);
  using CoUninitFn = void(WINAPI*)();
  using CoCreateFn =
      HRESULT(WINAPI*)(REFCLSID, LPUNKNOWN, DWORD, REFIID, LPVOID*);

  HMODULE uia_mod = nullptr;
  HMODULE ole_mod = nullptr;
  CoUninitFn co_uninit = nullptr;
  bool should_uninit = false;
  ScopedComPtr<IUIAutomation> automation;

  ~DynamicUiaSession() {
    // Release COM interfaces before CoUninitialize and FreeLibrary.
    automation.Reset();
    if (should_uninit && co_uninit != nullptr) {
      co_uninit();
    }
    if (ole_mod != nullptr) FreeLibrary(ole_mod);
    if (uia_mod != nullptr) FreeLibrary(uia_mod);
  }

  bool Initialize(DWORD connection_timeout_ms = 300,
                  DWORD transaction_timeout_ms = 350) {
    // Hardened replacement for legacy LoadLibraryW(L"uiautomationcore.dll")
    // and LoadLibraryW(L"ole32.dll"): restrict lookup strictly to System32.
    uia_mod = LoadLibraryExW(L"uiautomationcore.dll", nullptr,
                             LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (uia_mod == nullptr) return false;
    ole_mod =
        LoadLibraryExW(L"ole32.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (ole_mod == nullptr) return false;

    const auto co_init =
        reinterpret_cast<CoInitExFn>(GetProcAddress(ole_mod, "CoInitializeEx"));
    co_uninit = reinterpret_cast<CoUninitFn>(
        GetProcAddress(ole_mod, "CoUninitialize"));
    const auto co_create = reinterpret_cast<CoCreateFn>(
        GetProcAddress(ole_mod, "CoCreateInstance"));
    if (!co_init || !co_uninit || !co_create) return false;

    const HRESULT init_hr = co_init(nullptr, COINIT_MULTITHREADED);
    should_uninit = SUCCEEDED(init_hr);
    if (FAILED(init_hr) && init_hr != RPC_E_CHANGED_MODE) return false;

    HRESULT hr = co_create(kClsidCUIAutomation8, nullptr, CLSCTX_INPROC_SERVER,
                           kIidIUIAutomation,
                           reinterpret_cast<void**>(&automation.ptr));
    if (FAILED(hr) || automation.ptr == nullptr) {
      hr = co_create(kClsidCUIAutomation, nullptr, CLSCTX_INPROC_SERVER,
                     kIidIUIAutomation,
                     reinterpret_cast<void**>(&automation.ptr));
    }
    if (FAILED(hr) || automation.ptr == nullptr) return false;

    ScopedComPtr<IUIAutomation2> timed;
    if (SUCCEEDED(automation.ptr->QueryInterface(
            kIidIUIAutomation2, reinterpret_cast<void**>(&timed.ptr))) &&
        timed.ptr != nullptr) {
      timed.ptr->put_ConnectionTimeout(connection_timeout_ms);
      timed.ptr->put_TransactionTimeout(transaction_timeout_ms);
    }
    return true;
  }
};

enum class UiaFocusVerdict {
  unavailable = 0,
  no_focused_element = 1,
  confirmed_logon_edit = 2,
  wrong_process = 3,
  non_edit_clickable = 4,
  non_edit_container = 5,
};

bool IsClickableNonEditControlType(CONTROLTYPEID ctrl_type) {
  return ctrl_type == UIA_ButtonControlTypeId ||
         ctrl_type == UIA_HyperlinkControlTypeId ||
         ctrl_type == UIA_CheckBoxControlTypeId ||
         ctrl_type == UIA_MenuItemControlTypeId ||
         ctrl_type == UIA_ComboBoxControlTypeId ||
         ctrl_type == UIA_ListItemControlTypeId ||
         ctrl_type == UIA_TabItemControlTypeId ||
         ctrl_type == UIA_SplitButtonControlTypeId;
}

UiaFocusVerdict TryVerifyLogonFocusViaDynamicUia(DWORD session_id,
                                                 DWORD expected_logon_pid) {
  DynamicUiaSession uia;
  if (!uia.Initialize()) return UiaFocusVerdict::unavailable;

  ScopedComPtr<IUIAutomationElement> focused;
  if (FAILED(uia.automation.ptr->GetFocusedElement(&focused.ptr)) ||
      focused.ptr == nullptr) {
    return UiaFocusVerdict::no_focused_element;
  }

  int uia_pid = 0;
  if (FAILED(focused.ptr->get_CurrentProcessId(&uia_pid)) || uia_pid <= 0 ||
      !IsPidLogonUiInSession(static_cast<DWORD>(uia_pid), session_id,
                             expected_logon_pid)) {
    return UiaFocusVerdict::wrong_process;
  }

  BOOL is_enabled = TRUE;
  const HRESULT en_hr = focused.ptr->get_CurrentIsEnabled(&is_enabled);
  if (SUCCEEDED(en_hr) && is_enabled == FALSE) {
    return UiaFocusVerdict::non_edit_container;
  }
  BOOL is_offscreen = FALSE;
  const HRESULT off_hr = focused.ptr->get_CurrentIsOffscreen(&is_offscreen);
  if (SUCCEEDED(off_hr) && is_offscreen != FALSE) {
    return UiaFocusVerdict::non_edit_container;
  }

  CONTROLTYPEID ctrl_type = 0;
  BOOL is_password = FALSE;
  const HRESULT ct_hr = focused.ptr->get_CurrentControlType(&ctrl_type);
  const HRESULT pw_hr = focused.ptr->get_CurrentIsPassword(&is_password);
  if ((SUCCEEDED(pw_hr) && is_password != FALSE) ||
      (SUCCEEDED(ct_hr) && ctrl_type == UIA_EditControlTypeId)) {
    return UiaFocusVerdict::confirmed_logon_edit;
  }
  if (SUCCEEDED(ct_hr) && IsClickableNonEditControlType(ctrl_type)) {
    return UiaFocusVerdict::non_edit_clickable;
  }
  if (SUCCEEDED(ct_hr) || SUCCEEDED(pw_hr)) {
    return UiaFocusVerdict::non_edit_container;
  }
  return UiaFocusVerdict::unavailable;
}

// Traverses LogonUI top-level windows matching expected_logon_pid via dynamic
// UIA, picks the highest-scoring visible enabled password/PIN Edit control,
// and calls SetFocus() on it.
bool TryFocusLogonPinEditViaDynamicUia(DWORD session_id,
                                       DWORD expected_logon_pid) {
  if (expected_logon_pid == 0 || expected_logon_pid > 0x7FFFFFFFu) {
    return false;
  }
  DynamicUiaSession uia;
  if (!uia.Initialize()) return false;

  ScopedComPtr<IUIAutomationElement> root;
  if (FAILED(uia.automation.ptr->GetRootElement(&root.ptr)) ||
      root.ptr == nullptr) {
    return false;
  }

  ScopedComPtr<IUIAutomationCondition> pid_cond;
  if (FAILED(uia.automation.ptr->CreatePropertyCondition(
          UIA_ProcessIdPropertyId,
          MakeUiaInt32Variant(static_cast<LONG>(expected_logon_pid)),
          &pid_cond.ptr)) ||
      pid_cond.ptr == nullptr) {
    return false;
  }

  ScopedComPtr<IUIAutomationCondition> edit_cond;
  ScopedComPtr<IUIAutomationCondition> pw_cond;
  ScopedComPtr<IUIAutomationCondition> target_cond;
  const bool has_edit_cond =
      SUCCEEDED(uia.automation.ptr->CreatePropertyCondition(
          UIA_ControlTypePropertyId,
          MakeUiaInt32Variant(static_cast<LONG>(UIA_EditControlTypeId)),
          &edit_cond.ptr)) &&
      edit_cond.ptr != nullptr;
  const bool has_pw_cond =
      SUCCEEDED(uia.automation.ptr->CreatePropertyCondition(
          UIA_IsPasswordPropertyId, MakeUiaBoolVariant(true), &pw_cond.ptr)) &&
      pw_cond.ptr != nullptr;
  if (has_edit_cond && has_pw_cond) {
    if (FAILED(uia.automation.ptr->CreateOrCondition(
            edit_cond.ptr, pw_cond.ptr, &target_cond.ptr)) ||
        target_cond.ptr == nullptr) {
      target_cond.Reset(edit_cond.Detach());
    }
  } else if (has_pw_cond) {
    target_cond.Reset(pw_cond.Detach());
  } else if (has_edit_cond) {
    target_cond.Reset(edit_cond.Detach());
  } else {
    return false;
  }

  ScopedComPtr<IUIAutomationElement> best_candidate;
  int best_score = 0;

  auto evaluate_elements = [&](IUIAutomationElementArray* elements) {
    if (elements == nullptr) return;
    int count = 0;
    if (FAILED(elements->get_Length(&count)) || count <= 0) return;
    constexpr int kMaxInspectElements = 64;
    const int limit = count < kMaxInspectElements ? count : kMaxInspectElements;
    for (int i = 0; i < limit; ++i) {
      ScopedComPtr<IUIAutomationElement> elem;
      if (FAILED(elements->GetElement(i, &elem.ptr)) || elem.ptr == nullptr) {
        continue;
      }
      int elem_pid = 0;
      if (FAILED(elem.ptr->get_CurrentProcessId(&elem_pid)) || elem_pid <= 0) {
        continue;
      }
      crossdesk::pin_unlock_policy::UiaCandidateMetrics metrics;
      metrics.pid_matches = IsPidLogonUiInSession(
          static_cast<DWORD>(elem_pid), session_id, expected_logon_pid);
      if (!metrics.pid_matches) continue;

      CONTROLTYPEID ctrl_type = 0;
      BOOL is_password = FALSE;
      BOOL is_enabled = FALSE;
      BOOL is_offscreen = FALSE;
      BOOL is_focusable = FALSE;
      if (SUCCEEDED(elem.ptr->get_CurrentControlType(&ctrl_type))) {
        metrics.is_edit = (ctrl_type == UIA_EditControlTypeId);
      }
      if (SUCCEEDED(elem.ptr->get_CurrentIsPassword(&is_password))) {
        metrics.is_password = (is_password != FALSE);
      }
      if (SUCCEEDED(elem.ptr->get_CurrentIsEnabled(&is_enabled))) {
        metrics.is_enabled = (is_enabled != FALSE);
      }
      if (SUCCEEDED(elem.ptr->get_CurrentIsOffscreen(&is_offscreen))) {
        metrics.is_offscreen = (is_offscreen != FALSE);
      }
      if (SUCCEEDED(elem.ptr->get_CurrentIsKeyboardFocusable(&is_focusable))) {
        metrics.is_keyboard_focusable = (is_focusable != FALSE);
      }

      const int score =
          crossdesk::pin_unlock_policy::ScorePinEditCandidate(metrics);
      if (score > best_score) {
        best_score = score;
        best_candidate.Reset(elem.Detach());
      }
    }
  };

  // Prefer scoping search to LogonUI's top-level windows to avoid walking
  // unrelated processes on the desktop.
  bool scanned_top_level = false;
  ScopedComPtr<IUIAutomationElementArray> top_windows;
  if (SUCCEEDED(root.ptr->FindAll(TreeScope_Children, pid_cond.ptr,
                                  &top_windows.ptr)) &&
      top_windows.ptr != nullptr) {
    int win_count = 0;
    if (SUCCEEDED(top_windows.ptr->get_Length(&win_count)) && win_count > 0) {
      scanned_top_level = true;
      constexpr int kMaxTopWindows = 16;
      const int win_limit =
          win_count < kMaxTopWindows ? win_count : kMaxTopWindows;
      for (int w = 0; w < win_limit; ++w) {
        ScopedComPtr<IUIAutomationElement> win;
        if (FAILED(top_windows.ptr->GetElement(w, &win.ptr)) ||
            win.ptr == nullptr) {
          continue;
        }
        int win_pid = 0;
        if (FAILED(win.ptr->get_CurrentProcessId(&win_pid)) || win_pid <= 0 ||
            !IsPidLogonUiInSession(static_cast<DWORD>(win_pid), session_id,
                                   expected_logon_pid)) {
          continue;
        }
        ScopedComPtr<IUIAutomationElementArray> candidates;
        if (SUCCEEDED(win.ptr->FindAll(TreeScope_Descendants, target_cond.ptr,
                                       &candidates.ptr)) &&
            candidates.ptr != nullptr) {
          evaluate_elements(candidates.ptr);
        }
      }
    }
  }

  if (!scanned_top_level && best_candidate.ptr == nullptr) {
    ScopedComPtr<IUIAutomationCondition> combined_cond;
    if (SUCCEEDED(uia.automation.ptr->CreateAndCondition(
            pid_cond.ptr, target_cond.ptr, &combined_cond.ptr)) &&
        combined_cond.ptr != nullptr) {
      ScopedComPtr<IUIAutomationElementArray> candidates;
      if (SUCCEEDED(root.ptr->FindAll(TreeScope_Descendants, combined_cond.ptr,
                                      &candidates.ptr)) &&
          candidates.ptr != nullptr) {
        evaluate_elements(candidates.ptr);
      }
    }
  }

  if (best_candidate.ptr == nullptr) {
    return false;
  }
  return SUCCEEDED(best_candidate.ptr->SetFocus());
}

struct LogonFocusCheck {
  bool ok = false;
  bool non_edit_control = false;
  bool uia_checked = false;
  DWORD focus_tid = 0;
  crossdesk::pin_unlock_policy::FocusCheckState state =
      crossdesk::pin_unlock_policy::FocusCheckState::none;
};

LogonFocusCheck VerifyLogonUiFocus(DWORD session_id, DWORD expected_logon_pid) {
  using crossdesk::pin_unlock_policy::FocusCheckState;
  LogonFocusCheck check;
  GUITHREADINFO gui{};
  gui.cbSize = sizeof(gui);
  HWND focus_hwnd = nullptr;
  if (GetGUIThreadInfo(0, &gui)) {
    focus_hwnd = gui.hwndFocus != nullptr ? gui.hwndFocus : gui.hwndActive;
  }
  if (focus_hwnd == nullptr) {
    focus_hwnd = GetForegroundWindow();
  }
  if (focus_hwnd == nullptr) {
    return check;
  }
  DWORD focus_pid = 0;
  const DWORD focus_tid = GetWindowThreadProcessId(focus_hwnd, &focus_pid);
  if (!IsPidLogonUiInSession(focus_pid, session_id, expected_logon_pid)) {
    check.state = FocusCheckState::wrong_process;
    return check;
  }
  check.focus_tid = focus_tid;

  const UiaFocusVerdict uia =
      TryVerifyLogonFocusViaDynamicUia(session_id, expected_logon_pid);
  switch (uia) {
    case UiaFocusVerdict::confirmed_logon_edit:
      check.uia_checked = true;
      check.ok = true;
      check.state = FocusCheckState::confirmed_logon_edit;
      break;
    case UiaFocusVerdict::non_edit_clickable:
      check.uia_checked = true;
      check.non_edit_control = true;
      check.state = FocusCheckState::non_edit_clickable;
      break;
    case UiaFocusVerdict::non_edit_container:
      check.uia_checked = true;
      check.non_edit_control = true;
      check.state = FocusCheckState::non_edit_container;
      break;
    case UiaFocusVerdict::wrong_process:
      check.uia_checked = true;
      check.state = FocusCheckState::wrong_process;
      break;
    case UiaFocusVerdict::no_focused_element:
      check.uia_checked = true;
      check.state = FocusCheckState::none;
      break;
    case UiaFocusVerdict::unavailable:
      check.uia_checked = false;
      check.state = FocusCheckState::none;
      break;
  }
  return check;
}

bool IsWinlogonInputDesktopActive(const ScopedInteractiveDesktop& desktop) {
  return _wcsicmp(desktop.name().c_str(), L"Winlogon") == 0 &&
         desktop.IsReceivingInput() && desktop.IsInputDesktop();
}

crossdesk::pin_unlock_policy::LockDesktopKind ClassifyBoundDesktop(
    const std::optional<ScopedInteractiveDesktop>& desktop) {
  if (!desktop.has_value()) {
    return crossdesk::pin_unlock_policy::LockDesktopKind::other;
  }
  const bool active = desktop->IsReceivingInput() && desktop->IsInputDesktop();
  return crossdesk::pin_unlock_policy::ClassifyLockDesktop(
      active, WideToUtf8(desktop->name()));
}

bool RebindCurrentInputDesktop(
    std::optional<ScopedInteractiveDesktop>& desktop) {
  desktop.reset();
  desktop.emplace();
  if (!desktop->Bind(L"Winlogon")) {
    desktop.reset();
    return false;
  }
  return true;
}

std::string ExecuteSecurePinUnlock(DWORD session_id, DWORD expected_logon_pid,
                                   ScopedZeroPinString& pin) {
  using namespace crossdesk::pin_unlock_policy;
  const auto fail = [](const char* error, bool injected,
                       DWORD code = ERROR_SUCCESS) {
    Json reply;
    reply["ok"] = false;
    reply["error"] = error;
    reply["injected"] = injected;
    if (code != ERROR_SUCCESS) reply["code"] = code;
    return reply.dump();
  };

  if (!crossdesk::windows_unlock::IsValidPinInput(pin.value)) {
    pin.Zero();
    return fail("invalid_pin_input", false, ERROR_INVALID_PARAMETER);
  }

  bool session_locked = false;
  if (!QuerySessionLockState(session_id, &session_locked)) {
    pin.Zero();
    return fail("session_lock_state_unavailable", false);
  }
  if (!session_locked) {
    pin.Zero();
    return fail("session_already_unlocked", false);
  }

  const DWORD logon_pid = FindLogonUiPidInSession(session_id);
  if (logon_pid == 0) {
    pin.Zero();
    return fail("logon_ui_not_running", false);
  }
  if (expected_logon_pid != 0 && logon_pid != expected_logon_pid) {
    pin.Zero();
    return fail("logon_ui_pid_mismatch", false);
  }

  // Explicitly wake any sleeping display before attempting lock-curtain dismissal.
  SetThreadExecutionState(ES_DISPLAY_REQUIRED | ES_SYSTEM_REQUIRED);

  std::optional<ScopedInteractiveDesktop> desktop;
  WakeLoopState wake_state;
  LogonFocusCheck focus;
  const ULONGLONG wake_started_tick = GetTickCount64();

  for (;;) {
    bool queried_locked = true;
    const bool lock_state_known =
        QuerySessionLockState(session_id, &queried_locked);
    const bool currently_locked = lock_state_known ? queried_locked : true;
    if (lock_state_known && !currently_locked) {
      pin.Zero();
      return fail("session_already_unlocked", false);
    }

    const DWORD current_logon_pid = FindLogonUiPidInSession(session_id);
    const bool logon_matches =
        current_logon_pid != 0 &&
        (expected_logon_pid == 0 || current_logon_pid == expected_logon_pid) &&
        current_logon_pid == logon_pid;
    if (!logon_matches) {
      pin.Zero();
      return fail(current_logon_pid == 0 ? "logon_ui_not_running"
                                         : "logon_ui_pid_mismatch",
                  false);
    }

    // Rebind whenever not already attached to the active Winlogon desktop so a
    // Default -> Winlogon transition is observed via fresh OpenInputDesktop().
    if (!desktop.has_value() || !IsWinlogonInputDesktopActive(*desktop)) {
      RebindCurrentInputDesktop(desktop);
    }

    const LockDesktopKind desktop_kind = ClassifyBoundDesktop(desktop);
    if (desktop_kind == LockDesktopKind::winlogon_desktop) {
      focus = VerifyLogonUiFocus(session_id, logon_pid);
    } else {
      focus = {};
    }

    const ULONGLONG now_tick = GetTickCount64();
    const uint64_t elapsed_ms =
        now_tick >= wake_started_tick ? (now_tick - wake_started_tick) : 0;

    WakeObservation obs;
    obs.elapsed_ms = elapsed_ms;
    obs.session_locked = currently_locked;
    obs.logon_ui_matches = logon_matches;
    obs.desktop = desktop_kind;
    obs.focus = focus.state;

    const WakeAction action = DecideNextWakeStep(obs, wake_state);
    if (action == WakeAction::ready_to_inject) {
      if (elapsed_ms > 0 || wake_state.primary_space_sent ||
          wake_state.uia_focus_attempts > 0) {
        LOG_INFO(
            "PIN unlock focus confirmed on Winlogon: elapsed_ms={}, "
            "space_wake={}, escape_wake={}, click_wake={}, uia_attempts={}",
            elapsed_ms, wake_state.primary_space_sent,
            wake_state.second_escape_space_sent,
            wake_state.third_top_click_sent, wake_state.uia_focus_attempts);
      }
      break;
    }
    if (action == WakeAction::abort_already_unlocked) {
      pin.Zero();
      return fail("session_already_unlocked", false);
    }
    if (action == WakeAction::abort_logon_ui_lost) {
      pin.Zero();
      return fail("logon_ui_pid_mismatch", false);
    }
    if (action == WakeAction::abort_timeout_desktop_not_winlogon) {
      LOG_WARN(
          "PIN unlock aborted before injection: desktop_not_winlogon after "
          "{}ms (desktop='{}', space_wake={}, escape_wake={}, click_wake={})",
          elapsed_ms,
          desktop.has_value() ? WideToUtf8(desktop->name()) : std::string(),
          wake_state.primary_space_sent, wake_state.second_escape_space_sent,
          wake_state.third_top_click_sent);
      pin.Zero();
      return fail("desktop_not_winlogon", false);
    }
    if (action == WakeAction::abort_timeout_focus_not_edit) {
      LOG_WARN(
          "PIN unlock aborted before injection: logon_ui_focus_not_edit after "
          "{}ms (uia_attempts={})",
          elapsed_ms, wake_state.uia_focus_attempts);
      pin.Zero();
      return fail("logon_ui_focus_not_edit", false);
    }
    if (action == WakeAction::abort_timeout_focus_not_logon_ui) {
      LOG_WARN(
          "PIN unlock aborted before injection: focus_not_logon_ui after "
          "{}ms (uia_attempts={})",
          elapsed_ms, wake_state.uia_focus_attempts);
      pin.Zero();
      return fail("focus_not_logon_ui", false);
    }

    if (action == WakeAction::send_space_on_default) {
      wake_state.primary_space_sent = true;
      LOG_INFO("PIN unlock waking lock curtain on Default via VK_SPACE");
      if (!SendVkTap(VK_SPACE)) {
        LOG_WARN("PIN unlock primary VK_SPACE wake failed, error={}",
                 GetLastError());
      }
      Sleep(static_cast<DWORD>(kLockCurtainPollStepMs));
      continue;
    }

    if (action == WakeAction::send_escape_then_space_on_default) {
      wake_state.second_escape_space_sent = true;
      LOG_INFO(
          "PIN unlock secondary lock curtain wake on Default via "
          "VK_ESCAPE + VK_SPACE (elapsed_ms={})",
          elapsed_ms);
      SendVkTap(VK_ESCAPE);
      Sleep(static_cast<DWORD>(kLockCurtainSecondWakeEscapeDelayMs));
      bool post_esc_locked = true;
      if (QuerySessionLockState(session_id, &post_esc_locked) &&
          !post_esc_locked) {
        pin.Zero();
        return fail("session_already_unlocked", false);
      }
      if (ClassifyBoundDesktop(desktop) == LockDesktopKind::default_desktop) {
        SendVkTap(VK_SPACE);
      }
      Sleep(static_cast<DWORD>(kLockCurtainPollStepMs));
      continue;
    }

    if (action == WakeAction::click_safe_top_center_on_default) {
      wake_state.third_top_click_sent = true;
      LOG_INFO(
          "PIN unlock fallback lock curtain wake on Default via safe "
          "top-center click (elapsed_ms={})",
          elapsed_ms);
      if (!SendSafeLockCurtainTopCenterClick()) {
        LOG_WARN("PIN unlock safe top-center click failed, error={}",
                 GetLastError());
      }
      Sleep(static_cast<DWORD>(kLockCurtainPollStepMs));
      continue;
    }

    if (action == WakeAction::attempt_uia_focus_on_winlogon) {
      wake_state.has_attempted_uia_focus = true;
      ++wake_state.uia_focus_attempts;
      wake_state.last_uia_focus_attempt_ms = elapsed_ms;
      const bool focused_edit =
          TryFocusLogonPinEditViaDynamicUia(session_id, logon_pid);
      LOG_INFO(
          "PIN unlock dynamic UIA SetFocus attempt #{} on Winlogon: "
          "targeted={} (elapsed_ms={})",
          wake_state.uia_focus_attempts, focused_edit, elapsed_ms);
      Sleep(static_cast<DWORD>(focused_edit ? kUiaSetFocusSettleMs
                                            : kLockCurtainPollStepMs));
      continue;
    }

    if (action == WakeAction::send_space_on_winlogon_curtain) {
      wake_state.winlogon_space_sent = true;
      LOG_INFO(
          "PIN unlock waking Winlogon curtain via VK_SPACE (elapsed_ms={})",
          elapsed_ms);
      SendVkTap(VK_SPACE);
      Sleep(static_cast<DWORD>(kLockCurtainPollStepMs));
      continue;
    }

    Sleep(static_cast<DWORD>(kLockCurtainPollStepMs));
  }

  // Final strict safety gate before converting/typing the PIN: must still be
  // on active Winlogon desktop with confirmed LogonUI edit focus.
  if (!desktop.has_value() || !IsWinlogonInputDesktopActive(*desktop)) {
    pin.Zero();
    return fail("desktop_not_winlogon", false);
  }
  if (!focus.ok || focus.state != FocusCheckState::confirmed_logon_edit) {
    pin.Zero();
    return fail(focus.non_edit_control ? "logon_ui_focus_not_edit"
                                       : "focus_not_logon_ui",
                false);
  }

  // Convert UTF-8 PIN to UTF-16 and immediately zero the UTF-8 copy.
  const int wide_len = MultiByteToWideChar(
      CP_UTF8, MB_ERR_INVALID_CHARS, pin.value.data(),
      static_cast<int>(pin.value.size()), nullptr, 0);
  if (wide_len <= 0) {
    pin.Zero();
    return fail("invalid_pin_input", false, ERROR_INVALID_PARAMETER);
  }
  ScopedZeroPinWString wide_pin;
  wide_pin.value.resize(static_cast<size_t>(wide_len));
  const int converted = MultiByteToWideChar(
      CP_UTF8, MB_ERR_INVALID_CHARS, pin.value.data(),
      static_cast<int>(pin.value.size()), wide_pin.value.data(), wide_len);
  pin.Zero();
  if (converted != wide_len) {
    wide_pin.Zero();
    return fail("invalid_pin_input", false, ERROR_INVALID_PARAMETER);
  }

  if (!desktop.has_value() || !IsWinlogonInputDesktopActive(*desktop)) {
    wide_pin.Zero();
    return fail("desktop_not_winlogon", false);
  }
  if (QuerySessionLockState(session_id, &session_locked) && !session_locked) {
    wide_pin.Zero();
    return fail("session_already_unlocked", false);
  }

  // Clear any residual text in the PIN box without touching the clipboard.
  if (!SendCtrlA()) {
    const DWORD err = GetLastError();
    wide_pin.Zero();
    return fail("send_input_failed", false, err);
  }
  Sleep(20);
  if (!SendVkTap(VK_BACK)) {
    const DWORD err = GetLastError();
    wide_pin.Zero();
    return fail("send_input_failed", true, err);
  }
  Sleep(30);

  // Inject each PIN character via SendInput (digits via standard VK when
  // layout-direct, complex/non-digit characters via KEYEVENTF_UNICODE).
  const HKL hkl = focus.focus_tid ? GetKeyboardLayout(focus.focus_tid) : nullptr;
  for (wchar_t ch : wide_pin.value) {
    if (!IsWinlogonInputDesktopActive(*desktop)) {
      wide_pin.Zero();
      return fail("desktop_changed_during_pin_input", true);
    }
    INPUT pair[2]{};
    pair[0].type = INPUT_KEYBOARD;
    pair[0].ki.dwExtraInfo =
        static_cast<ULONG_PTR>(crossdesk::kInjectedKeyboardInputMarker);

    bool use_vk = false;
    if (ch >= L'0' && ch <= L'9') {
      const SHORT vk_scan = hkl ? VkKeyScanExW(ch, hkl) : VkKeyScanW(ch);
      if (vk_scan != -1 && HIBYTE(vk_scan) == 0) {
        const WORD vk = static_cast<WORD>(LOBYTE(vk_scan));
        pair[0].ki.wVk = vk;
        pair[0].ki.wScan = static_cast<WORD>(
            hkl ? MapVirtualKeyExW(vk, MAPVK_VK_TO_VSC, hkl)
                : MapVirtualKeyW(vk, MAPVK_VK_TO_VSC));
        use_vk = true;
      }
    }
    if (!use_vk) {
      pair[0].ki.wVk = 0;
      pair[0].ki.wScan = static_cast<WORD>(ch);
      pair[0].ki.dwFlags = KEYEVENTF_UNICODE;
    }
    pair[1] = pair[0];
    pair[1].ki.dwFlags |= KEYEVENTF_KEYUP;

    SetLastError(ERROR_SUCCESS);
    const UINT sent = SendInput(2, pair, sizeof(INPUT));
    const DWORD send_err = sent == 2 ? ERROR_SUCCESS : GetLastError();
    SecureZeroMemory(pair, sizeof(pair));
    if (sent != 2) {
      wide_pin.Zero();
      return fail("send_input_failed", true, send_err);
    }
    Sleep(15);
  }
  wide_pin.Zero();

  // Windows Hello numeric PINs auto-submit when the expected length is reached.
  // Wait ~700ms (35 x 20ms) and return early as soon as the console unlocks.
  for (int tick = 0; tick < kPinAutoSubmitPollTicks; ++tick) {
    Sleep(static_cast<DWORD>(kPinAutoSubmitPollStepMs));
    if (QuerySessionLockState(session_id, &session_locked) && !session_locked) {
      Json reply;
      reply["ok"] = true;
      reply["injected"] = "pin_unlock";
      reply["unlocked"] = true;
      reply["auto_submitted"] = true;
      reply["uia_checked"] = focus.uia_checked;
      return reply.dump();
    }
  }

  // Still locked after 700ms (e.g. complex/alphanumeric PIN): send one Enter.
  if (IsWinlogonInputDesktopActive(*desktop) &&
      QuerySessionLockState(session_id, &session_locked) && session_locked) {
    SendVkTap(VK_RETURN);
  }

  Json reply;
  reply["ok"] = true;
  reply["injected"] = "pin_unlock";
  reply["unlocked"] = false;
  reply["auto_submitted"] = false;
  reply["uia_checked"] = focus.uia_checked;
  return reply.dump();
}

void ParseInteractionTail(const std::string& tail,
                          std::string* interactive_stage_out,
                          std::string* interactive_desktop_out) {
  if (interactive_stage_out != nullptr) {
    interactive_stage_out->clear();
  }
  if (interactive_desktop_out != nullptr) {
    interactive_desktop_out->clear();
  }
  if (tail.empty()) {
    return;
  }

  const size_t separator = tail.find(':');
  if (interactive_stage_out != nullptr) {
    *interactive_stage_out = separator == std::string::npos
                                 ? tail
                                 : tail.substr(0, separator);
  }
  if (separator != std::string::npos && interactive_desktop_out != nullptr) {
    *interactive_desktop_out = tail.substr(separator + 1);
  }
}

bool ParseSecureInputKeyboardCommand(const std::string& command,
                                     int* key_code_out, bool* is_down_out,
                                     uint32_t* scan_code_out,
                                     bool* extended_out,
                                     std::string* interactive_stage_out =
                                         nullptr,
                                     std::string* interactive_desktop_out =
                                         nullptr) {
  if (key_code_out == nullptr || is_down_out == nullptr ||
      scan_code_out == nullptr || extended_out == nullptr) {
    return false;
  }

  *scan_code_out = 0;
  *extended_out = false;
  if (interactive_stage_out != nullptr) {
    interactive_stage_out->clear();
  }
  if (interactive_desktop_out != nullptr) {
    interactive_desktop_out->clear();
  }

  if (command.rfind(crossdesk::kCrossDeskSecureInputKeyboardCommandPrefix, 0) !=
      0) {
    return false;
  }

  const size_t key_begin =
      std::strlen(crossdesk::kCrossDeskSecureInputKeyboardCommandPrefix);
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

  const size_t stage_separator = command.find(':', extended_separator + 1);
  const std::string extended_str =
      stage_separator == std::string::npos
          ? command.substr(extended_separator + 1)
          : command.substr(extended_separator + 1,
                           stage_separator - extended_separator - 1);
  if (stage_separator != std::string::npos &&
      (interactive_stage_out != nullptr || interactive_desktop_out != nullptr)) {
    ParseInteractionTail(command.substr(stage_separator + 1),
                         interactive_stage_out, interactive_desktop_out);
  }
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

bool ParseSecureInputMouseCommand(const std::string& command,
                                  SecureMouseRequest* request_out) {
  if (request_out == nullptr) {
    return false;
  }

  request_out->relative = command.rfind(crossdesk::kCrossDeskRelativeMouseCommandPrefix, 0) == 0;
  if (!request_out->relative && command.rfind(crossdesk::kCrossDeskSecureInputMouseCommandPrefix, 0) != 0) {
    return false;
  }
  request_out->interactive_stage.clear();
  request_out->interactive_desktop.clear();

  const size_t x_begin = request_out->relative
      ? sizeof(crossdesk::kCrossDeskRelativeMouseCommandPrefix) - 1
      : sizeof(crossdesk::kCrossDeskSecureInputMouseCommandPrefix) - 1;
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
    const size_t flag_begin = separator + 1;
    const size_t stage_separator = command.find(':', flag_begin);
    request_out->flag = std::stoi(
        stage_separator == std::string::npos
            ? command.substr(flag_begin)
            : command.substr(flag_begin, stage_separator - flag_begin));
    if (stage_separator != std::string::npos) {
      ParseInteractionTail(command.substr(stage_separator + 1),
                           &request_out->interactive_stage,
                           &request_out->interactive_desktop);
    }
  } catch (...) {
    return false;
  }

  return true;
}

bool ParseSecureInputCaptureCommand(const std::string& command,
                                    SecureCaptureRequest* request_out) {
  if (request_out == nullptr) {
    return false;
  }

  if (command.rfind(crossdesk::kCrossDeskSecureInputCaptureCommandPrefix, 0) !=
      0) {
    return false;
  }
  request_out->interactive_stage.clear();
  request_out->interactive_desktop.clear();

  const size_t values_begin =
      std::strlen(crossdesk::kCrossDeskSecureInputCaptureCommandPrefix);
  int parsed_values[5] = {0};
  size_t token_begin = values_begin;
  size_t separator = std::string::npos;
  for (int index = 0; index < 5; ++index) {
    separator = command.find(':', token_begin);
    const size_t token_end =
        separator == std::string::npos ? command.size() : separator;
    if (token_end == std::string::npos || token_end <= token_begin) {
      return false;
    }

    try {
      parsed_values[index] =
          std::stoi(command.substr(token_begin, token_end - token_begin));
    } catch (...) {
      return false;
    }

    token_begin = token_end + 1;
  }

  request_out->left = parsed_values[0];
  request_out->top = parsed_values[1];
  request_out->width = parsed_values[2] & ~1;
  request_out->height = parsed_values[3] & ~1;
  request_out->show_cursor = parsed_values[4] != 0;
  if (separator != std::string::npos) {
    ParseInteractionTail(command.substr(token_begin),
                         &request_out->interactive_stage,
                         &request_out->interactive_desktop);
  }
  constexpr int kMaxSecureCaptureDimension = 16384;
  return request_out->width > 0 && request_out->height > 0 &&
         request_out->width <= kMaxSecureCaptureDimension &&
         request_out->height <= kMaxSecureCaptureDimension;
}

bool ParseSecureInputCaptureStartCommand(const std::string& command,
                                         SecureCaptureRequest* request_out) {
  if (request_out == nullptr) {
    return false;
  }

  if (command.rfind(
          crossdesk::kCrossDeskSecureInputCaptureStartCommandPrefix, 0) != 0) {
    return false;
  }
  request_out->interactive_stage.clear();
  request_out->interactive_desktop.clear();

  const size_t values_begin = std::strlen(
      crossdesk::kCrossDeskSecureInputCaptureStartCommandPrefix);
  int parsed_values[6] = {0};
  size_t token_begin = values_begin;
  size_t separator = std::string::npos;
  for (int index = 0; index < 6; ++index) {
    separator = command.find(':', token_begin);
    const size_t token_end =
        separator == std::string::npos ? command.size() : separator;
    if (token_end == std::string::npos || token_end <= token_begin) {
      return false;
    }

    try {
      parsed_values[index] =
          std::stoi(command.substr(token_begin, token_end - token_begin));
    } catch (...) {
      return false;
    }

    token_begin = token_end + 1;
  }

  request_out->left = parsed_values[0];
  request_out->top = parsed_values[1];
  request_out->width = parsed_values[2] & ~1;
  request_out->height = parsed_values[3] & ~1;
  request_out->show_cursor = parsed_values[4] != 0;
  request_out->fps = parsed_values[5] > 0 ? parsed_values[5] : 30;
  if (separator != std::string::npos) {
    ParseInteractionTail(command.substr(token_begin),
                         &request_out->interactive_stage,
                         &request_out->interactive_desktop);
  }
  constexpr int kMaxSecureCaptureDimension = 16384;
  return request_out->width > 0 && request_out->height > 0 &&
         request_out->width <= kMaxSecureCaptureDimension &&
         request_out->height <= kMaxSecureCaptureDimension;
}

INPUT BuildAbsoluteMouseMoveInput(int x, int y) {
  INPUT input = {0};
  input.type = INPUT_MOUSE;
  input.mi.dwExtraInfo = crossdesk::kInjectedMouseInputMarker;

  const int virtual_left = GetSystemMetrics(SM_XVIRTUALSCREEN);
  const int virtual_top = GetSystemMetrics(SM_YVIRTUALSCREEN);
  const int virtual_width = GetSystemMetrics(SM_CXVIRTUALSCREEN);
  const int virtual_height = GetSystemMetrics(SM_CYVIRTUALSCREEN);

  input.mi.dx =
      crossdesk::NormalizeAbsoluteMouseCoordinate(x, virtual_left, virtual_width);
  input.mi.dy =
      crossdesk::NormalizeAbsoluteMouseCoordinate(y, virtual_top, virtual_height);
  input.mi.dwFlags =
      MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK;
  return input;
}

std::vector<INPUT> BuildMouseInputs(const SecureMouseRequest& request) {
  crossdesk::ScopedWindowsPhysicalCoordinates physical_coordinates;
  std::vector<INPUT> inputs;
  if (!request.relative)
    inputs.push_back(BuildAbsoluteMouseMoveInput(request.x, request.y));

  INPUT action_input = {0};
  action_input.type = INPUT_MOUSE;
  action_input.mi.dwExtraInfo = crossdesk::kInjectedMouseInputMarker;
  switch (request.flag) {
    case 0:
      if (request.relative) {
        if (request.x == 0 && request.y == 0) {
          break;
        }
        POINT linear_target{};
        if (crossdesk::TryResolveLinearRelativeMouseTarget(
                request.x, request.y, linear_target)) {
          inputs.push_back(BuildAbsoluteMouseMoveInput(
              static_cast<int>(linear_target.x),
              static_cast<int>(linear_target.y)));
        } else {
          action_input.mi.dx = request.x;
          action_input.mi.dy = request.y;
          action_input.mi.dwFlags = MOUSEEVENTF_MOVE;
        }
      }
      break;
    case 1:
      action_input.mi.dwFlags = MOUSEEVENTF_LEFTDOWN;
      break;
    case 2:
      action_input.mi.dwFlags = MOUSEEVENTF_LEFTUP;
      break;
    case 3:
      action_input.mi.dwFlags = MOUSEEVENTF_RIGHTDOWN;
      break;
    case 4:
      action_input.mi.dwFlags = MOUSEEVENTF_RIGHTUP;
      break;
    case 5:
      action_input.mi.dwFlags = MOUSEEVENTF_MIDDLEDOWN;
      break;
    case 6:
      action_input.mi.dwFlags = MOUSEEVENTF_MIDDLEUP;
      break;
    case 7:
      action_input.mi.dwFlags = MOUSEEVENTF_WHEEL;
      action_input.mi.mouseData = static_cast<DWORD>(request.wheel) * WHEEL_DELTA;
      break;
    case 8:
      action_input.mi.dwFlags = MOUSEEVENTF_HWHEEL;
      action_input.mi.mouseData = static_cast<DWORD>(request.wheel) * WHEEL_DELTA;
      break;
    case crossdesk::kServiceBackDown:
    case crossdesk::kServiceBackUp:
    case crossdesk::kServiceForwardDown:
    case crossdesk::kServiceForwardUp: {
      const bool down = request.flag == crossdesk::kServiceBackDown ||
                        request.flag == crossdesk::kServiceForwardDown;
      const bool back = request.flag == crossdesk::kServiceBackDown ||
                        request.flag == crossdesk::kServiceBackUp;
      action_input.mi.dwFlags = down ? MOUSEEVENTF_XDOWN : MOUSEEVENTF_XUP;
      action_input.mi.mouseData = back ? XBUTTON1 : XBUTTON2;
      break;
    }
    case crossdesk::kServicePreciseWheelVertical:
    case crossdesk::kServicePreciseWheelHorizontal:
      action_input.mi.dwFlags = request.flag == crossdesk::kServicePreciseWheelVertical
                                    ? MOUSEEVENTF_WHEEL : MOUSEEVENTF_HWHEEL;
      action_input.mi.mouseData = static_cast<DWORD>(request.wheel);
      break;
    default:
      return {};
  }

  if (action_input.mi.dwFlags != 0) {
    inputs.push_back(action_input);
  }
  return inputs;
}

InputInjectionResult InjectMouseInput(const SecureMouseRequest& request) {
  ScopedInteractiveDesktop desktop;
  DesktopSwitchDetails desktop_switch;
  if (!EnsureThreadInteractiveDesktopForStage(request.interactive_stage,
                                              request.interactive_desktop,
                                              &desktop,
                                              &desktop_switch)) {
    const DWORD error = GetLastError();
    return BuildInputFailure("switch_interactive_desktop_failed",
                             error != ERROR_SUCCESS ? error : ERROR_GEN_FAILURE,
                             desktop_switch);
  }
  if (request.relative && request.flag == 0 && request.x == 0 &&
      request.y == 0) {
    return BuildInputSuccess(std::move(desktop_switch));
  }
  auto inputs = BuildMouseInputs(request);
  if (inputs.empty()) {
    return BuildInputFailure("invalid_mouse_flag", ERROR_INVALID_PARAMETER, desktop_switch);
  }
  SetLastError(ERROR_SUCCESS);
  UINT sent =
      SendInput(static_cast<UINT>(inputs.size()), inputs.data(), sizeof(INPUT));
  if (sent != inputs.size()) {
    const DWORD error = GetLastError();
    return BuildInputFailure("send_input_failed",
                             error != ERROR_SUCCESS ? error : ERROR_GEN_FAILURE,
                             desktop_switch);
  }

  return BuildInputSuccess(std::move(desktop_switch));
}

std::vector<uint8_t> BuildTextResponseBytes(const std::string& response) {
  return std::vector<uint8_t>(response.begin(), response.end());
}

// Own the desktop before its capture objects, and release those objects before
// restoring the original desktop. Shared and pipe capture use the same order.
struct SecureDesktopCaptureResources {
  explicit SecureDesktopCaptureResources(const std::atomic<int>* frame_rate = nullptr)
      : live_frame_rate(frame_rate) {}
  const std::atomic<int>* const live_frame_rate;
  ScopedInteractiveDesktop desktop;
  HDC screen_dc = nullptr;
  HDC mem_dc = nullptr;
  HBITMAP dib = nullptr;
  HGDIOBJ old_bitmap = nullptr;
  void* bits = nullptr;
  const char* error = nullptr;
  DWORD error_code = ERROR_SUCCESS;
  crossdesk::SecureDesktopCursorSnapshot cursor_snapshot{};
  std::unique_ptr<crossdesk::SecureDesktopDxgiCapture> dxgi;
  std::unique_ptr<crossdesk::SecureDesktopWgcCapture> wgc;
  ULONGLONG next_gpu_attempt = 0, dxgi_started = 0, wgc_started = 0;
  bool wgc_attempted = false;
  bool using_dxgi = false;
  bool using_wgc = false;
  bool frame_pending = false;
  const uint8_t* frame_bits = nullptr;
  int frame_stride = 0;
  const std::vector<uint8_t>* frame_nv12 = nullptr;
  crossdesk::SecureDesktopNv12Cache nv12;

  ~SecureDesktopCaptureResources() {
    if (old_bitmap != nullptr && old_bitmap != HGDI_ERROR) {
      SelectObject(mem_dc, old_bitmap);
    }
    if (dib != nullptr) DeleteObject(dib);
    if (mem_dc != nullptr) DeleteDC(mem_dc);
    if (screen_dc != nullptr) ReleaseDC(nullptr, screen_dc);
  }

  bool Fail(const char* reason) {
    error = reason;
    error_code = GetLastError();
    if (error_code == ERROR_SUCCESS) error_code = ERROR_GEN_FAILURE;
    return false;
  }

  bool Initialize(const SecureCaptureRequest& request) {
    const auto fallback = DesktopNameForInteractiveStage(
        request.interactive_stage, request.interactive_desktop);
    if (!desktop.Bind(fallback.empty() ? L"Winlogon" : fallback)) {
      return Fail("switch_interactive_desktop_failed");
    }
    if (!desktop.IsReceivingInput()) {
      SetLastError(ERROR_REQUIRES_INTERACTIVE_WINDOWSTATION);
      return Fail("inactive_capture_desktop");
    }
    return true;
  }

  bool InitializeGdi(const SecureCaptureRequest& request) {
    if (bits) return true;
    screen_dc = GetDC(nullptr);
    if (screen_dc == nullptr) return Fail("get_dc_failed");
    mem_dc = CreateCompatibleDC(screen_dc);
    if (mem_dc == nullptr) return Fail("create_dc_failed");
    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = request.width;
    bmi.bmiHeader.biHeight = -request.height;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;
    dib = CreateDIBSection(mem_dc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (dib == nullptr || bits == nullptr) return Fail("create_dib_failed");
    old_bitmap = SelectObject(mem_dc, dib);
    if (old_bitmap == nullptr || old_bitmap == HGDI_ERROR) {
      return Fail("select_bitmap_failed");
    }
    return true;
  }

  bool Capture(const SecureCaptureRequest& request, bool wait_for_first_frame = false) {
    frame_pending = false;
    const ULONGLONG now = GetTickCount64();
    const bool retry_gpu = now >= next_gpu_attempt;
    if (retry_gpu) {
      next_gpu_attempt = now + 5000;
      wgc_attempted = false;
    }
    using_dxgi = using_wgc = false;
    frame_nv12 = nullptr;
    frame_bits = nullptr;
    for (const auto backend : crossdesk::WindowsCaptureBackendOrder()) {
      if (backend == crossdesk::ScreenCaptureMethod::Dxgi) {
        if (!dxgi && retry_gpu) {
          auto candidate = std::make_unique<crossdesk::SecureDesktopDxgiCapture>();
          const HRESULT result = candidate->Initialize(request.left, request.top,
                                                        request.width, request.height);
          if (SUCCEEDED(result)) {
            dxgi = std::move(candidate);
            dxgi_started = GetTickCount64();
          } else LOG_INFO("Secure capture: DXGI unavailable, trying WGC, hr=0x{:08X}",
                          static_cast<uint32_t>(result));
        }
        if (!dxgi) continue;
        const HRESULT result = dxgi->Capture();
        if (result == S_OK) {
          using_dxgi = true;
          wgc.reset();
          wgc_attempted = false;
          frame_bits = dxgi->pixels();
          frame_stride = dxgi->stride();
          break;
        }
        if (result == S_FALSE && GetTickCount64() - dxgi_started < 250) {
          // Keep an already usable fallback while the preferred GPU warms up.
          if (wait_for_first_frame && !wgc && !bits) {
            frame_pending = true;
            return false;
          }
        } else {
          LOG_INFO("Secure capture: DXGI lost, trying WGC, hr=0x{:08X}", static_cast<uint32_t>(result));
          dxgi.reset();
          next_gpu_attempt = now + 5000;
        }
      } else if (backend == crossdesk::ScreenCaptureMethod::Wgc) {
        if (!wgc && !wgc_attempted) {
          wgc_attempted = true;
          auto candidate = std::make_unique<crossdesk::SecureDesktopWgcCapture>(live_frame_rate);
          const int result = candidate->Initialize(request.left, request.top, request.width,
                  request.height, request.fps, request.show_cursor);
          if (result == 0) {
            wgc = std::move(candidate);
            wgc_started = GetTickCount64();
            LOG_INFO("Secure capture: WGC started");
          } else LOG_INFO("Secure capture: WGC unavailable, trying GDI, ret={}", result);
        }
        if (!wgc) continue;
        const HRESULT result = wgc->Capture();
        if (result == S_OK) {
          using_wgc = true;
          frame_nv12 = &wgc->pixels();
          break;
        }
        if (result == S_FALSE && GetTickCount64() - wgc_started < 250) {
          if (wait_for_first_frame && !bits) {
            frame_pending = true;
            return false;
          }
        } else {
          LOG_INFO("Secure capture: WGC lost, trying GDI, hr=0x{:08X}", static_cast<uint32_t>(result));
          wgc.reset();
          next_gpu_attempt = now + 5000;
        }
      } else {
        if (!InitializeGdi(request)) return false;
        if (!BitBlt(mem_dc, 0, 0, request.width, request.height, screen_dc,
                    request.left, request.top, SRCCOPY | CAPTUREBLT))
          return Fail("bitblt_failed");
        frame_bits = static_cast<const uint8_t*>(bits);
        frame_stride = request.width * 4;
      }
    }
    // Sample on the thread bound to the captured input desktop, including when
    // native controllers render the cursor themselves (show_cursor == false).
    cursor_snapshot = {};
    CURSORINFO cursor{};
    cursor.cbSize = sizeof(cursor);
    if (GetCursorInfo(&cursor)) {
      static thread_local crossdesk::WindowsCursorState cursor_state;
      crossdesk::CursorState state{};
      // Preserve the host's pointer on UAC and sign-in screens. Suppress the
      // controller's pointer only when the backend already includes it.
      const bool embedded = (using_dxgi && dxgi->CursorEmbedded(cursor)) ||
                            (using_wgc && wgc->CursorEmbedded());
      cursor_state.Sample(cursor, embedded, &state);
      cursor_snapshot.valid = 1;
      cursor_snapshot.visible = state.visible;
      cursor_snapshot.shape = static_cast<uint32_t>(state.shape);
      cursor_snapshot.render_mode = static_cast<uint32_t>(state.render_mode);
      cursor_snapshot.hidden_reason = static_cast<uint32_t>(state.hidden_reason);
      cursor_snapshot.x = cursor.ptScreenPos.x;
      cursor_snapshot.y = cursor.ptScreenPos.y;
      // Never draw into DXGI's cached desktop: each cursor position starts
      // with clean pixels, including on a static screen or after a toggle.
      if (request.show_cursor && !embedded && (using_dxgi || using_wgc) &&
          (cursor.flags & CURSOR_SHOWING) != 0) {
        if (!InitializeGdi(request)) return false;
        const size_t row_bytes = static_cast<size_t>(request.width) * 4;
        if (frame_nv12) {
          const auto* pixels = frame_nv12->data();
          if (libyuv::NV12ToARGB(pixels, request.width,
                pixels + static_cast<size_t>(request.width) * request.height,
                request.width, static_cast<uint8_t*>(bits), request.width * 4,
                request.width, request.height) != 0)
            return Fail("nv12_to_argb_failed");
          frame_nv12 = nullptr;
        } else {
          for (int y = 0; y < request.height; ++y)
            std::memcpy(static_cast<uint8_t*>(bits) + y * row_bytes,
                        frame_bits + static_cast<size_t>(y) * frame_stride, row_bytes);
        }
        frame_bits = static_cast<const uint8_t*>(bits);
        frame_stride = request.width * 4;
      }
      if (request.show_cursor && !embedded && mem_dc &&
          crossdesk::DrawCursorInCapture(mem_dc, cursor, request.left,
                                        request.top, request.width,
                                        request.height)) {
        cursor_snapshot.visible = 0;
        cursor_snapshot.render_mode =
            static_cast<uint32_t>(crossdesk::CursorRenderMode::embedded);
      }
    }
    // Complete GDI writes before libyuv reads the DIB's pixel memory.
    if ((!using_dxgi && !using_wgc) || (bits && frame_bits == bits)) GdiFlush();
    return true;
  }
};

std::vector<uint8_t> CaptureSecureDesktopFrame(
    const SecureCaptureRequest& request) {
  constexpr int kMaxSecureCaptureDimension = 16384;
  if (request.width <= 0 || request.height <= 0 ||
      request.width > kMaxSecureCaptureDimension ||
      request.height > kMaxSecureCaptureDimension) {
    return BuildTextResponseBytes(BuildErrorJson("invalid_capture_size"));
  }
  const uint64_t y_plane_u64 =
      static_cast<uint64_t>(request.width) * static_cast<uint64_t>(request.height);
  const uint64_t nv12_size_u64 = (y_plane_u64 * 3ULL) / 2ULL;
  const uint64_t total_size_u64 =
      static_cast<uint64_t>(sizeof(crossdesk::CrossDeskSecureDesktopFrameHeader)) +
      nv12_size_u64;
  if (nv12_size_u64 == 0ULL ||
      total_size_u64 > static_cast<uint64_t>(
                           crossdesk::kCrossDeskSecureInputPipeBufferBytes) ||
      total_size_u64 >
          static_cast<uint64_t>((std::numeric_limits<size_t>::max)())) {
    return BuildTextResponseBytes(BuildErrorJson("invalid_capture_size"));
  }

  SecureDesktopCaptureResources capture;
  if (!capture.Initialize(request) || !capture.Capture(request)) {
    return BuildTextResponseBytes(
        BuildErrorJson(capture.error, capture.error_code));
  }

  const size_t nv12_size = static_cast<size_t>(nv12_size_u64);
  crossdesk::CrossDeskSecureDesktopFrameHeader header{};
  // Each pipe client handles one command, so an intermediate capture buffer
  // cannot be reused. Convert straight into the response payload.
  std::vector<uint8_t> response(static_cast<size_t>(total_size_u64));
  uint8_t* payload = response.data() + sizeof(header);
  const int convert_result = capture.frame_nv12
      ? (capture.frame_nv12->size() >= nv12_size
             ? (std::memcpy(payload, capture.frame_nv12->data(), nv12_size), 0)
             : -1)
      : libyuv::ARGBToNV12(
      capture.frame_bits, capture.frame_stride, payload, request.width,
      payload + static_cast<size_t>(y_plane_u64),
      request.width, request.width, request.height);

  if (convert_result != 0) {
    return BuildTextResponseBytes(BuildErrorJson("argb_to_nv12_failed"));
  }

  header.magic = crossdesk::kCrossDeskSecureDesktopFrameMagic;
  header.version = crossdesk::kCrossDeskSecureDesktopFrameVersion;
  header.left = request.left;
  header.top = request.top;
  header.width = static_cast<uint32_t>(request.width);
  header.height = static_cast<uint32_t>(request.height);
  header.payload_size = static_cast<uint32_t>(nv12_size);
  header.cursor = capture.cursor_snapshot;

  std::memcpy(response.data(), &header, sizeof(header));
  return response;
}

void CloseSecureDesktopSharedCaptureResources(
    SecureSharedCaptureState* capture_state) {
  if (capture_state == nullptr) {
    return;
  }

  if (capture_state->frame_view != nullptr) {
    UnmapViewOfFile(capture_state->frame_view);
    capture_state->frame_view = nullptr;
  }
  if (capture_state->frame_ready_event != nullptr) {
    CloseHandle(capture_state->frame_ready_event);
    capture_state->frame_ready_event = nullptr;
  }
  if (capture_state->frame_mapping != nullptr) {
    CloseHandle(capture_state->frame_mapping);
    capture_state->frame_mapping = nullptr;
  }
  capture_state->sequence = 0;
  capture_state->request = {};
  capture_state->last_owner_refresh.store(0, std::memory_order_relaxed);
}

void SecureDesktopSharedCaptureThread(SecureSharedCaptureState* capture_state) {
  if (capture_state == nullptr) {
    return;
  }

  // Start publishes these fields before launching us. Lifecycle control keeps
  // the request, mapping and event alive and unchanged until this thread joins.
  const SecureCaptureRequest request = capture_state->request;
  uint8_t* const frame_view = capture_state->frame_view;

  if (frame_view == nullptr || request.width <= 0 || request.height <= 0) {
    return;
  }

  crossdesk::ScopedWindowsPhysicalCoordinates physical_coordinates;
  crossdesk::CaptureFramePacer pacer;
  std::unique_ptr<SecureDesktopCaptureResources> capture;
  ULONGLONG last_error_tick = 0;
  auto stats_started = std::chrono::steady_clock::now();
  unsigned frame_count = 0, dxgi_frames = 0, dxgi_updates = 0, wgc_frames = 0;
  unsigned converted_frames = 0;
  double capture_ms = 0, convert_ms = 0, publish_ms = 0;
  auto report_stats = [&](bool force) {
    const auto elapsed = std::chrono::duration<double>(
                             std::chrono::steady_clock::now() - stats_started)
                             .count();
    if (elapsed <= 0 || (!force && elapsed < 5.0)) return;
    if (frame_count > 0) {
      LOG_INFO(
          "Secure capture producer: fps={:.1f}, capture_avg_ms={:.1f}, "
          "convert_avg_ms={:.1f}, publish_avg_ms={:.1f}, size={}x{}, "
          "target_fps={}, dxgi_frames={}, dxgi_updates={}, wgc_frames={}, gdi_frames={}, "
          "converted_frames={}, reused_frames={}",
          frame_count / elapsed, capture_ms / frame_count,
          convert_ms / frame_count, publish_ms / frame_count, request.width,
          request.height, capture_state->frame_rate.load(), dxgi_frames, dxgi_updates, wgc_frames,
          frame_count - dxgi_frames - wgc_frames, converted_frames,
          frame_count - converted_frames);
    }
    stats_started = std::chrono::steady_clock::now();
    frame_count = dxgi_frames = dxgi_updates = wgc_frames = converted_frames = 0;
    capture_ms = convert_ms = publish_ms = 0;
  };
  while (!capture_state->lifecycle.StopRequested()) {
    if (request.owner_process &&
        WaitForSingleObject(request.owner_process.get(), 0) != WAIT_TIMEOUT) {
      LOG_INFO("Secure capture owner exited; stopping capture and restoring cursor");
      break;
    }
    if (GetTickCount64() - capture_state->last_owner_refresh.load(
            std::memory_order_relaxed) >= kCaptureOwnerLeaseMs) {
      LOG_INFO("Secure capture lease expired; restoring cursor");
      break;
    }
    const auto frame_started = std::chrono::steady_clock::now();
    report_stats(false);
    // A lock/credential/UAC transition can change the desktop before the
    // service's next status poll. Release its DCs before binding the new one.
    if (capture && !capture->desktop.IsInputDesktop()) {
      capture.reset();
    }
    if (!capture) {
      capture = std::make_unique<SecureDesktopCaptureResources>(&capture_state->frame_rate);
      if (!capture->Initialize(request)) {
        const DWORD error = capture->error_code;
        capture.reset();
        const ULONGLONG now = GetTickCount64();
        if (last_error_tick == 0 || now - last_error_tick >= 5000) {
          LOG_WARN(
              "Secure shared capture initialization failed; retrying, "
              "error={}",
              error);
          last_error_tick = now;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        continue;
      }
    }

    if (capture->Capture(request, true)) {
      if (capture_state->lifecycle.StopRequested()) break;
      const auto captured_at = std::chrono::steady_clock::now();
      // Composited/animated cursors and GDI frames always need conversion.
      // Native controllers use independent cursor metadata, so a DXGI timeout
      // or pointer-only update can reuse the NV12 image safely.
      const bool pixels_changed = !capture->using_dxgi ||
                                  capture->dxgi->updated() || request.show_cursor;
      if (capture->frame_nv12 || capture->nv12.Convert(capture->frame_bits, capture->frame_stride,
                               request.width, request.height, pixels_changed)) {
        const auto& nv12_frame = capture->frame_nv12 ? *capture->frame_nv12 : capture->nv12.pixels();
        const bool pixels_updated = capture->frame_nv12 ? capture->wgc->updated() : capture->nv12.updated();
        const auto converted_at = std::chrono::steady_clock::now();
        auto* header = reinterpret_cast<
            crossdesk::CrossDeskSecureDesktopSharedFrameHeader*>(frame_view);
        uint8_t* payload = frame_view + sizeof(*header);
        header->writing = 1;
        MemoryBarrier();
        header->magic = crossdesk::kCrossDeskSecureDesktopFrameMagic;
        header->version = crossdesk::kCrossDeskSecureDesktopFrameVersion;
        header->left = request.left;
        header->top = request.top;
        header->width = static_cast<uint32_t>(request.width);
        header->height = static_cast<uint32_t>(request.height);
        header->payload_size = static_cast<uint32_t>(nv12_frame.size());
        header->cursor = capture->cursor_snapshot;
        if (pixels_updated) {
          std::memcpy(payload, nv12_frame.data(), nv12_frame.size());
          ++converted_frames;
        }
        header->sequence = ++capture_state->sequence;
        MemoryBarrier();
        header->writing = 0;
        SetEvent(capture_state->frame_ready_event);
        ++frame_count;
        if (capture->using_dxgi) {
          ++dxgi_frames;
          if (capture->dxgi->updated()) ++dxgi_updates;
        } else if (capture->using_wgc) ++wgc_frames;
        capture_ms += std::chrono::duration<double, std::milli>(captured_at -
                                                                frame_started)
                          .count();
        convert_ms += std::chrono::duration<double, std::milli>(converted_at -
                                                                captured_at)
                          .count();
        publish_ms += std::chrono::duration<double, std::milli>(
                          std::chrono::steady_clock::now() - converted_at)
                          .count();
      }
    } else if (!capture->frame_pending) {
      const DWORD error = capture->error_code;
      capture.reset();
      const ULONGLONG now = GetTickCount64();
      if (last_error_tick == 0 || now - last_error_tick >= 5000) {
        LOG_WARN(
            "Secure shared capture BitBlt failed; recreating capture, "
            "error={}",
            error);
        last_error_tick = now;
      }
    }

    if (capture) {
      pacer.Wait(frame_started, capture_state->frame_rate.load(std::memory_order_relaxed));
    } else {
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
  }
  report_stats(true);
}

std::vector<uint8_t> StopSecureDesktopSharedCapture(
    SecureSharedCaptureState* capture_state) {
  if (capture_state == nullptr) {
    return BuildTextResponseBytes(BuildErrorJson("invalid_capture_state"));
  }

  capture_state->lifecycle.Stop();

  return BuildTextResponseBytes("{\"ok\":true,\"shared_capture\":\"stopped\"}");
}

std::vector<uint8_t> PrepareSecureDesktopSharedCapture(
    const SecureCaptureRequest& request,
    SecureSharedCaptureState* capture_state) {
  if (capture_state == nullptr) {
    return BuildTextResponseBytes(BuildErrorJson("invalid_capture_state"));
  }

  constexpr int kMaxSecureCaptureDimension = 16384;
  if (request.width <= 0 || request.height <= 0 ||
      request.width > kMaxSecureCaptureDimension ||
      request.height > kMaxSecureCaptureDimension) {
    return BuildTextResponseBytes(BuildErrorJson("invalid_capture_size"));
  }
  const uint64_t payload_size_u64 =
      (static_cast<uint64_t>(request.width) *
       static_cast<uint64_t>(request.height) * 3ULL) /
      2ULL;
  const uint64_t mapping_size_u64 =
      static_cast<uint64_t>(
          sizeof(crossdesk::CrossDeskSecureDesktopSharedFrameHeader)) +
      payload_size_u64;
  if (payload_size_u64 == 0ULL || mapping_size_u64 > static_cast<uint64_t>(MAXDWORD) ||
      mapping_size_u64 >
          static_cast<uint64_t>((std::numeric_limits<size_t>::max)())) {
    return BuildTextResponseBytes(BuildErrorJson("invalid_capture_size"));
  }
  const size_t payload_size = static_cast<size_t>(payload_size_u64);
  const size_t mapping_size = static_cast<size_t>(mapping_size_u64);

  IpcSecurityAttributes security_attributes;
  if (!security_attributes.Initialize(crossdesk::kCrossDeskPrivilegedPipeSddl)) {
    return BuildTextResponseBytes(
        BuildErrorJson("create_frame_mapping_security_failed", GetLastError()));
  }
  SECURITY_ATTRIBUTES* attributes = security_attributes.get();

  IpcSecurityAttributes event_security_attributes;
  if (!event_security_attributes.Initialize(
          crossdesk::kCrossDeskPrivilegedPipeSddl)) {
    return BuildTextResponseBytes(
        BuildErrorJson("create_frame_event_security_failed", GetLastError()));
  }

  const std::wstring mapping_name =
      crossdesk::GetCrossDeskSecureDesktopFrameMappingName(
          capture_state->session_id);
  const std::wstring event_name =
      crossdesk::GetCrossDeskSecureDesktopFrameReadyEventName(
          capture_state->session_id);

  HANDLE frame_mapping =
      CreateFileMappingW(INVALID_HANDLE_VALUE, attributes, PAGE_READWRITE, 0,
                         static_cast<DWORD>(mapping_size),
                         mapping_name.c_str());
  if (frame_mapping == nullptr) {
    return BuildTextResponseBytes(
        BuildErrorJson("create_frame_mapping_failed", GetLastError()));
  }

  auto* frame_view = static_cast<uint8_t*>(
      MapViewOfFile(frame_mapping, FILE_MAP_ALL_ACCESS, 0, 0, mapping_size));
  if (frame_view == nullptr) {
    const DWORD error = GetLastError();
    CloseHandle(frame_mapping);
    return BuildTextResponseBytes(BuildErrorJson("map_frame_view_failed",
                                                 error));
  }

  HANDLE frame_ready_event =
      CreateEventW(event_security_attributes.get(), FALSE, FALSE,
                   event_name.c_str());
  if (frame_ready_event == nullptr) {
    const DWORD error = GetLastError();
    UnmapViewOfFile(frame_view);
    CloseHandle(frame_mapping);
    return BuildTextResponseBytes(
        BuildErrorJson("create_frame_event_failed", error));
  }

  std::memset(frame_view, 0, mapping_size);
  auto* header =
      reinterpret_cast<crossdesk::CrossDeskSecureDesktopSharedFrameHeader*>(
          frame_view);
  header->magic = crossdesk::kCrossDeskSecureDesktopFrameMagic;
  header->version = crossdesk::kCrossDeskSecureDesktopFrameVersion;
  header->left = request.left;
  header->top = request.top;
  header->width = static_cast<uint32_t>(request.width);
  header->height = static_cast<uint32_t>(request.height);
  header->buffer_size = static_cast<uint32_t>(payload_size);

  // Transfer handles before any potentially throwing request/string copy.
  // The lifecycle owner cleans partially prepared resources on failure too.
  capture_state->frame_mapping = frame_mapping;
  capture_state->frame_ready_event = frame_ready_event;
  capture_state->frame_view = frame_view;
  capture_state->sequence = 0;
  capture_state->request = request;
  capture_state->frame_rate.store(request.fps, std::memory_order_relaxed);
  capture_state->last_owner_refresh.store(GetTickCount64(), std::memory_order_relaxed);

  return {};
}

std::vector<uint8_t> StartSecureDesktopSharedCapture(
    const SecureCaptureRequest& request,
    SecureSharedCaptureState* capture_state) {
  if (!capture_state) {
    return BuildTextResponseBytes(BuildErrorJson("invalid_capture_state"));
  }
  std::vector<uint8_t> error;
  const auto result = capture_state->lifecycle.Start(
      [&] {
        error = PrepareSecureDesktopSharedCapture(request, capture_state);
        return error.empty();
      },
      [capture_state] { SecureDesktopSharedCaptureThread(capture_state); },
      [capture_state] {
        CloseSecureDesktopSharedCaptureResources(capture_state);
      },
      [&] {
        // A timed-out caller may retry a start that already succeeded.
        const bool reuse = capture_state->request.SameSurface(request) &&
            capture_state->request.owner_pid == request.owner_pid &&
            capture_state->request.owner_process &&
            WaitForSingleObject(capture_state->request.owner_process.get(), 0) == WAIT_TIMEOUT;
        if (reuse) {
          capture_state->frame_rate.store(request.fps, std::memory_order_relaxed);
          capture_state->last_owner_refresh.store(GetTickCount64(), std::memory_order_relaxed);
        }
        return reuse;
      });
  if (result == crossdesk::SharedCaptureLifecycle::StartResult::ShuttingDown) {
    return BuildTextResponseBytes(BuildErrorJson("capture_shutting_down"));
  }
  if (result != crossdesk::SharedCaptureLifecycle::StartResult::Started) {
    return error.empty()
               ? BuildTextResponseBytes(BuildErrorJson("capture_start_failed"))
               : error;
  }

  Json json;
  json["ok"] = true;
  json["shared_capture"] = "started";
  json["width"] = request.width;
  json["height"] = request.height;
  json["fps"] = request.fps;
  return BuildTextResponseBytes(json.dump());
}

std::vector<uint8_t> HandleSecureInputHelperCommand(
    const std::string& command,
    SecureSharedCaptureState* capture_state,
    const std::shared_ptr<void>& owner_process, DWORD owner_pid) {
  if (command.rfind(crossdesk::kCrossDeskPinUnlockCommandPrefix, 0) == 0) {
    const std::string_view payload_view(
        command.data() + sizeof(crossdesk::kCrossDeskPinUnlockCommandPrefix) - 1,
        command.size() -
            (sizeof(crossdesk::kCrossDeskPinUnlockCommandPrefix) - 1));
    if (payload_view.empty() ||
        payload_view.size() > crossdesk::kSecureInputCommandBufferBytes ||
        !crossdesk::IsJsonNestingWithinLimit(payload_view)) {
      return BuildTextResponseBytes(
          "{\"ok\":false,\"error\":\"invalid_pin_payload\",\"injected\":false}");
    }
    Json parsed =
        Json::parse(payload_view.begin(), payload_view.end(), nullptr, false);
    if (parsed.is_discarded() || !parsed.is_object() ||
        !parsed.contains("pin") || !parsed["pin"].is_string()) {
      return BuildTextResponseBytes(
          "{\"ok\":false,\"error\":\"invalid_pin_payload\",\"injected\":false}");
    }
    ScopedZeroPinString pin;
    {
      auto& pin_ref = parsed["pin"].get_ref<std::string&>();
      pin.value = pin_ref;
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
    const DWORD session_id =
        capture_state != nullptr ? capture_state->session_id : 0xFFFFFFFF;
    return BuildTextResponseBytes(
        ExecuteSecurePinUnlock(session_id, expected_logon_pid, pin));
  }
  if (command.rfind(crossdesk::kSecureTextInputCommandPrefix, 0) == 0) {
    crossdesk::SecureTextInputRequest request;
    if (!crossdesk::ParseSecureTextInputCommand(command, request))
      return BuildTextResponseBytes(BuildErrorJson("invalid_text_input"));
    const auto result = InjectTextInput(request);
    if (!result.ok) {
      // Text may contain a login password. Never echo it in logs or replies.
      LOG_WARN("Secure input helper text injection failed: error={}, code={}, "
               "stage={}, target={}, current={}",
               result.error, result.error_code, result.desktop.stage,
               result.desktop.target_desktop, result.desktop.current_desktop);
      return BuildTextResponseBytes(BuildInputFailureJson(result).dump());
    }
    return BuildTextResponseBytes("{\"ok\":true,\"injected\":\"text\"}");
  }
  if (command == "ping") {
    return BuildTextResponseBytes("{\"ok\":true,\"reply\":\"pong\"}");
  }

  if (command == crossdesk::kCrossDeskSecureInputCaptureStopCommand) {
    return StopSecureDesktopSharedCapture(capture_state);
  }

  SecureCaptureRequest capture_start_request;
  if (ParseSecureInputCaptureStartCommand(command, &capture_start_request)) {
    if (!owner_process || WaitForSingleObject(owner_process.get(), 0) != WAIT_TIMEOUT)
      return BuildTextResponseBytes(BuildErrorJson("capture_owner_unavailable"));
    capture_start_request.owner_process = owner_process;
    capture_start_request.owner_pid = owner_pid;
    return StartSecureDesktopSharedCapture(capture_start_request,
                                           capture_state);
  }

  int key_code = 0;
  bool is_down = false;
  uint32_t scan_code = 0;
  bool extended = false;
  std::string interactive_stage;
  std::string interactive_desktop;
  if (ParseSecureInputKeyboardCommand(command, &key_code, &is_down, &scan_code,
                                      &extended, &interactive_stage,
                                      &interactive_desktop)) {
    const InputInjectionResult inject_result =
        InjectKeyboardInput(key_code, is_down, scan_code, extended,
                            interactive_stage, interactive_desktop);
    if (!inject_result.ok) {
      LOG_WARN(
          "Secure input helper input failed for key_code={}, is_down={}, "
          "extended={}, error='{}', stage='{}', target='{}', "
          "current='{}', code={}",
          key_code, is_down, extended, inject_result.error,
          interactive_stage, inject_result.desktop.target_desktop,
          inject_result.desktop.current_desktop, inject_result.error_code);
      return BuildTextResponseBytes(BuildInputFailureJson(inject_result).dump());
    }

    Json json;
    json["ok"] = true;
    json["injected"] = "keyboard";
    json["key_code"] = key_code;
    json["is_down"] = is_down;
    if (key_code != VK_PACKET) json["scan_code"] = scan_code;
    json["extended"] = extended;
    json["stage"] = interactive_stage;
    json["interactive_desktop"] = interactive_desktop;
    json["desktop"] = inject_result.desktop.current_desktop;
    return BuildTextResponseBytes(json.dump());
  }

  SecureMouseRequest mouse_request;
  if (ParseSecureInputMouseCommand(command, &mouse_request)) {
    const InputInjectionResult inject_result = InjectMouseInput(mouse_request);
    if (!inject_result.ok) {
      LOG_WARN(
          "Secure input helper input failed for mouse x={}, y={}, "
          "wheel={}, flag={}, error='{}', stage='{}', target='{}', "
          "current='{}', code={}",
          mouse_request.x, mouse_request.y, mouse_request.wheel,
          mouse_request.flag, inject_result.error,
          mouse_request.interactive_stage, inject_result.desktop.target_desktop,
          inject_result.desktop.current_desktop, inject_result.error_code);
      return BuildTextResponseBytes(BuildInputFailureJson(inject_result).dump());
    }

    Json json;
    json["ok"] = true;
    json["injected"] = "mouse";
    json["x"] = mouse_request.x;
    json["y"] = mouse_request.y;
    json["wheel"] = mouse_request.wheel;
    json["flag"] = mouse_request.flag;
    json["stage"] = mouse_request.interactive_stage;
    json["interactive_desktop"] = mouse_request.interactive_desktop;
    json["desktop"] = inject_result.desktop.current_desktop;
    return BuildTextResponseBytes(json.dump());
  }

  SecureCaptureRequest capture_request;
  if (ParseSecureInputCaptureCommand(command, &capture_request)) {
    return CaptureSecureDesktopFrame(capture_request);
  }

  return BuildTextResponseBytes(BuildErrorJson("unknown_command"));
}

struct ActivePipeClientTracker {
  std::mutex mutex;
  std::condition_variable cv;
  size_t active_clients = 0;

  void Enter() {
    std::lock_guard<std::mutex> lock(mutex);
    ++active_clients;
  }

  void Leave() {
    {
      std::lock_guard<std::mutex> lock(mutex);
      if (active_clients > 0) {
        --active_clients;
      }
    }
    cv.notify_all();
  }

  bool WaitForDrain(std::chrono::milliseconds timeout) {
    std::unique_lock<std::mutex> lock(mutex);
    return cv.wait_for(lock, timeout,
                       [this]() { return active_clients == 0; });
  }
};

void HandleSecureInputHelperPipeClient(
    HANDLE pipe, HANDLE event_handle,
    std::shared_ptr<SecureSharedCaptureState> capture_state,
    std::shared_ptr<ActivePipeClientTracker> client_tracker) {
  struct ScopedPipeClientLeave {
    std::shared_ptr<ActivePipeClientTracker> tracker;
    ~ScopedPipeClientLeave() {
      if (tracker) {
        tracker->Leave();
      }
    }
  } client_leave_guard{std::move(client_tracker)};

  char buffer[crossdesk::kSecureInputCommandBufferBytes] = {0};
  DWORD bytes_read = 0;
  DWORD error = ERROR_SUCCESS;
  struct BufferZeroGuard {
    char* ptr;
    DWORD* len;
    ~BufferZeroGuard() {
      if (ptr != nullptr && len != nullptr && *len > 0) {
        SecureZeroMemory(ptr, *len);
      }
    }
  } buffer_guard{buffer, &bytes_read};
  if (crossdesk::pipe_deadline_detail::Transfer(
          pipe, event_handle, false, buffer, sizeof(buffer) - 1,
          GetTickCount64() + 1000, &bytes_read, &error) &&
      bytes_read > 0) {
    std::string auth_reason;
    DWORD auth_error = ERROR_SUCCESS;
    std::vector<uint8_t> response;
    if (!crossdesk::VerifyPrivilegedPipeClient(
            pipe, /*allow_client_exe=*/true, /*allow_service_exe=*/true,
            /*allow_impersonation_fallback_for_user_server=*/false,
            &auth_reason, &auth_error)) {
      SecureZeroMemory(buffer, bytes_read);
      bytes_read = 0;
      LOG_WARN("Secure input helper rejected IPC client: reason={}, error={}",
               auth_reason, auth_error);
      response = BuildTextResponseBytes(BuildErrorJson(
          "client_not_authorized",
          auth_error != ERROR_SUCCESS ? auth_error : ERROR_ACCESS_DENIED));
    } else {
      // Bind the producer/cursor watchdog to the Windows-identified caller,
      // never a PID supplied in a capture command. The process object remains
      // valid even after its PID is reused.
      ULONG owner_pid = 0;
      std::shared_ptr<void> owner_process;
      if (GetNamedPipeClientProcessId(pipe, &owner_pid)) {
        HANDLE process = OpenProcess(SYNCHRONIZE, FALSE, owner_pid);
        if (process) owner_process = std::shared_ptr<void>(process,
            [](void* handle) { CloseHandle(handle); });
      }
      ScopedZeroPinString command;
      command.value.assign(buffer, buffer + bytes_read);
      SecureZeroMemory(buffer, bytes_read);
      bytes_read = 0;
      response = HandleSecureInputHelperCommand(
          command.value, capture_state.get(), owner_process, owner_pid);
      command.Zero();
    }
    DWORD bytes_written = 0;
    if (!response.empty()) {
      if (crossdesk::pipe_deadline_detail::Transfer(
              pipe, event_handle, true, response.data(),
              static_cast<DWORD>(response.size()), GetTickCount64() + 1000,
              &bytes_written, &error)) {
        FlushFileBuffers(pipe);
      }
    }
  }

  DisconnectNamedPipe(pipe);
  if (event_handle != nullptr) {
    CloseHandle(event_handle);
  }
  CloseHandle(pipe);
}

void SecureInputHelperIpcServerLoop(HANDLE stop_event, DWORD session_id,
                                    const std::wstring& configured_pipe_name) {
  auto capture_state = std::make_shared<SecureSharedCaptureState>();
  capture_state->session_id = session_id;
  auto client_tracker = std::make_shared<ActivePipeClientTracker>();

  IpcSecurityAttributes security_attributes;
  if (!security_attributes.Initialize(crossdesk::kCrossDeskPrivilegedPipeSddl)) {
    LOG_ERROR("Secure input helper IPC security initialization failed, error={}",
              GetLastError());
    capture_state->lifecycle.Shutdown();
    return;
  }
  SECURITY_ATTRIBUTES* pipe_attributes = security_attributes.get();

  std::wstring pipe_name =
      !configured_pipe_name.empty()
          ? configured_pipe_name
          : crossdesk::GetCrossDeskSecureInputHelperPipeName(session_id);
  bool first_pipe_instance = true;
  while (stop_event == nullptr ||
         WaitForSingleObject(stop_event, 0) != WAIT_OBJECT_0) {
    const DWORD open_mode =
        PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED |
        (first_pipe_instance ? FILE_FLAG_FIRST_PIPE_INSTANCE : 0u);
    HANDLE pipe = CreateNamedPipeW(
        pipe_name.c_str(), open_mode,
        PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT |
            PIPE_REJECT_REMOTE_CLIENTS,
        PIPE_UNLIMITED_INSTANCES,
        crossdesk::kCrossDeskSecureInputPipeBufferBytes, 4096, 0,
        pipe_attributes);
    if (pipe == INVALID_HANDLE_VALUE) {
      const DWORD pipe_err = GetLastError();
      LOG_ERROR("CreateNamedPipeW failed in secure input helper, error={}",
                pipe_err);
      if (first_pipe_instance && pipe_err == ERROR_ACCESS_DENIED) {
        LOG_ERROR("Secure input helper pipe already exists (possible "
                  "squatting); refusing to start");
        break;
      }
      if (stop_event != nullptr) {
        WaitForSingleObject(stop_event, 1000);
      }
      continue;
    }
    first_pipe_instance = false;

    OVERLAPPED overlapped{};
    overlapped.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (overlapped.hEvent == nullptr) {
      LOG_ERROR("CreateEventW failed in secure input IPC loop, error={}",
                GetLastError());
      CloseHandle(pipe);
      break;
    }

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
      CloseHandle(overlapped.hEvent);
      CloseHandle(pipe);
      continue;
    }

    if (!connected) {
      if (stop_event != nullptr) {
        HANDLE wait_handles[] = {stop_event, overlapped.hEvent};
        DWORD wait_result =
            WaitForMultipleObjects(2, wait_handles, FALSE, INFINITE);
        if (wait_result != WAIT_OBJECT_0 + 1) {
          CancelIoEx(pipe, &overlapped);
          DWORD ignored = 0;
          GetOverlappedResult(pipe, &overlapped, &ignored, TRUE);
          CloseHandle(overlapped.hEvent);
          CloseHandle(pipe);
          break;
        }
      } else {
        WaitForSingleObject(overlapped.hEvent, INFINITE);
      }
    }

    client_tracker->Enter();
    try {
      std::thread(HandleSecureInputHelperPipeClient, pipe, overlapped.hEvent,
                  capture_state, client_tracker)
          .detach();
    } catch (const std::exception& ex) {
      client_tracker->Leave();
      LOG_ERROR("Failed to spawn secure input pipe client thread: {}",
                ex.what());
      DisconnectNamedPipe(pipe);
      CloseHandle(overlapped.hEvent);
      CloseHandle(pipe);
    } catch (...) {
      client_tracker->Leave();
      LOG_ERROR("Failed to spawn secure input pipe client thread");
      DisconnectNamedPipe(pipe);
      CloseHandle(overlapped.hEvent);
      CloseHandle(pipe);
    }
  }

  const auto drain_timeout = std::chrono::milliseconds(
      crossdesk::pin_unlock_policy::kPipeClientDrainTimeoutMs);
  if (!client_tracker->WaitForDrain(drain_timeout)) {
    LOG_WARN("Secure input helper timed out waiting for active pipe clients "
             "to drain (timeout_ms={})",
             drain_timeout.count());
  }

  capture_state->lifecycle.Shutdown();
}

void PrintUsage() {
  std::cout << "CrossDeck session helper\n"
            << "  --session-helper             Run helper loop\n"
            << "  --secure-input-helper        Run Winlogon input helper\n"
            << "  --privacy-uiaccess-overlay   Run TokenUIAccess=1 privacy overlay\n"
            << "  --session-id <id>            Expected target session id\n"
            << "  --stop-event <name>          Global stop event name\n"
            << "  --shared <name>              Global shared memory name\n"
            << "  --ready-event <name>         Global ready event name\n"
            << "  --update-event <name>        Global update event name\n";
}

}  // namespace

int main(int argc, char* argv[]) {
  SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
  const DWORD shutdown_error = crossdesk::ConfigureWindowsShutdownOrder(
      crossdesk::WindowsShutdownRole::helper);
  EnablePerMonitorDpiAwareness();

  InitializeHelperLogger();
  if (shutdown_error != ERROR_SUCCESS) {
    LOG_WARN("Could not configure Windows helper shutdown order, error={}",
             shutdown_error);
  }

  auto parse_inherited_handle = [](const char* text, HANDLE* out) -> bool {
    if (text == nullptr || *text == '\0' || out == nullptr) return false;
    uint64_t val = 0;
    for (const char* p = text; *p != '\0'; ++p) {
      if (*p < '0' || *p > '9') return false;
      const uint64_t digit = static_cast<uint64_t>(*p - '0');
      if (val > ((std::numeric_limits<uint64_t>::max)() - digit) / 10u) {
        return false;
      }
      val = val * 10u + digit;
    }
    if (val == 0u ||
        val > static_cast<uint64_t>(
                  (std::numeric_limits<uintptr_t>::max)())) {
      return false;
    }
    *out = reinterpret_cast<HANDLE>(static_cast<uintptr_t>(val));
    return true;
  };

  bool run_helper = false;
  bool run_secure_input_helper = false;
  bool run_privacy_uiaccess_overlay = false;
  DWORD expected_session_id = 0xFFFFFFFF;
  std::wstring configured_pipe_name;
  std::wstring stop_event_name;
  std::wstring service_lifetime_name;
  std::wstring shared_name;
  std::wstring ready_event_name;
  std::wstring update_event_name;
  HANDLE inherited_shared_mapping = nullptr;
  HANDLE inherited_stop_event = nullptr;
  HANDLE inherited_ready_event = nullptr;
  HANDLE inherited_update_event = nullptr;
  for (int index = 1; index < argc; ++index) {
    std::string argument = argv[index];
    if (argument == "--session-helper") {
      run_helper = true;
      continue;
    }
    if (argument == "--secure-input-helper") {
      run_secure_input_helper = true;
      continue;
    }
    if (argument == "--privacy-uiaccess-overlay") {
      run_privacy_uiaccess_overlay = true;
      continue;
    }
    if (argument == "--session-id" && index + 1 < argc) {
      try {
        expected_session_id = static_cast<DWORD>(std::stoul(argv[++index]));
      } catch (...) {
        LOG_ERROR("Invalid --session-id argument");
        return 1;
      }
      continue;
    }
    if (argument == "--pipe-name" && index + 1 < argc) {
      configured_pipe_name = Utf8ToWide(argv[++index]);
      continue;
    }
    if (argument == "--stop-event" && index + 1 < argc) {
      stop_event_name = Utf8ToWide(argv[++index]);
      continue;
    }
    if (argument == "--service-lifetime" && index + 1 < argc) {
      service_lifetime_name = Utf8ToWide(argv[++index]);
      continue;
    }
    if (argument == "--shared" && index + 1 < argc) {
      shared_name = Utf8ToWide(argv[++index]);
      continue;
    }
    if (argument == "--ready-event" && index + 1 < argc) {
      ready_event_name = Utf8ToWide(argv[++index]);
      continue;
    }
    if (argument == "--update-event" && index + 1 < argc) {
      update_event_name = Utf8ToWide(argv[++index]);
      continue;
    }
    if (argument == "--shared-handle" && index + 1 < argc) {
      if (!parse_inherited_handle(argv[++index], &inherited_shared_mapping)) {
        LOG_ERROR("Invalid --shared-handle argument");
        return 1;
      }
      continue;
    }
    if (argument == "--stop-handle" && index + 1 < argc) {
      if (!parse_inherited_handle(argv[++index], &inherited_stop_event)) {
        LOG_ERROR("Invalid --stop-handle argument");
        return 1;
      }
      continue;
    }
    if (argument == "--ready-handle" && index + 1 < argc) {
      if (!parse_inherited_handle(argv[++index], &inherited_ready_event)) {
        LOG_ERROR("Invalid --ready-handle argument");
        return 1;
      }
      continue;
    }
    if (argument == "--update-handle" && index + 1 < argc) {
      if (!parse_inherited_handle(argv[++index], &inherited_update_event)) {
        LOG_ERROR("Invalid --update-handle argument");
        return 1;
      }
      continue;
    }
  }

  if (!run_helper && !run_secure_input_helper &&
      !run_privacy_uiaccess_overlay) {
    PrintUsage();
    return 0;
  }

  DWORD current_session_id = 0xFFFFFFFF;
  crossdesk::ServiceLifetimeWatcher lifetime;
  if (!service_lifetime_name.empty() && !lifetime.Start(service_lifetime_name))
    return 1;
  ProcessIdToSessionId(GetCurrentProcessId(), &current_session_id);
  HANDLE stop_event = inherited_stop_event;
  if (stop_event == nullptr && !stop_event_name.empty()) {
    stop_event = OpenEventW(SYNCHRONIZE, FALSE, stop_event_name.c_str());
    if (stop_event == nullptr) {
      LOG_ERROR("OpenEventW failed for stop event, error={}", GetLastError());
      return 1;
    }
  }

  if (run_privacy_uiaccess_overlay) {
    LOG_INFO(
        "Privacy UIAccess overlay starting: pid={}, current_session_id={}, "
        "expected_session_id={}",
        GetCurrentProcessId(), current_session_id, expected_session_id);
    crossdesk::PrivacyUiAccessOverlayArgs overlay_args;
    overlay_args.expected_session_id = expected_session_id;
    overlay_args.shared_name = shared_name;
    overlay_args.stop_event_name = stop_event_name;
    overlay_args.ready_event_name = ready_event_name;
    overlay_args.update_event_name = update_event_name;
    overlay_args.external_shared_mapping = inherited_shared_mapping;
    overlay_args.external_stop_event = stop_event;
    overlay_args.external_ready_event = inherited_ready_event;
    overlay_args.external_update_event = inherited_update_event;
    const int exit_code = crossdesk::RunPrivacyUiAccessOverlay(overlay_args);
    if (inherited_shared_mapping != nullptr) {
      CloseHandle(inherited_shared_mapping);
    }
    if (inherited_ready_event != nullptr) {
      CloseHandle(inherited_ready_event);
    }
    if (inherited_update_event != nullptr) {
      CloseHandle(inherited_update_event);
    }
    if (stop_event != nullptr) {
      CloseHandle(stop_event);
    }
    return exit_code;
  }

  if (run_secure_input_helper) {
    LOG_INFO(
        "Secure input helper starting: pid={}, current_session_id={}, "
        "expected_session_id={}",
        GetCurrentProcessId(), current_session_id, expected_session_id);
    if (expected_session_id != 0xFFFFFFFF &&
        expected_session_id != current_session_id) {
      LOG_WARN("Secure input helper session mismatch: expected={}, current={}",
               expected_session_id, current_session_id);
    }
    if (!configured_pipe_name.empty() &&
        configured_pipe_name.rfind(
            crossdesk::kCrossDeskSecureInputHelperPipePrefix, 0) != 0) {
      LOG_ERROR("Invalid secure input helper --pipe-name prefix");
      if (stop_event != nullptr) CloseHandle(stop_event);
      return 1;
    }

    LOG_INFO("Secure input helper initial desktop: '{}'",
             WideToUtf8(GetCurrentThreadDesktopNameW()));
    SecureInputHelperIpcServerLoop(stop_event, current_session_id,
                                   configured_pipe_name);

    if (stop_event != nullptr) {
      CloseHandle(stop_event);
    }
    LOG_INFO("Secure input helper exiting: session_id={}", current_session_id);
    return 0;
  }

  if (!configured_pipe_name.empty() &&
      configured_pipe_name.rfind(crossdesk::kCrossDeskSessionHelperPipePrefix,
                                 0) != 0) {
    LOG_ERROR("Invalid session helper --pipe-name prefix");
    if (stop_event != nullptr) CloseHandle(stop_event);
    return 1;
  }

  LOG_INFO(
      "Session helper starting: pid={}, current_session_id={}, "
      "expected_session_id={}",
      GetCurrentProcessId(), current_session_id, expected_session_id);

  HelperState helper_state;
  helper_state.session_id = current_session_id;
  helper_state.process_id = GetCurrentProcessId();
  helper_state.started_at_tick = GetTickCount64();
  EnsureSessionHelperMessageQueue();
  HANDLE desktop_switch_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  HWINEVENTHOOK desktop_switch_hook = nullptr;
  if (desktop_switch_event != nullptr) {
    g_session_helper_desktop_switch_event.store(
        desktop_switch_event, std::memory_order_relaxed);
    desktop_switch_hook = SetWinEventHook(
        EVENT_SYSTEM_DESKTOPSWITCH, EVENT_SYSTEM_DESKTOPSWITCH, nullptr,
        SessionHelperDesktopSwitchWinEventProc, 0, 0,
        WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
    if (desktop_switch_hook == nullptr) {
      LOG_WARN(
          "SetWinEventHook(EVENT_SYSTEM_DESKTOPSWITCH) failed, error={}",
          GetLastError());
    }
  } else {
    LOG_WARN("CreateEventW failed for desktop switch watcher, error={}",
             GetLastError());
  }

  UpdateHelperStateLocked(&helper_state);
  VirtualDisplayJobState virtual_display_job;
  crossdesk::CleanupStaleExtendedDisplayRecovery(
      virtual_display_job.extended_recovery_path, {},
      /*allow_helper_pipe=*/false);
  std::thread ipc_thread(HelperIpcServerLoop, stop_event, current_session_id,
                         configured_pipe_name, &helper_state,
                         &virtual_display_job);

  while (true) {
    DWORD wait_result =
        WaitForSessionHelperStateChange(stop_event, desktop_switch_event);
    if (stop_event != nullptr && wait_result == WAIT_OBJECT_0) {
      break;
    }
    if (wait_result == WAIT_FAILED) {
      LOG_WARN("Session helper wait failed, error={}", GetLastError());
      break;
    }
    if (wait_result != WAIT_OBJECT_0 && wait_result != WAIT_OBJECT_0 + 1) {
      break;
    }
    std::lock_guard lock(helper_state.mutex);
    UpdateHelperStateLocked(&helper_state);
  }

  if (ipc_thread.joinable()) {
    ipc_thread.join();
  }

  if (desktop_switch_hook != nullptr) {
    UnhookWinEvent(desktop_switch_hook);
  }
  g_session_helper_desktop_switch_event.store(nullptr,
                                              std::memory_order_relaxed);
  if (desktop_switch_event != nullptr) {
    CloseHandle(desktop_switch_event);
  }

  if (stop_event != nullptr) {
    CloseHandle(stop_event);
  }

  LOG_INFO("Session helper exiting: session_id={}", current_session_id);
  return 0;
}

#endif  // !defined(CROSSDESK_PIN_UNLOCK_POLICY_ONLY)
