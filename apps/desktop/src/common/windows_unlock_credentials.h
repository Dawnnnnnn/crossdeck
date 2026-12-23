/*
 * @Author: DI JUNKUN
 * @Date: 2026-12-06
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _WINDOWS_UNLOCK_CREDENTIALS_H_
#define _WINDOWS_UNLOCK_CREDENTIALS_H_

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

#include "credential_store.h"

namespace crossdesk::unlock {
using credential_store::Secret;

inline constexpr char kPasswordMode[] = "password";
inline constexpr char kPinMode[] = "pin";

inline bool IsValidMode(std::string_view mode) {
  return mode.empty() || mode == kPasswordMode || mode == kPinMode;
}

inline std::string NormalizeMode(std::string_view mode) {
  return mode == kPinMode ? std::string(kPinMode) : std::string(kPasswordMode);
}

struct Password : Secret {
  // An empty editor, a missing item and a failed vault read never imply a blank password.
  bool blank = false;
  std::string mode = kPasswordMode;
  bool IsPin() const { return mode == kPinMode; }
  bool HasValue() const { return blank || !text.empty(); }
  bool Valid() const {
    if (!IsValidMode(mode)) return false;
    if (IsPin()) {
      if (blank || text.empty() || text.size() > 512) return false;
      for (unsigned char ch : text) {
        if (ch < 0x20 || ch == 0x7F) return false;
      }
      return true;
    }
    return blank == text.empty() && text.size() <= 1024 && text.find('\0') == std::string::npos;
  }
};
struct SavedPassword {
  Password password;
  std::string history, target;
  uint64_t revision = 0;
  bool confirm = false;
  std::string Mode() const { return NormalizeMode(password.mode); }
};
bool VaultAvailable();
// The caller supplies the account target derived from the signed lock offer.
std::shared_ptr<SavedPassword> LookupPassword(const std::string& history, const std::string& target,
                                              bool allow_blank, bool allow_pin = true);
std::shared_ptr<SavedPassword> LookupPasswordForMode(const std::string& history,
                                                     const std::string& target, bool allow_blank,
                                                     std::string_view mode);
bool IsCurrent(const SavedPassword& saved);
bool FinishPassword(const SavedPassword& saved, bool accepted, const Password* remember);
bool EditPassword(const std::string& history, const Password& value);
bool ForgetPassword(const std::string& history);
bool ForgetPassword(const std::string& history, std::string_view mode);
}  // namespace crossdesk::unlock

#endif
