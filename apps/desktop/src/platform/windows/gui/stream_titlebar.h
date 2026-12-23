/*
 * @Author: DI JUNKUN
 * @Date: 2026-12-06
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _STREAM_TITLEBAR_H_
#define _STREAM_TITLEBAR_H_

#include <windows.h>

#include <functional>
#include <string>

#include <slint.h>

namespace crossdesk {

enum class WindowsStreamMove { Idle, Active, Moved, Resized };

template <typename Window>
WindowsStreamMove PollWindowsStreamMove(const slint::ComponentHandle<Window>& stream,
                                        bool consume_finished = true);

template <typename Window>
void InitializeWindowsStreamTitlebar(const slint::ComponentHandle<Window>& stream);

template <typename Window>
void ConfigureWindowsNativeTitlebar(const slint::ComponentHandle<Window>& window);

template <typename Window>
bool ConfigureWindowsStreamTitlebar(const slint::ComponentHandle<Window>& stream);

template <typename Window>
bool SetWindowsStreamSeamless(const slint::ComponentHandle<Window>& stream,
                              bool enabled);

// Records the visible floating-ball hit rectangle (with 4px logical tolerance)
// to exempt from WM_NCHITTEST resize strips in seamless mode. Coordinates are
// client logical pixels when |logical_coords| is true (default), or physical
// client pixels when false. An empty rect clears the exemption.
void SetSeamlessFloatingBallRect(HWND window, float left, float top,
                                 float right, float bottom,
                                 bool logical_coords = true);
void ClearSeamlessFloatingBallRect(HWND window);

template <typename Window>
void SetSeamlessFloatingBallRect(const slint::ComponentHandle<Window>& stream,
                                 float left, float top,
                                 float right, float bottom,
                                 bool logical_coords = true);

// Dynamic imm32.dll Local IME composition & commit bridge on a stream HWND.
using LocalImeTextCommitCallback = std::function<void(const std::string&)>;
using LocalImeComposingChangedCallback = std::function<void(bool)>;

void SetLocalImeConfig(HWND window, bool enabled,
                       LocalImeTextCommitCallback text_commit_cb,
                       LocalImeComposingChangedCallback composing_changed_cb);
void SetLocalImeAnchorPoint(HWND window, int x, int y);
void CancelLocalImeComposition(HWND window);

}  // namespace crossdesk

#endif
