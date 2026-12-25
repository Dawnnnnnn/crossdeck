/*
 * Copyright (c) 2026 CrossDeck. All Rights Reserved.
 */

#ifndef _PRIVACY_UIACCESS_GUARD_H_
#define _PRIVACY_UIACCESS_GUARD_H_

#include <Windows.h>

#include <string>
#include <vector>

#include "privacy_band_ipc.h"
#include "privacy_uiaccess_protocol.h"

namespace crossdesk {

struct PrivacyScreenText;

// Client-side supervisor for the service-launched, injection-free
// TokenUIAccess=1 privacy overlay (ZBID_UIACCESS = 2).
// Owned by the privacy control thread alongside PrivacyBandGuard (fallback).
class PrivacyUiAccessGuard {
 public:
  PrivacyUiAccessGuard() = default;
  PrivacyUiAccessGuard(const PrivacyUiAccessGuard&) = delete;
  PrivacyUiAccessGuard& operator=(const PrivacyUiAccessGuard&) = delete;
  ~PrivacyUiAccessGuard();

  static bool Available(std::string& error);
  bool Start(const PrivacyScreenText& text, std::string& error);
  void UpdateCoverStyle(const PrivacyScreenText& text);
  bool Stop(std::string& error);
  bool Healthy(std::string& error);
  bool Windows(std::vector<PrivacyBandWindow>& windows, std::string& error);
  DWORD LastSharedError() const;
  bool stopped() const { return !active_ && !shared_ && !mapping_; }
  DWORD process_id() const { return overlay_pid_; }

 private:
  void ReleaseLocalHandles();

  bool active_ = false;
  DWORD overlay_pid_ = 0;
  HANDLE mapping_ = nullptr;
  PrivacyUiAccessShared* shared_ = nullptr;
  PrivacyOverlayTextPayload last_sent_text_{};
  bool has_last_sent_text_ = false;
};

}  // namespace crossdesk

#endif  // _PRIVACY_UIACCESS_GUARD_H_
