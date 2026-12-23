// Run the real capture thread and callback against a scripted Windows API.
// These tests never install a system hook or inject desktop input.
#include <Windows.h>

#include <array>
#include <cstdlib>
#include <functional>
#include <future>
#include <iostream>
#include <string>
#include <vector>

#include "keyboard_state.h"

namespace mock {

const HWND stream = reinterpret_cast<HWND>(1);
const HWND local = reinterpret_cast<HWND>(2);
HWND foreground = stream;
HOOKPROC callback = nullptr;
std::array<bool, 256> windows_down{};
bool raw_registered = false;
bool old_hook_expired = false;
bool leave_during_install = false;
bool ok = true;
std::string scenario;
std::vector<crossdesk::KeyboardInput> forwarded;
std::vector<std::function<void(MSG&)>> steps;
size_t next_step = 0;
std::promise<void> finished;

void Expect(bool condition, const char* message) {
  if (!condition) {
    std::cerr << "FAIL " << scenario << ": " << message << '\n';
    ok = false;
  }
}

HWND Foreground() { return foreground; }
DWORD WindowProcess(HWND, LPDWORD process) {
  *process = GetCurrentProcessId();
  return GetCurrentThreadId();
}
SHORT AsyncKey(int code) { return windows_down[code] ? SHORT(0x8000) : 0; }
HHOOK Install(int, HOOKPROC proc, HINSTANCE, DWORD) {
  callback = proc;
  if (leave_during_install) {
    foreground = local;
    leave_during_install = false;
  }
  return reinterpret_cast<HHOOK>(3);
}
BOOL Remove(HHOOK) {
  if (old_hook_expired) {
    old_hook_expired = false;
    SetLastError(ERROR_INVALID_HOOK_HANDLE);
    return FALSE;
  }
  return TRUE;
}
LRESULT NextHook(HHOOK, int, WPARAM, LPARAM) { return 0; }
UINT SendInputs(UINT count, INPUT*, int) { return count; }
UINT Registrations(PRAWINPUTDEVICE devices, PUINT count, UINT) {
  if (!devices) {
    *count = raw_registered ? 1 : 0;
    return 0;
  }
  if (!raw_registered) return 0;
  devices[0] = {1, 6, 0, nullptr};
  return 1;
}
BOOL Register(PCRAWINPUTDEVICE devices, UINT, UINT) {
  raw_registered = (devices[0].dwFlags & RIDEV_REMOVE) == 0;
  return TRUE;
}
BOOL Peek(LPMSG, HWND, UINT, UINT, UINT) { return FALSE; }
UINT_PTR Timer(HWND, UINT_PTR, UINT, TIMERPROC) { return 1; }
BOOL KillTimer(HWND, UINT_PTR) { return TRUE; }
BOOL Post(DWORD, UINT, WPARAM, LPARAM) { return TRUE; }
BOOL GetMessage(LPMSG message, HWND, UINT, UINT) {
  if (next_step == steps.size()) {
    finished.set_value();
    return 0;
  }
  *message = {};
  steps[next_step++](*message);
  return TRUE;
}
void Forward(int key, bool down, uint32_t scan, bool extended, void*) {
  forwarded.push_back({key, down, scan, extended});
}

void Event(int key, bool down, HWND window, bool should_swallow,
           bool generic_modifier = false, DWORD time = 0) {
  foreground = window;
  const UINT scan = MapVirtualKeyW(key, MAPVK_VK_TO_VSC_EX);
  DWORD vk = key;
  if (generic_modifier) {
    if (key == VK_LCONTROL || key == VK_RCONTROL) vk = VK_CONTROL;
    if (key == VK_LSHIFT || key == VK_RSHIFT) vk = VK_SHIFT;
    if (key == VK_LMENU || key == VK_RMENU) vk = VK_MENU;
  }
  const KBDLLHOOKSTRUCT event{vk, scan & 0xFF,
                            (scan & 0xFF00) ? LLKHF_EXTENDED : 0u, time, 0};
  const bool swallowed = callback(HC_ACTION, down ? WM_KEYDOWN : WM_KEYUP,
                                  reinterpret_cast<LPARAM>(&event)) != 0;
  // The hook decides whether Windows receives this edge.
  if (!swallowed) windows_down[key] = down;
  Expect(swallowed == should_swallow,
         down ? "unexpected key-down routing" : "unexpected key-up routing");
}

void Reset(int key, const std::string& name) {
  foreground = stream;
  callback = nullptr;
  windows_down.fill(false);
  raw_registered = old_hook_expired = leave_during_install = false;
  scenario = name + " key=" + std::to_string(key);
  forwarded.clear();
  steps.clear();
  next_step = 0;
  finished = std::promise<void>();
}

}  // namespace mock

// Windows declarations are already loaded. Redirect only the capture code's
// OS boundary, including the inline raw-input guard, to the scripted desktop.
#define GetForegroundWindow mock::Foreground
#define GetWindowThreadProcessId mock::WindowProcess
#define GetAsyncKeyState mock::AsyncKey
#define SetWindowsHookExW mock::Install
#define UnhookWindowsHookEx mock::Remove
#define CallNextHookEx mock::NextHook
#define SendInput mock::SendInputs
#define GetRegisteredRawInputDevices mock::Registrations
#define RegisterRawInputDevices mock::Register
#define PeekMessageW mock::Peek
#define SetTimer mock::Timer
#define KillTimer mock::KillTimer
#define PostThreadMessageW mock::Post
#define GetMessageW mock::GetMessage

// Logging is not part of the routing contract and needs no global logger here.
#define _RD_LOG_H_
#define LOG_INFO(...) ((void)0)
#define LOG_WARN(...) ((void)0)
#include "../src/platform/windows/input/keyboard/keyboard_capturer.cpp"

namespace crossdesk {
UINT SendInputOnUserDesktop(const INPUT&) { std::abort(); }
UINT SendInputOnUserDesktop(INPUT*, UINT) { std::abort(); }
}  // namespace crossdesk

namespace {

void Run(int key) {
  crossdesk::PlatformKeyboardCapturer capturer;
  auto finished = mock::finished.get_future();
  const int result = capturer.Hook(&mock::Forward, nullptr);
  mock::Expect(result == 0, "capture must start");
  if (result != 0) return;
  finished.wait();
  capturer.Unhook();
  mock::Expect(!mock::windows_down[key], "Windows modifier must be released");
  mock::Expect(!mock::forwarded.empty() && !mock::forwarded.back().is_down,
               "remote modifier must be released");
}

int TestLocalImePredicate() {
  using crossdesk::ShouldPassKeyToLocalIme;
  mock::scenario = "local_ime_predicate";

  // 1. Disabled: always false regardless of key or composing state.
  for (bool composing : {false, true}) {
    for (uint32_t vk : {uint32_t{'A'}, uint32_t{'5'}, uint32_t{VK_OEM_1},
                        uint32_t{VK_SPACE}, uint32_t{VK_RETURN},
                        uint32_t{VK_KANJI}, uint32_t{VK_PROCESSKEY}}) {
      mock::Expect(!ShouldPassKeyToLocalIme(false, composing, vk, false, false,
                                            false, false),
                   "disabled local IME must never pass keys locally");
    }
  }

  // 2. Shortcuts (Ctrl, Win, pure Alt) always route to remote even while composing.
  for (bool composing : {false, true}) {
    for (uint32_t vk : {uint32_t{'C'}, uint32_t{'V'}, uint32_t{'A'},
                        uint32_t{'Z'}, uint32_t{VK_SPACE}, uint32_t{VK_TAB},
                        uint32_t{VK_F4}, uint32_t{'R'}}) {
      mock::Expect(!ShouldPassKeyToLocalIme(true, composing, vk, true, false,
                                            false, false),
                   "Ctrl shortcuts must stay on remote");
      mock::Expect(!ShouldPassKeyToLocalIme(true, composing, vk, false, true,
                                            false, false),
                   "pure Alt shortcuts must stay on remote");
      mock::Expect(!ShouldPassKeyToLocalIme(true, composing, vk, false, false,
                                            true, false),
                   "Win shortcuts must stay on remote");
      mock::Expect(!ShouldPassKeyToLocalIme(true, composing, vk, true, true,
                                            false, false),
                   "Ctrl+Alt shortcuts must stay on remote");
      mock::Expect(!ShouldPassKeyToLocalIme(true, composing, vk, true, true,
                                            true, true),
                   "Win+AltGr must stay on remote");
    }
  }

  // 3. AltGr allows character keys locally (both alt-only and Windows LCtrl+RAlt forms).
  for (bool ctrl_flag : {false, true}) {
    mock::Expect(ShouldPassKeyToLocalIme(true, false, 'E', ctrl_flag, true,
                                         false, true),
                 "AltGr+E must pass locally");
    mock::Expect(ShouldPassKeyToLocalIme(true, false, '2', ctrl_flag, true,
                                         false, true),
                 "AltGr+2 must pass locally");
    mock::Expect(ShouldPassKeyToLocalIme(true, false, VK_OEM_1, ctrl_flag, true,
                                         false, true),
                 "AltGr+OEM must pass locally");
    mock::Expect(!ShouldPassKeyToLocalIme(true, false, VK_F4, ctrl_flag, true,
                                          false, true),
                 "AltGr+F4 must stay on remote");
    mock::Expect(!ShouldPassKeyToLocalIme(true, false, VK_LEFT, ctrl_flag, true,
                                          false, true),
                 "AltGr+Left non-composing must stay on remote");
  }

  // 4. Non-composing: characters & IME toggles pass locally; navigation/control stay remote.
  for (uint32_t vk : {uint32_t{'A'}, uint32_t{'Z'}, uint32_t{'0'}, uint32_t{'9'},
                      uint32_t{VK_NUMPAD0}, uint32_t{VK_NUMPAD9},
                      uint32_t{VK_OEM_1}, uint32_t{VK_OEM_COMMA},
                      uint32_t{VK_OEM_PERIOD}, uint32_t{VK_OEM_2},
                      uint32_t{VK_OEM_4}, uint32_t{VK_OEM_7},
                      uint32_t{VK_OEM_102}, uint32_t{VK_KANA},
                      uint32_t{VK_KANJI}, uint32_t{VK_CONVERT},
                      uint32_t{VK_NONCONVERT}, uint32_t{VK_PROCESSKEY},
                      uint32_t{0x16u}, uint32_t{0x1Au}}) {
    mock::Expect(ShouldPassKeyToLocalIme(true, false, vk, false, false, false,
                                         false),
                 "character/IME key must pass locally when non-composing");
  }
  for (uint32_t vk : {uint32_t{VK_F1}, uint32_t{VK_F5}, uint32_t{VK_F12},
                      uint32_t{VK_RETURN}, uint32_t{VK_BACK}, uint32_t{VK_TAB},
                      uint32_t{VK_ESCAPE}, uint32_t{VK_SPACE},
                      uint32_t{VK_DELETE}, uint32_t{VK_INSERT},
                      uint32_t{VK_HOME}, uint32_t{VK_END}, uint32_t{VK_PRIOR},
                      uint32_t{VK_NEXT}, uint32_t{VK_LEFT}, uint32_t{VK_UP},
                      uint32_t{VK_RIGHT}, uint32_t{VK_DOWN},
                      uint32_t{VK_LSHIFT}, uint32_t{VK_RSHIFT}}) {
    mock::Expect(!ShouldPassKeyToLocalIme(true, false, vk, false, false, false,
                                          false),
                 "navigation/control key must route to remote when non-composing");
  }

  // 5. Composing: candidate selection & editing keys pass locally; F-keys/Insert stay remote.
  for (uint32_t vk : {uint32_t{'A'}, uint32_t{'1'}, uint32_t{VK_OEM_MINUS},
                      uint32_t{VK_OEM_PLUS}, uint32_t{VK_SPACE},
                      uint32_t{VK_RETURN}, uint32_t{VK_BACK},
                      uint32_t{VK_ESCAPE}, uint32_t{VK_LEFT}, uint32_t{VK_UP},
                      uint32_t{VK_RIGHT}, uint32_t{VK_DOWN}, uint32_t{VK_PRIOR},
                      uint32_t{VK_NEXT}, uint32_t{VK_HOME}, uint32_t{VK_END},
                      uint32_t{VK_SHIFT}, uint32_t{VK_LSHIFT},
                      uint32_t{VK_RSHIFT}, uint32_t{VK_TAB},
                      uint32_t{VK_DELETE}, uint32_t{VK_CONVERT},
                      uint32_t{VK_PROCESSKEY}}) {
    mock::Expect(ShouldPassKeyToLocalIme(true, true, vk, false, false, false,
                                         false),
                 "composing candidate/edit key must pass locally");
  }
  for (uint32_t vk : {uint32_t{VK_F1}, uint32_t{VK_F12}, uint32_t{VK_INSERT}}) {
    mock::Expect(!ShouldPassKeyToLocalIme(true, true, vk, false, false, false,
                                          false),
                 "non-IME function/insert key must stay on remote while composing");
  }
  return 1;
}

int TestLocalImeHookRouting() {
  int scenarios = 0;

  // Scenario A: Non-composing local IME passes character/IME keys locally,
  // forwards navigation/shortcuts to remote, mirrors Shift for uppercase/EN-CN.
  {
    mock::Reset('A', "local_ime_non_composing");
    crossdesk::PlatformKeyboardCapturer capturer;
    capturer.SetLocalImeEnabled(true);
    capturer.SetLocalImeComposing(false);
    mock::steps.push_back([](MSG&) {
      // Plain character -> local only.
      mock::Event('A', true, mock::stream, false);
      mock::Event('A', false, mock::stream, false);
      // Navigation/control keys -> swallowed & forwarded to remote.
      mock::Event(VK_RETURN, true, mock::stream, true);
      mock::Event(VK_RETURN, false, mock::stream, true);
      mock::Event(VK_LEFT, true, mock::stream, true);
      mock::Event(VK_LEFT, false, mock::stream, true);
      mock::Event(VK_F5, true, mock::stream, true);
      mock::Event(VK_F5, false, mock::stream, true);
      // Ctrl+C shortcut -> forwarded to remote.
      mock::Event(VK_LCONTROL, true, mock::stream, false, false, 10);
      mock::Event('C', true, mock::stream, true, false, 15);
      mock::Event('C', false, mock::stream, true, false, 20);
      mock::Event(VK_LCONTROL, false, mock::stream, false, false, 25);
      // Shift+A -> Shift mirrored to Windows & remote; 'A' passes locally.
      mock::Event(VK_LSHIFT, true, mock::stream, false, false, 30);
      mock::Event('A', true, mock::stream, false, false, 35);
      mock::Event('A', false, mock::stream, false, false, 40);
      mock::Event(VK_LSHIFT, false, mock::stream, false, false, 45);
      // AltGr+E -> LCtrl+RAlt same timestamp; 'E' passes locally.
      mock::Event(VK_LCONTROL, true, mock::stream, false, false, 50);
      mock::Event(VK_RMENU, true, mock::stream, false, false, 50);
      mock::Event('E', true, mock::stream, false, false, 55);
      mock::Event('E', false, mock::stream, false, false, 60);
      mock::Event(VK_RMENU, false, mock::stream, false, false, 65);
      mock::Event(VK_LCONTROL, false, mock::stream, false, false, 65);
    });
    auto finished = mock::finished.get_future();
    const int result = capturer.Hook(&mock::Forward, nullptr);
    mock::Expect(result == 0, "capture must start");
    if (result == 0) {
      finished.wait();
      capturer.Unhook();
      auto count_forwarded = [](int vk) {
        int count = 0;
        for (const auto& ev : mock::forwarded) {
          if (ev.key_code == vk) ++count;
        }
        return count;
      };
      mock::Expect(count_forwarded('A') == 0, "'A' must not forward to remote");
      mock::Expect(count_forwarded('E') == 0, "AltGr 'E' must not forward to remote");
      mock::Expect(count_forwarded('C') == 2, "Ctrl+C must forward down+up to remote");
      mock::Expect(count_forwarded(VK_RETURN) == 2, "Enter must forward when non-composing");
      mock::Expect(count_forwarded(VK_LEFT) == 2, "Left arrow must forward when non-composing");
      mock::Expect(count_forwarded(VK_F5) == 2, "F5 must forward when non-composing");
      mock::Expect(!mock::windows_down[VK_LSHIFT] &&
                       !mock::windows_down[VK_LCONTROL] &&
                       !mock::windows_down[VK_RMENU],
                   "all local modifiers must be released");
    }
    ++scenarios;
  }

  // Scenario B: Composing local IME passes candidate keys locally and keeps
  // key-up ownership local even when composing ends before key-up.
  {
    mock::Reset(VK_SPACE, "local_ime_composing_and_transition");
    crossdesk::PlatformKeyboardCapturer capturer;
    capturer.SetLocalImeEnabled(true);
    capturer.SetLocalImeComposing(true);
    mock::steps.push_back([&capturer](MSG&) {
      mock::Event(VK_DOWN, true, mock::stream, false);
      mock::Event(VK_DOWN, false, mock::stream, false);
      mock::Event(VK_PRIOR, true, mock::stream, false);
      mock::Event(VK_PRIOR, false, mock::stream, false);
      // Shift pressed while composing, released after composing ends -> stays local.
      mock::Event(VK_LSHIFT, true, mock::stream, false);
      // Enter commits candidate and clears composing before key-up.
      mock::Event(VK_RETURN, true, mock::stream, false);
      capturer.SetLocalImeComposing(false);
      mock::Event(VK_RETURN, false, mock::stream, false);
      mock::Event(VK_LSHIFT, false, mock::stream, false);
      // Ctrl+V while composing still reaches remote.
      capturer.SetLocalImeComposing(true);
      mock::Event(VK_LCONTROL, true, mock::stream, false, false, 100);
      mock::Event('V', true, mock::stream, true, false, 105);
      mock::Event('V', false, mock::stream, true, false, 110);
      mock::Event(VK_LCONTROL, false, mock::stream, false, false, 115);
    });
    auto finished = mock::finished.get_future();
    const int result = capturer.Hook(&mock::Forward, nullptr);
    mock::Expect(result == 0, "capture must start");
    if (result == 0) {
      finished.wait();
      capturer.Unhook();
      auto count_forwarded = [](int vk) {
        int count = 0;
        for (const auto& ev : mock::forwarded) {
          if (ev.key_code == vk) ++count;
        }
        return count;
      };
      mock::Expect(count_forwarded(VK_DOWN) == 0, "Down while composing must stay local");
      mock::Expect(count_forwarded(VK_PRIOR) == 0, "PageUp while composing must stay local");
      mock::Expect(count_forwarded(VK_RETURN) == 0,
                   "Enter commit and its post-composition release must stay local");
      mock::Expect(count_forwarded(VK_LSHIFT) == 0,
                   "Shift during composition and its post-composition release must stay local");
      mock::Expect(count_forwarded('V') == 2, "Ctrl+V while composing must forward to remote");
    }
    ++scenarios;
  }

  return scenarios;
}

}  // namespace

int main() {
  int scenarios = 0;
  for (const int key : {VK_LCONTROL, VK_RCONTROL, VK_LSHIFT, VK_RSHIFT,
                        VK_LMENU, VK_RMENU, VK_LWIN, VK_RWIN}) {
    mock::Reset(key, "captured press and release");
    mock::steps.push_back([=](MSG&) {
      const bool exclusive = key != VK_LCONTROL && key != VK_RCONTROL;
      mock::Event(key, true, mock::stream, exclusive);
      mock::Event(key, false, mock::stream, exclusive);
    });
    Run(key);
    ++scenarios;

    for (bool leave : {false, true}) {
      mock::Reset(key, leave ? "focus changes during startup" : "inherited press");
      mock::windows_down[key] = true;
      mock::leave_during_install = leave;
      mock::steps.push_back([=](MSG&) {
        if (leave) mock::Expect(mock::forwarded.empty(),
                               "startup must not forward background modifiers");
        mock::Event(key, false, mock::stream, false, true);
      });
      Run(key);
      ++scenarios;
    }

    for (bool background : {false, true}) {
      // 0: normal renewal, 1: raw input resumed, 2: hook silently expired.
      for (int recovery = 0; recovery < 3; ++recovery) {
        mock::Reset(key, std::string(background ? "background" : "foreground") +
                            " renewal=" + std::to_string(recovery));
        if (!background) mock::windows_down[key] = true;
        mock::steps.push_back([=](MSG& message) {
          if (background) mock::Event(key, true, mock::local, false);
          mock::raw_registered = recovery == 1;
          mock::old_hook_expired = recovery == 2;
          message.message = WM_TIMER;
          message.wParam = 1;
        });
        mock::steps.push_back([=](MSG&) {
          if (background) mock::Expect(mock::forwarded.empty(),
                                       "recovery must not forward background modifiers");
          mock::Event(key, false, mock::stream, false, true);
        });
        Run(key);
        ++scenarios;
      }
    }

    mock::Reset(key, "press missed while hook was unavailable");
    mock::steps.push_back([=](MSG& message) {
      mock::foreground = mock::local;
      mock::windows_down[key] = true;
      mock::old_hook_expired = true;
      message.message = WM_TIMER;
      message.wParam = 1;
    });
    mock::steps.push_back([=](MSG&) {
      mock::Expect(mock::forwarded.empty(),
                   "recovered background press must not be forwarded yet");
      mock::Event(key, false, mock::stream, false);
    });
    Run(key);
    ++scenarios;
  }
  scenarios += TestLocalImePredicate();
  scenarios += TestLocalImeHookRouting();
  std::cout << scenarios << " keyboard capture scenarios: "
            << (mock::ok ? "PASS" : "FAIL") << '\n';
  return mock::ok ? 0 : 1;
}
