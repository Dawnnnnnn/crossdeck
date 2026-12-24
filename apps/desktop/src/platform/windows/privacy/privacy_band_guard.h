/*
 * @Author: DI JUNKUN
 * @Date: 2026-09-10
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _PRIVACY_BAND_GUARD_H_
#define _PRIVACY_BAND_GUARD_H_

#include <Windows.h>

#include <string>
#include <vector>

#include "privacy_band_ipc.h"

namespace crossdesk {

struct PrivacyScreenText;

// Injection-free local topmost privacy cover fallback used when the
// service-launched TokenUIAccess=1 overlay is unavailable (e.g. portable runs
// without CrossDeckService). Creates WS_EX_TOPMOST | WS_EX_TOOLWINDOW |
// WS_EX_NOACTIVATE | WS_EX_LAYERED | WS_EX_TRANSPARENT windows with
// WDA_EXCLUDEFROMCAPTURE directly in-process on the privacy message thread.
// Never copies, spawns, or injects any external system process.
class PrivacyBandGuard {
 public:
  PrivacyBandGuard() = default;
  PrivacyBandGuard(const PrivacyBandGuard&) = delete;
  PrivacyBandGuard& operator=(const PrivacyBandGuard&) = delete;
  ~PrivacyBandGuard();

  static bool Available(std::string& error);
  bool Start(const PrivacyScreenText& text, std::string& error);
  void UpdateCoverStyle(const PrivacyScreenText& text);
  bool Stop(std::string& error);
  bool Healthy(std::string& error);
  bool Windows(std::vector<PrivacyBandWindow>& windows, std::string& error);
  bool stopped() const { return !active_ && windows_.empty(); }
  DWORD process_id() const { return active_ ? GetCurrentProcessId() : 0; }

 private:
  bool Reconcile(std::string& error);
  HWND CreateCoverWindow(const RECT& rect, std::string& error);
  void DestroyAllWindows();
  static LRESULT CALLBACK WindowProc(HWND hwnd, UINT message, WPARAM wp,
                                     LPARAM lp);

  bool active_ = false;
  bool paint_failed_ = false;
  std::string paint_error_;
  ATOM class_atom_ = 0;
  HINSTANCE instance_ = nullptr;
  PrivacyCoverStyle cover_style_ = PrivacyCoverStyle::unlock_hint;
  std::wstring unlock_hint_;
  std::wstring locked_hint_;
  std::vector<PrivacyBandWindow> windows_;
};

}  // namespace crossdesk

#endif  // _PRIVACY_BAND_GUARD_H_
