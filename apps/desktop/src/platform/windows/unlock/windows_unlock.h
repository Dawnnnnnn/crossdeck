/*
 * @Author: DI JUNKUN
 * @Date: 2026-12-06
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _WINDOWS_UNLOCK_H_
#define _WINDOWS_UNLOCK_H_

#include <windows.h>
#include <wincred.h>

#include <array>
#include <memory>
#include <string>
#include <string_view>

namespace crossdesk::windows_unlock {

inline constexpr wchar_t kProviderId[] = L"{7A4C9E21-5B3F-4D82-8E14-9C6A2F0D3B7E}";
inline constexpr wchar_t kNotifyEvent[] = L"Local\\CrossDeck.Unlock.v1";
inline constexpr ULONGLONG kRequestLifetimeMs = 10000;

struct LockedConsole {
  std::wstring sid;
  DWORD pid = 0;
  bool local_account = false;
};
bool ConsoleLocked();
LockedConsole CurrentLock();
enum class Outcome { pending, accepted, rejected, expired };
struct HostRequest;
std::shared_ptr<HostRequest> Request(const LockedConsole& expected, const std::string& nonce,
                                     std::string_view utf8_password, bool blank);
Outcome Poll(const std::shared_ptr<HostRequest>& request);

struct RequestInfo {
  std::string nonce;
  std::wstring sid, account;
  ULONGLONG expires = 0;
};
RequestInfo PendingRequest();
struct PasswordBuffer {
  std::array<wchar_t, CREDUI_MAX_PASSWORD_LENGTH + 1> text{};
  ~PasswordBuffer() { SecureZeroMemory(text.data(), sizeof(text)); }
};
bool Consume(const RequestInfo& request, PasswordBuffer& password);
void Report(const RequestInfo& request, bool accepted);
std::wstring AccountSid();

class ConsoleUser {
 public:
  ConsoleUser();
  ~ConsoleUser();
  ConsoleUser(const ConsoleUser&) = delete;
  ConsoleUser& operator=(const ConsoleUser&) = delete;
  explicit operator bool() const { return valid_; }

 private:
  bool valid_ = false;
  bool impersonating_ = false;
};

}  // namespace crossdesk::windows_unlock

#endif
