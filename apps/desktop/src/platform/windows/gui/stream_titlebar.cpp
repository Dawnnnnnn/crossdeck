#include "stream_titlebar.h"

#include <windows.h>
#include <windowsx.h>
#include <commctrl.h>
#include <dwmapi.h>
#include <imm.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "ui/ui_theme.h"

#ifndef DWMWA_BORDER_COLOR
#define DWMWA_BORDER_COLOR 34
#endif
#ifndef DWMWA_COLOR_NONE
#define DWMWA_COLOR_NONE 0xFFFFFFFEu
#endif
#ifndef DWMWA_COLOR_DEFAULT
#define DWMWA_COLOR_DEFAULT 0xFFFFFFFFu
#endif
#ifndef IACE_DEFAULT
#define IACE_DEFAULT 0x0010u
#endif

namespace crossdesk {
namespace {
constexpr wchar_t kPersonalize[] =
    L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize";
constexpr UINT_PTR kTitlebarSubclassId = 1;
constexpr UINT_PTR kLocalImeSubclassId = 2;
constexpr ULONGLONG kImeCharDedupeWindowMs = 200;

struct SeamlessFloatingBallRect {
  float left = 0.0f;
  float top = 0.0f;
  float right = 0.0f;
  float bottom = 0.0f;
  bool logical_coords = true;
};

struct SeamlessFloatingBallRegistry {
  std::mutex mutex;
  std::unordered_map<HWND, SeamlessFloatingBallRect> rects;
};

SeamlessFloatingBallRegistry& GetSeamlessFloatingBallRegistry() {
  static SeamlessFloatingBallRegistry registry;
  return registry;
}

void EraseSeamlessFloatingBallRect(HWND window) {
  if (!window) return;
  auto& registry = GetSeamlessFloatingBallRegistry();
  std::lock_guard<std::mutex> lock(registry.mutex);
  registry.rects.erase(window);
}

bool HitSeamlessFloatingBall(HWND window, POINT point, float scale) {
  SeamlessFloatingBallRect rect{};
  {
    auto& registry = GetSeamlessFloatingBallRegistry();
    std::lock_guard<std::mutex> lock(registry.mutex);
    const auto it = registry.rects.find(window);
    if (it == registry.rects.end()) return false;
    rect = it->second;
  }
  constexpr float kToleranceLogical = 4.0f;
  const float mult = rect.logical_coords ? scale : 1.0f;
  const int pad = static_cast<int>(std::ceil(kToleranceLogical * scale));
  const int r_left = static_cast<int>(std::floor(rect.left * mult)) - pad;
  const int r_top = static_cast<int>(std::floor(rect.top * mult)) - pad;
  const int r_right = static_cast<int>(std::ceil(rect.right * mult)) + pad;
  const int r_bottom = static_cast<int>(std::ceil(rect.bottom * mult)) + pad;
  return point.x >= r_left && point.x < r_right &&
         point.y >= r_top && point.y < r_bottom;
}

struct Imm32Api {
  using ImmGetContextFn = HIMC(WINAPI*)(HWND);
  using ImmReleaseContextFn = BOOL(WINAPI*)(HWND, HIMC);
  using ImmGetCompositionStringWFn = LONG(WINAPI*)(HIMC, DWORD, LPVOID, DWORD);
  using ImmSetCompositionWindowFn = BOOL(WINAPI*)(HIMC, LPCOMPOSITIONFORM);
  using ImmSetCandidateWindowFn = BOOL(WINAPI*)(HIMC, LPCANDIDATEFORM);
  using ImmNotifyIMEFn = BOOL(WINAPI*)(HIMC, DWORD, DWORD, DWORD);
  using ImmAssociateContextExFn = BOOL(WINAPI*)(HWND, HIMC, DWORD);

  HMODULE module = nullptr;
  ImmGetContextFn get_context = nullptr;
  ImmReleaseContextFn release_context = nullptr;
  ImmGetCompositionStringWFn get_composition_string_w = nullptr;
  ImmSetCompositionWindowFn set_composition_window = nullptr;
  ImmSetCandidateWindowFn set_candidate_window = nullptr;
  ImmNotifyIMEFn notify_ime = nullptr;
  ImmAssociateContextExFn associate_context_ex = nullptr;

  Imm32Api() {
    module = GetModuleHandleW(L"imm32.dll");
    if (!module) module = LoadLibraryW(L"imm32.dll");
    if (!module) return;
    get_context = reinterpret_cast<ImmGetContextFn>(
        GetProcAddress(module, "ImmGetContext"));
    release_context = reinterpret_cast<ImmReleaseContextFn>(
        GetProcAddress(module, "ImmReleaseContext"));
    get_composition_string_w = reinterpret_cast<ImmGetCompositionStringWFn>(
        GetProcAddress(module, "ImmGetCompositionStringW"));
    set_composition_window = reinterpret_cast<ImmSetCompositionWindowFn>(
        GetProcAddress(module, "ImmSetCompositionWindow"));
    set_candidate_window = reinterpret_cast<ImmSetCandidateWindowFn>(
        GetProcAddress(module, "ImmSetCandidateWindow"));
    notify_ime = reinterpret_cast<ImmNotifyIMEFn>(
        GetProcAddress(module, "ImmNotifyIME"));
    associate_context_ex = reinterpret_cast<ImmAssociateContextExFn>(
        GetProcAddress(module, "ImmAssociateContextEx"));
  }

  bool ready() const {
    return get_context != nullptr && release_context != nullptr &&
           get_composition_string_w != nullptr;
  }
};

const Imm32Api& GetImm32Api() {
  static const Imm32Api api;
  return api;
}

bool IsUtf16HighSurrogate(wchar_t ch) {
  const uint16_t code = static_cast<uint16_t>(ch);
  return code >= 0xD800u && code <= 0xDBFFu;
}

bool IsUtf16LowSurrogate(wchar_t ch) {
  const uint16_t code = static_cast<uint16_t>(ch);
  return code >= 0xDC00u && code <= 0xDFFFu;
}

std::string Utf16ToUtf8(const wchar_t* data, int count) {
  if (!data || count <= 0) return {};
  const int bytes = WideCharToMultiByte(
      CP_UTF8, 0, data, count, nullptr, 0, nullptr, nullptr);
  if (bytes <= 0) return {};
  std::string out(static_cast<std::size_t>(bytes), '\0');
  if (WideCharToMultiByte(CP_UTF8, 0, data, count, out.data(), bytes,
                          nullptr, nullptr) <= 0) {
    return {};
  }
  return out;
}

struct LocalImeState {
  bool enabled = false;
  bool composing = false;
  bool has_anchor = false;
  bool associated_default_context = false;
  int anchor_x = 0;
  int anchor_y = 0;
  wchar_t pending_high_surrogate = 0;
  ULONGLONG last_result_tick = 0;
  std::deque<wchar_t> pending_result_utf16;
  LocalImeTextCommitCallback text_commit_cb;
  LocalImeComposingChangedCallback composing_changed_cb;
};

void EnsureLocalImeContextAssociated(HWND window, LocalImeState& state) {
  const auto& api = GetImm32Api();
  if (!api.ready()) return;
  if (HIMC himc = api.get_context(window)) {
    api.release_context(window, himc);
    return;
  }
  if (api.associate_context_ex &&
      api.associate_context_ex(window, nullptr, IACE_DEFAULT)) {
    state.associated_default_context = true;
  }
}

void ApplyLocalImeAnchorToHimc(HWND window, const LocalImeState& state,
                               HIMC himc) {
  if (!himc) return;
  const auto& api = GetImm32Api();
  if (!api.set_composition_window && !api.set_candidate_window) return;
  RECT client{};
  if (!GetClientRect(window, &client)) return;
  const int client_w = (std::max)(1, static_cast<int>(client.right - client.left));
  const int client_h = (std::max)(1, static_cast<int>(client.bottom - client.top));
  const int base_x = state.has_anchor ? state.anchor_x : client_w / 2;
  const int base_y = state.has_anchor ? state.anchor_y : client_h / 2;
  const UINT dpi = GetDpiForWindow(window);
  const int y_offset =
      dpi > 0 ? static_cast<int>(std::lround(18.0 * static_cast<double>(dpi) / 96.0))
              : 18;
  const int margin_x = (std::min)(16, client_w / 4);
  const int margin_y = (std::min)(16, client_h / 4);
  const int max_x = (std::max)(margin_x, client_w - margin_x - 1);
  const int max_y = (std::max)(margin_y, client_h - margin_y - 1);
  const int clamped_x = (std::clamp)(base_x, margin_x, max_x);
  const int clamped_y = (std::clamp)(base_y + y_offset, margin_y, max_y);

  if (api.set_composition_window) {
    COMPOSITIONFORM comp{};
    comp.dwStyle = CFS_POINT;
    comp.ptCurrentPos.x = clamped_x;
    comp.ptCurrentPos.y = clamped_y;
    api.set_composition_window(himc, &comp);
  }
  if (api.set_candidate_window) {
    CANDIDATEFORM cand{};
    cand.dwIndex = 0;
    cand.dwStyle = CFS_CANDIDATEPOS;
    cand.ptCurrentPos.x = clamped_x;
    cand.ptCurrentPos.y = clamped_y;
    api.set_candidate_window(himc, &cand);
  }
}

void ApplyLocalImeAnchor(HWND window, const LocalImeState& state) {
  const auto& api = GetImm32Api();
  if (!api.ready()) return;
  HIMC himc = api.get_context(window);
  if (!himc) return;
  ApplyLocalImeAnchorToHimc(window, state, himc);
  api.release_context(window, himc);
}

bool ConsumeDuplicateImeUtf16(LocalImeState& state, wchar_t ch) {
  if (state.pending_result_utf16.empty()) return false;
  if (GetTickCount64() - state.last_result_tick > kImeCharDedupeWindowMs) {
    state.pending_result_utf16.clear();
    return false;
  }
  if (state.pending_result_utf16.front() == ch) {
    state.pending_result_utf16.pop_front();
    return true;
  }
  state.pending_result_utf16.clear();
  return false;
}

void NotifyLocalImeComposing(LocalImeState& state, bool composing) {
  if (state.composing == composing) return;
  state.composing = composing;
  auto cb = state.composing_changed_cb;
  if (cb) cb(composing);
}

void CommitLocalImeUtf16Char(LocalImeState& state, wchar_t ch) {
  if (IsUtf16HighSurrogate(ch)) {
    state.pending_high_surrogate = ch;
    return;
  }
  std::string utf8;
  if (IsUtf16LowSurrogate(ch)) {
    if (state.pending_high_surrogate == 0) return;
    const wchar_t pair[2] = {state.pending_high_surrogate, ch};
    state.pending_high_surrogate = 0;
    utf8 = Utf16ToUtf8(pair, 2);
  } else {
    state.pending_high_surrogate = 0;
    utf8 = Utf16ToUtf8(&ch, 1);
  }
  if (utf8.empty()) return;
  auto cb = state.text_commit_cb;
  if (cb) cb(utf8);
}

void CancelLocalImeState(HWND window, LocalImeState& state) {
  const auto& api = GetImm32Api();
  if (api.ready() && api.notify_ime) {
    if (HIMC himc = api.get_context(window)) {
      api.notify_ime(himc, NI_COMPOSITIONSTR, CPS_CANCEL, 0);
      api.release_context(window, himc);
    }
  }
  state.pending_high_surrogate = 0;
  state.pending_result_utf16.clear();
  NotifyLocalImeComposing(state, false);
}

LRESULT CALLBACK LocalImeSubclassProc(HWND window, UINT message, WPARAM wparam,
                                      LPARAM lparam, UINT_PTR id,
                                      DWORD_PTR data) {
  auto* state = reinterpret_cast<LocalImeState*>(data);
  if (message == WM_NCDESTROY) {
    EraseSeamlessFloatingBallRect(window);
    RemoveWindowSubclass(window, LocalImeSubclassProc, id);
    delete state;
    return DefSubclassProc(window, message, wparam, lparam);
  }
  if (!state) return DefSubclassProc(window, message, wparam, lparam);

  if (message == WM_LBUTTONDOWN) {
    state->anchor_x = GET_X_LPARAM(lparam);
    state->anchor_y = GET_Y_LPARAM(lparam);
    state->has_anchor = true;
    return DefSubclassProc(window, message, wparam, lparam);
  }

  if (message == WM_KILLFOCUS) {
    CancelLocalImeState(window, *state);
    return DefSubclassProc(window, message, wparam, lparam);
  }

  if (!state->enabled) {
    return DefSubclassProc(window, message, wparam, lparam);
  }

  switch (message) {
    case WM_SETFOCUS:
      EnsureLocalImeContextAssociated(window, *state);
      return DefSubclassProc(window, message, wparam, lparam);

    case WM_IME_SETCONTEXT:
      EnsureLocalImeContextAssociated(window, *state);
      return DefWindowProcW(window, message, wparam, lparam);

    case WM_IME_STARTCOMPOSITION: {
      state->pending_high_surrogate = 0;
      NotifyLocalImeComposing(*state, true);
      DWORD_PTR current = 0;
      if (GetWindowSubclass(window, LocalImeSubclassProc, id, &current) &&
          current == data) {
        ApplyLocalImeAnchor(window, *state);
      }
      return DefWindowProcW(window, message, wparam, lparam);
    }

    case WM_IME_NOTIFY:
      if (wparam == IMN_OPENCANDIDATE || wparam == IMN_CHANGECANDIDATE) {
        ApplyLocalImeAnchor(window, *state);
      }
      return DefWindowProcW(window, message, wparam, lparam);

    case WM_IME_COMPOSITION: {
      const auto& api = GetImm32Api();
      LPARAM remaining = lparam;
      if (api.ready()) {
        if (HIMC himc = api.get_context(window)) {
          ApplyLocalImeAnchorToHimc(window, *state, himc);
          if ((lparam & GCS_RESULTSTR) != 0) {
            const LONG bytes = api.get_composition_string_w(
                himc, GCS_RESULTSTR, nullptr, 0);
            if (bytes > 0 && bytes <= 65536) {
              const std::size_t wchar_count =
                  static_cast<std::size_t>(bytes) / sizeof(wchar_t);
              std::vector<wchar_t> buffer(wchar_count, L'\0');
              const LONG copied = api.get_composition_string_w(
                  himc, GCS_RESULTSTR, buffer.data(),
                  static_cast<DWORD>(wchar_count * sizeof(wchar_t)));
              if (copied > 0) {
                std::size_t actual = (std::min)(
                    wchar_count,
                    static_cast<std::size_t>(copied) / sizeof(wchar_t));
                while (actual > 0 && buffer[actual - 1] == L'\0') --actual;
                if (actual > 0) {
                  state->pending_high_surrogate = 0;
                  state->pending_result_utf16.clear();
                  for (std::size_t i = 0; i < actual; ++i) {
                    state->pending_result_utf16.push_back(buffer[i]);
                  }
                  state->last_result_tick = GetTickCount64();
                  const std::string utf8 =
                      Utf16ToUtf8(buffer.data(), static_cast<int>(actual));
                  api.release_context(window, himc);
                  himc = nullptr;
                  if (!utf8.empty()) {
                    auto cb = state->text_commit_cb;
                    if (cb) cb(utf8);
                  }
                }
              }
            }
            remaining = static_cast<LPARAM>(
                static_cast<uintptr_t>(remaining) &
                ~static_cast<uintptr_t>(GCS_RESULTSTR));
          }
          if (himc) api.release_context(window, himc);
        }
      }
      if (remaining == 0) return 0;
      return DefWindowProcW(window, message, wparam, remaining);
    }

    case WM_IME_ENDCOMPOSITION:
      state->pending_high_surrogate = 0;
      NotifyLocalImeComposing(*state, false);
      return DefWindowProcW(window, message, wparam, lparam);

    case WM_IME_CHAR: {
      if (wparam < 0x20 || wparam == 0x7F) return 0;
      const wchar_t ch = static_cast<wchar_t>(wparam & 0xFFFFu);
      if (ConsumeDuplicateImeUtf16(*state, ch)) return 0;
      CommitLocalImeUtf16Char(*state, ch);
      return 0;
    }

    case WM_CHAR: {
      if (wparam < 0x20 || wparam == 0x7F) {
        state->pending_high_surrogate = 0;
        return DefSubclassProc(window, message, wparam, lparam);
      }
      const wchar_t ch = static_cast<wchar_t>(wparam & 0xFFFFu);
      if (ConsumeDuplicateImeUtf16(*state, ch)) return 0;
      CommitLocalImeUtf16Char(*state, ch);
      return 0;
    }

    default:
      break;
  }

  return DefSubclassProc(window, message, wparam, lparam);
}

LocalImeState* EnsureLocalImeSubclass(HWND window) {
  if (!window || !IsWindow(window)) return nullptr;
  DWORD_PTR data = 0;
  if (GetWindowSubclass(window, LocalImeSubclassProc, kLocalImeSubclassId, &data) &&
      data != 0) {
    return reinterpret_cast<LocalImeState*>(data);
  }
  auto state = std::make_unique<LocalImeState>();
  auto* raw = state.get();
  if (!SetWindowSubclass(window, LocalImeSubclassProc, kLocalImeSubclassId,
                         reinterpret_cast<DWORD_PTR>(raw))) {
    return nullptr;
  }
  state.release();
  return raw;
}

std::optional<DWORD> ReadSetting(const wchar_t* key, const wchar_t* name) {
  DWORD value = 0;
  DWORD size = sizeof(value);
  if (RegGetValueW(HKEY_CURRENT_USER, key, name, RRF_RT_REG_DWORD, nullptr,
                   &value, &size) != ERROR_SUCCESS) return std::nullopt;
  return value;
}

slint::Color ToColor(COLORREF color) {
  return slint::Color::from_rgb_uint8(GetRValue(color), GetGValue(color), GetBValue(color));
}

bool HighContrastEnabled() {
  HIGHCONTRASTW contrast{sizeof(contrast)};
  return SystemParametersInfoW(SPI_GETHIGHCONTRAST, sizeof(contrast),
      &contrast, 0) && (contrast.dwFlags & HCF_HIGHCONTRASTON);
}

bool ApplyCaptionAppearance(HWND window, ui_theme::ColorScheme scheme, bool high_contrast) {
  const BOOL dark = !high_contrast && (scheme == ui_theme::ColorScheme::Dark ||
      (scheme == ui_theme::ColorScheme::Unknown && ReadSetting(kPersonalize, L"AppsUseLightTheme").value_or(1) == 0));
  DwmSetWindowAttribute(window, DWMWA_USE_IMMERSIVE_DARK_MODE, &dark, sizeof(dark));
  return dark;
}

void ApplySeamlessBorderColor(HWND window, bool seamless) {
  // Windows 11 (22000+) supports DWMWA_BORDER_COLOR to suppress the 1px outer
  // border while keeping native shadow and rounded corners. Older Windows 10
  // builds safely ignore the attribute with an error HRESULT.
  const COLORREF color = seamless ? DWMWA_COLOR_NONE : DWMWA_COLOR_DEFAULT;
  DwmSetWindowAttribute(window, DWMWA_BORDER_COLOR, &color, sizeof(color));
}

// Winit can restore the system appearance when Windows broadcasts a theme
// change. Reapply a manual choice after the native window handles the message.
LRESULT CALLBACK NativeCaptionProc(HWND window, UINT message, WPARAM wparam,
                                   LPARAM lparam, UINT_PTR id, DWORD_PTR) {
  if (message == WM_NCDESTROY) RemoveWindowSubclass(window, NativeCaptionProc, id);
  const auto result = DefSubclassProc(window, message, wparam, lparam);
  if (message == WM_SETTINGCHANGE || message == WM_THEMECHANGED || message == WM_SYSCOLORCHANGE) {
    DWORD_PTR data = 0;
    if (GetWindowSubclass(window, NativeCaptionProc, id, &data))
      ApplyCaptionAppearance(window, static_cast<ui_theme::ColorScheme>(data), HighContrastEnabled());
  }
  return result;
}

void ApplyTitlebarTheme(HWND window, const auto& stream, bool multiple_displays) {
  const auto& theme = stream.template global<ui::WindowsTitlebarTheme>();
  const bool high_contrast = HighContrastEnabled();
  theme.set_high_contrast(high_contrast);
  const auto scheme = stream.template global<ui::UiTheme>().get_color_scheme();
  const bool dark = ApplyCaptionAppearance(window, scheme, high_contrast);
  const COLORREF background = multiple_displays
      ? (dark ? RGB(29, 31, 36) : RGB(237, 240, 245))
      : (dark ? RGB(35, 36, 39) : RGB(255, 255, 255));
  if (high_contrast) {
    theme.set_active_background(ToColor(GetSysColor(COLOR_ACTIVECAPTION)));
    theme.set_active_text(ToColor(GetSysColor(COLOR_CAPTIONTEXT)));
    theme.set_inactive_background(ToColor(GetSysColor(COLOR_INACTIVECAPTION)));
    theme.set_inactive_text(ToColor(GetSysColor(COLOR_INACTIVECAPTIONTEXT)));
    theme.set_highlight(ToColor(GetSysColor(COLOR_HIGHLIGHT)));
    theme.set_highlight_text(ToColor(GetSysColor(COLOR_HIGHLIGHTTEXT)));
    return;
  }
  const COLORREF text = multiple_displays
      ? (dark ? RGB(193, 198, 208) : RGB(72, 81, 95))
      : (dark ? RGB(236, 237, 239) : RGB(0, 0, 0));
  theme.set_active_background(ToColor(background));
  theme.set_inactive_background(ToColor(background));
  theme.set_active_text(ToColor(text));
  theme.set_inactive_text(ToColor(dark ? RGB(178, 181, 189) : RGB(102, 102, 102)));
}

template <typename Window>
struct Titlebar {
  slint::ComponentWeakHandle<Window> stream;
  WindowsStreamMove move = WindowsStreamMove::Idle;
  bool resizing = false;
  bool changing_dpi = false;
  int height = 0;
  UINT dpi = 0;
  DWORD frame_style = 0;
  std::optional<ui_theme::ColorScheme> color_scheme;
  bool multiple_displays = false;
  bool seamless = false;
};

WindowsStreamMove NativeMoveState(HWND window) {
  GUITHREADINFO info{sizeof(info)};
  if (GetGUIThreadInfo(GetCurrentThreadId(), &info) && info.hwndMoveSize == window)
    return WindowsStreamMove::Active;
  return WindowsStreamMove::Idle;
}

bool SetCaptionFrame(HWND window) {
  // Keep the native sizing frame and let Slint paint the full caption. DWM
  // can report valid button bounds while leaving the OpenGL surface blank.
  const DWORD style = GetWindowLongW(window, GWL_STYLE) & ~WS_CAPTION;
  const DWORD ex_style = GetWindowLongW(window, GWL_EXSTYLE);
  RECT bounds{};
  UINT flags = SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED;
  if (IsZoomed(window) || IsIconic(window)) {
    flags |= SWP_NOSIZE;
  } else if (!GetClientRect(window, &bounds) ||
             !AdjustWindowRectExForDpi(&bounds, style, FALSE, ex_style, GetDpiForWindow(window))) {
    return false;
  } else {
    bounds.top = 0;  // WM_NCCALCSIZE extends the client through the top sizing border.
  }
  SetLastError(ERROR_SUCCESS);
  if (!SetWindowLongW(window, GWL_STYLE, style) && GetLastError()) return false;
  return SetWindowPos(window, nullptr, 0, 0, bounds.right - bounds.left,
                      bounds.bottom - bounds.top, flags);
}

// Without WS_CAPTION, Windows maximizes over the taskbar. Size the outer
// frame around the work area, including when winit restores it from fullscreen.
void FitMaximizedFrame(HWND window, DWORD style, WINDOWPOS& pos) {
  if (pos.flags & SWP_NOSIZE) return;
  const RECT proposed{pos.x, pos.y, pos.x + pos.cx, pos.y + pos.cy};
  const auto monitor = pos.flags & SWP_NOMOVE
      ? MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST)
      : MonitorFromRect(&proposed, MONITOR_DEFAULTTONEAREST);
  MONITORINFO info{sizeof(info)};
  if (!GetMonitorInfoW(monitor, &info)) return;
  RECT bounds = info.rcWork;
  if (!AdjustWindowRectExForDpi(&bounds, style, FALSE, GetWindowLongW(window, GWL_EXSTYLE),
                                GetDpiForWindow(window))) return;
  pos.flags &= ~SWP_NOMOVE;
  pos.x = bounds.left;
  pos.y = bounds.top;
  pos.cx = bounds.right - bounds.left;
  pos.cy = bounds.bottom - bounds.top;
}

bool UpdateFrame(HWND window, const auto& stream, auto& bar) {
  if (IsIconic(window)) return true;
  const DWORD style = GetWindowLongW(window, GWL_STYLE);
  const DWORD frame_style = style & (WS_THICKFRAME | WS_MAXIMIZE);
  const UINT dpi = GetDpiForWindow(window);
  if (dpi == bar.dpi && frame_style == bar.frame_style) return true;
  if (bar.seamless) {
    bar.height = 0;
    bar.dpi = dpi;
    bar.frame_style = frame_style;
    stream.set_windows_caption_height(0.0f);
    return true;
  }
  RECT frame{};
  // Use the standard caption height even though Slint draws the titlebar.
  if ((style & WS_THICKFRAME) &&
      !AdjustWindowRectExForDpi(&frame, style | WS_CAPTION, FALSE,
                                GetWindowLongW(window, GWL_EXSTYLE), dpi))
    return false;
  // The client starts at the window top when restored and at the work area
  // when maximized. Match the corresponding standard caption in pixels.
  const int height = -frame.top + (IsZoomed(window) ? frame.left : 0);
  bar.height = height;
  bar.dpi = dpi;
  bar.frame_style = frame_style;
  const float scale = stream.window().scale_factor();
  stream.set_windows_caption_height(height / scale);
  return true;
}

LRESULT HitTest(HWND window, const auto& stream, const auto& bar, LPARAM lparam) {
  POINT point{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
  RECT client{};
  if (!ScreenToClient(window, &point) || !GetClientRect(window, &client) ||
      !PtInRect(&client, point)) return HTNOWHERE;

  const float scale = (std::max)(stream.window().scale_factor(), 1.0f);
  if (bar.seamless) {
    if (!IsZoomed(window)) {
      if (HitSeamlessFloatingBall(window, point, scale)) {
        return HTCLIENT;
      }
      const int border = (std::max)(6, static_cast<int>(std::lround(6.0f * scale)));
      const int top_border =
          (std::clamp)(static_cast<int>(std::lround(4.0f * scale)), 4, 6);
      const bool left = point.x < border;
      const bool right = point.x >= client.right - border;
      const bool top = point.y < top_border;
      const bool bottom = point.y >= client.bottom - border;
      if (top && left) return HTTOPLEFT;
      if (top && right) return HTTOPRIGHT;
      if (bottom && left) return HTBOTTOMLEFT;
      if (bottom && right) return HTBOTTOMRIGHT;
      if (top) return HTTOP;
      if (bottom) return HTBOTTOM;
      if (left) return HTLEFT;
      if (right) return HTRIGHT;
    }
    // Seamless mode intentionally omits HTCAPTION so all interior clicks pass
    // through to the remote application's titlebar and window buttons.
    return HTCLIENT;
  }
  if (!IsZoomed(window)) {
    const int padding = GetSystemMetricsForDpi(SM_CXPADDEDBORDER, bar.dpi);
    const int x = GetSystemMetricsForDpi(SM_CXSIZEFRAME, bar.dpi) + padding;
    const int y = GetSystemMetricsForDpi(SM_CYSIZEFRAME, bar.dpi) + padding;
    const bool left = point.x < x, right = point.x >= client.right - x;
    if (point.y < y) return left ? HTTOPLEFT : right ? HTTOPRIGHT : HTTOP;
  }
  if (point.y < bar.height &&
      point.x >= std::ceil(stream.get_windows_tabs_width() * scale) &&
      point.x < client.right - std::ceil(stream.get_windows_buttons_width() * scale)) return HTCAPTION;
  return HTCLIENT;
}

template <typename Window>
LRESULT CALLBACK TitlebarProc(HWND window, UINT message, WPARAM wparam, LPARAM lparam,
                             UINT_PTR id, DWORD_PTR data) {
  auto* bar = reinterpret_cast<Titlebar<Window>*>(data);
  if (message == WM_NCDESTROY) {
    EraseSeamlessFloatingBallRect(window);
    RemoveWindowSubclass(window, TitlebarProc<Window>, id);
    delete bar;
    return DefSubclassProc(window, message, wparam, lparam);
  }
  const DWORD style = GetWindowLongW(window, GWL_STYLE);
  if (message == WM_STYLECHANGING && static_cast<int>(wparam) == GWL_STYLE) {
    // Winit restores the overlapped window style on exit from fullscreen.
    reinterpret_cast<STYLESTRUCT*>(lparam)->styleNew &= ~WS_CAPTION;
  }
  const bool framed = (style & WS_THICKFRAME) != 0;
  if (message == WM_DPICHANGED && framed && !IsZoomed(window) && !IsIconic(window)) {
    // Winit synchronously moves and resizes the frame inside WM_DPICHANGED.
    const bool previous = std::exchange(bar->changing_dpi, true);
    const auto result = DefSubclassProc(window, message, wparam, lparam);
    DWORD_PTR current = 0;
    if (GetWindowSubclass(window, TitlebarProc<Window>, id, &current) && current == data)
      bar->changing_dpi = previous;
    return result;
  }
  if (framed && message == WM_NCHITTEST && (bar->height > 0 || bar->seamless)) {
    if (auto stream = bar->stream.lock()) {
      const auto hit = HitTest(window, **stream, *bar, lparam);
      if (hit != HTNOWHERE) return hit;
    }
    // The outer resize border belongs to Windows, including beside Close.
    return DefSubclassProc(window, message, wparam, lparam);
  }
  if (framed) {
    if (message == WM_WINDOWPOSCHANGING && !IsIconic(window)) {
      auto& pos = *reinterpret_cast<WINDOWPOS*>(lparam);
      if (IsZoomed(window)) {
        const auto result = DefSubclassProc(window, message, wparam, lparam);
        FitMaximizedFrame(window, style, pos);
        return result;
      }
      // Winit includes both sizing borders in its async client-size requests
      // and DPI moves. Our client extends through the top one (WM_NCCALCSIZE).
      constexpr UINT async_resize = SWP_ASYNCWINDOWPOS | SWP_NOMOVE;
      const bool dpi_move = bar->changing_dpi && !(pos.flags & SWP_NOMOVE);
      RECT frame{};
      if (!(pos.flags & SWP_NOSIZE) && (dpi_move || (pos.flags & async_resize) == async_resize) &&
          AdjustWindowRectExForDpi(&frame, style, FALSE, GetWindowLongW(window, GWL_EXSTYLE),
                                   GetDpiForWindow(window)))
        pos.cy += frame.top;
    }
    if (message == WM_NCCALCSIZE && wparam && !IsIconic(window)) {
      auto& client = reinterpret_cast<NCCALCSIZE_PARAMS*>(lparam)->rgrc[0];
      if (!IsZoomed(window)) {
        // Without WS_CAPTION Windows still paints a strip above the client.
        // Let Slint fill it and keep the other three native sizing borders.
        const LONG top = client.top;
        const auto result = DefSubclassProc(window, message, wparam, lparam);
        client.top = top;
        return result;
      }
      // On fullscreen exit winit asks for the client before resizing the frame.
      MONITORINFO info{sizeof(info)};
      if (GetMonitorInfoW(MonitorFromRect(&client, MONITOR_DEFAULTTONEAREST), &info)) {
        client = info.rcWork;
        return 0;
      }
    }
  } else if (message == WM_NCCALCSIZE && wparam && IsZoomed(window)) {
    // Winit removes the frame for fullscreen but retains the maximized state.
    // Keep the proposed client rect so it also covers the taskbar.
    return 0;
  }
  switch (message) {
    case WM_ENTERSIZEMOVE:
      bar->move = WindowsStreamMove::Active;
      bar->resizing = false;
      // Apply the swap interval with this window's GL context current, even
      // when a static desktop isn't scheduling video frames.
      RedrawWindow(window, nullptr, nullptr, RDW_INTERNALPAINT);
      break;
    case WM_SIZING:
      bar->resizing = true;
      break;
    case WM_EXITSIZEMOVE:
      // Defer placement to the UI tick, after Windows has settled the frame and DPI.
      bar->move = bar->resizing ? WindowsStreamMove::Resized : WindowsStreamMove::Moved;
      RedrawWindow(window, nullptr, nullptr, RDW_INTERNALPAINT);
      break;
    case WM_SETTINGCHANGE:
    case WM_THEMECHANGED:
    case WM_SYSCOLORCHANGE:
    case WM_DWMCOLORIZATIONCOLORCHANGED:
    case WM_DWMCOMPOSITIONCHANGED:
      if (auto stream = bar->stream.lock()) {
        ApplyTitlebarTheme(window, **stream, bar->multiple_displays);
        if (bar->seamless) ApplySeamlessBorderColor(window, true);
        bar->frame_style = ~DWORD{0};
      }
      break;
  }
  return DefSubclassProc(window, message, wparam, lparam);
}

template <typename Window>
void ResetCaptionFrame(HWND window) {
  DWORD_PTR data = 0;
  if (!GetWindowSubclass(window, TitlebarProc<Window>, kTitlebarSubclassId, &data) ||
      !RemoveWindowSubclass(window, TitlebarProc<Window>, kTitlebarSubclassId)) return;
  std::unique_ptr<Titlebar<Window>> bar(reinterpret_cast<Titlebar<Window>*>(data));
  ApplySeamlessBorderColor(window, false);
  SetWindowLongW(window, GWL_STYLE, GetWindowLongW(window, GWL_STYLE) | WS_CAPTION);
  SetWindowPos(window, nullptr, 0, 0, 0, 0,
               SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
}

}  // namespace

template <typename Window>
WindowsStreamMove PollWindowsStreamMove(const slint::ComponentHandle<Window>& stream,
                                        bool consume_finished) {
  const HWND window = stream->window().win32_hwnd();
  if (!window) return WindowsStreamMove::Idle;
  DWORD_PTR data = 0;
  if (!GetWindowSubclass(window, TitlebarProc<Window>, kTitlebarSubclassId, &data))
    return NativeMoveState(window);
  auto& move = reinterpret_cast<Titlebar<Window>*>(data)->move;
  if (!consume_finished || move == WindowsStreamMove::Active) return move;
  return std::exchange(move, WindowsStreamMove::Idle);
}
template WindowsStreamMove PollWindowsStreamMove(const slint::ComponentHandle<ui::StreamWindow>&, bool);
template WindowsStreamMove PollWindowsStreamMove(const slint::ComponentHandle<ui::DisplayWindow>&, bool);

template <typename Window>
void InitializeWindowsStreamTitlebar(const slint::ComponentHandle<Window>& stream) {
  stream->set_windows_titlebar(true);
}
template void InitializeWindowsStreamTitlebar(const slint::ComponentHandle<ui::StreamWindow>&);
template void InitializeWindowsStreamTitlebar(const slint::ComponentHandle<ui::DisplayWindow>&);

template <typename Window>
void ConfigureWindowsNativeTitlebar(const slint::ComponentHandle<Window>& component) {
  const HWND window = component->window().win32_hwnd();
  if (!window) return;
  const auto scheme = component->template global<ui::UiTheme>().get_color_scheme();
  DWORD_PTR previous = 0;
  const bool installed = GetWindowSubclass(window, NativeCaptionProc, kTitlebarSubclassId, &previous);
  if (scheme == ui_theme::ColorScheme::Unknown) {
    if (!installed) return;
    RemoveWindowSubclass(window, NativeCaptionProc, kTitlebarSubclassId);
  } else {
    const auto data = static_cast<DWORD_PTR>(scheme);
    if (installed && previous == data) return;
    SetWindowSubclass(window, NativeCaptionProc, kTitlebarSubclassId, data);
  }
  ApplyCaptionAppearance(window, scheme, HighContrastEnabled());
}

template void ConfigureWindowsNativeTitlebar(const slint::ComponentHandle<ui::MainWindow>&);
template void ConfigureWindowsNativeTitlebar(const slint::ComponentHandle<ui::FileBrowserWindow>&);
template void ConfigureWindowsNativeTitlebar(const slint::ComponentHandle<ui::PortForwardingWindow>&);
template void ConfigureWindowsNativeTitlebar(const slint::ComponentHandle<ui::StreamWindow>&);
template void ConfigureWindowsNativeTitlebar(const slint::ComponentHandle<ui::DisplayWindow>&);

template <typename Window>
bool ConfigureWindowsStreamTitlebar(const slint::ComponentHandle<Window>& stream) {
  const HWND window = stream->window().win32_hwnd();
  if (!window) return false;
  DWORD_PTR data = 0;
  if (!GetWindowSubclass(window, TitlebarProc<Window>, kTitlebarSubclassId, &data)) {
    if (IsIconic(window) || (GetWindowLongW(window, GWL_STYLE) & WS_CAPTION) != WS_CAPTION)
      return true;
    auto bar = std::make_unique<Titlebar<Window>>(slint::ComponentWeakHandle(stream));
    bar->move = NativeMoveState(window);
    data = reinterpret_cast<DWORD_PTR>(bar.get());
    if (!SetWindowSubclass(window, TitlebarProc<Window>, kTitlebarSubclassId, data)) return false;
    bar.release();  // The subclass owns its state until WM_NCDESTROY.
    if (!SetCaptionFrame(window)) {
      ResetCaptionFrame<Window>(window);
      return false;
    }
  }
  auto* bar = reinterpret_cast<Titlebar<Window>*>(data);
  const auto scheme = stream->template global<ui::UiTheme>().get_color_scheme();
  bool multiple_displays = false;
  if constexpr (requires { stream->get_displays(); }) {
    const auto displays = stream->get_displays();
    multiple_displays = displays && displays->row_count() > 1;
  }
  if (bar->color_scheme != scheme || bar->multiple_displays != multiple_displays) {
    bar->color_scheme = scheme;
    bar->multiple_displays = multiple_displays;
    ApplyTitlebarTheme(window, *stream, multiple_displays);
  }
  if (UpdateFrame(window, *stream, *bar)) return true;
  ResetCaptionFrame<Window>(window);
  return false;
}
template bool ConfigureWindowsStreamTitlebar(const slint::ComponentHandle<ui::StreamWindow>&);
template bool ConfigureWindowsStreamTitlebar(const slint::ComponentHandle<ui::DisplayWindow>&);

template <typename Window>
bool SetWindowsStreamSeamless(const slint::ComponentHandle<Window>& stream,
                              bool enabled) {
  const HWND window = stream->window().win32_hwnd();
  if (!window) return false;
  DWORD_PTR data = 0;
  if (!GetWindowSubclass(window, TitlebarProc<Window>, kTitlebarSubclassId, &data)) {
    if (!enabled) {
      ApplySeamlessBorderColor(window, false);
      return true;
    }
    if (!ConfigureWindowsStreamTitlebar(stream) ||
        !GetWindowSubclass(window, TitlebarProc<Window>, kTitlebarSubclassId, &data)) {
      return false;
    }
  }
  auto* bar = reinterpret_cast<Titlebar<Window>*>(data);
  if (bar->seamless == enabled) {
    if (enabled && bar->height != 0) {
      bar->height = 0;
      stream->set_windows_caption_height(0.0f);
    }
    return true;
  }
  bar->seamless = enabled;
  bar->frame_style = ~DWORD{0};
  ApplySeamlessBorderColor(window, enabled);
  const bool ok = UpdateFrame(window, *stream, *bar);
  SetWindowPos(window, nullptr, 0, 0, 0, 0,
               SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE |
                   SWP_FRAMECHANGED);
  return ok;
}
template bool SetWindowsStreamSeamless(const slint::ComponentHandle<ui::StreamWindow>&, bool);
template bool SetWindowsStreamSeamless(const slint::ComponentHandle<ui::DisplayWindow>&, bool);

void SetSeamlessFloatingBallRect(HWND window, float left, float top,
                                 float right, float bottom,
                                 bool logical_coords) {
  if (!window) return;
  if (!std::isfinite(left) || !std::isfinite(top) ||
      !std::isfinite(right) || !std::isfinite(bottom) ||
      right <= left || bottom <= top) {
    EraseSeamlessFloatingBallRect(window);
    return;
  }
  auto& registry = GetSeamlessFloatingBallRegistry();
  std::lock_guard<std::mutex> lock(registry.mutex);
  registry.rects[window] =
      SeamlessFloatingBallRect{left, top, right, bottom, logical_coords};
}

void ClearSeamlessFloatingBallRect(HWND window) {
  EraseSeamlessFloatingBallRect(window);
}

template <typename Window>
void SetSeamlessFloatingBallRect(const slint::ComponentHandle<Window>& stream,
                                 float left, float top,
                                 float right, float bottom,
                                 bool logical_coords) {
  SetSeamlessFloatingBallRect(stream->window().win32_hwnd(), left, top, right,
                              bottom, logical_coords);
}
template void SetSeamlessFloatingBallRect(const slint::ComponentHandle<ui::StreamWindow>&, float, float, float, float, bool);
template void SetSeamlessFloatingBallRect(const slint::ComponentHandle<ui::DisplayWindow>&, float, float, float, float, bool);

void SetLocalImeConfig(HWND window, bool enabled,
                       LocalImeTextCommitCallback text_commit_cb,
                       LocalImeComposingChangedCallback composing_changed_cb) {
  if (!window || !IsWindow(window)) return;
  DWORD_PTR data = 0;
  const bool installed =
      GetWindowSubclass(window, LocalImeSubclassProc, kLocalImeSubclassId, &data) &&
      data != 0;
  if (!enabled && !installed) return;
  auto* state = installed ? reinterpret_cast<LocalImeState*>(data)
                          : EnsureLocalImeSubclass(window);
  if (!state) return;

  if (!enabled) {
    CancelLocalImeState(window, *state);
    state->enabled = false;
    state->text_commit_cb = std::move(text_commit_cb);
    state->composing_changed_cb = std::move(composing_changed_cb);
    if (state->associated_default_context) {
      const auto& api = GetImm32Api();
      if (api.associate_context_ex) {
        api.associate_context_ex(window, nullptr, 0);
      }
      state->associated_default_context = false;
    }
    return;
  }

  state->text_commit_cb = std::move(text_commit_cb);
  state->composing_changed_cb = std::move(composing_changed_cb);
  state->enabled = true;
  EnsureLocalImeContextAssociated(window, *state);
}

void SetLocalImeAnchorPoint(HWND window, int x, int y) {
  auto* state = EnsureLocalImeSubclass(window);
  if (!state) return;
  state->anchor_x = x;
  state->anchor_y = y;
  state->has_anchor = true;
  if (state->enabled && state->composing) {
    ApplyLocalImeAnchor(window, *state);
  }
}

void CancelLocalImeComposition(HWND window) {
  if (!window) return;
  DWORD_PTR data = 0;
  if (!GetWindowSubclass(window, LocalImeSubclassProc, kLocalImeSubclassId, &data) ||
      data == 0) {
    return;
  }
  auto* state = reinterpret_cast<LocalImeState*>(data);
  CancelLocalImeState(window, *state);
}

}  // namespace crossdesk
