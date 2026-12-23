/*
 * @Author: DI JUNKUN
 * @Date: 2026-12-06
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _WINDOWS_UNLOCK_H_
#define _WINDOWS_UNLOCK_H_

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>

#ifdef _WIN32
#include <windows.h>
#include <wincred.h>
#endif

namespace crossdesk::windows_unlock {

inline constexpr std::string_view kWindowsHelloNgcProviderClsid =
    "{D6886603-9D2F-4EB2-B667-1971041FA96B}";
inline constexpr std::string_view kWindowsPasswordProviderClsid =
    "{60B78E88-EAD8-445C-9CFD-0B87F74EA6CD}";
inline constexpr size_t kMaxPinBytes = 512;

enum class UnlockMode {
  password = 0,
  pin = 1,
};

inline const char* UnlockModeToString(UnlockMode mode) {
  return mode == UnlockMode::pin ? "pin" : "password";
}

inline std::string_view TrimAsciiWhitespace(std::string_view text) {
  while (!text.empty() &&
         std::isspace(static_cast<unsigned char>(text.front())) != 0) {
    text.remove_prefix(1);
  }
  while (!text.empty() &&
         std::isspace(static_cast<unsigned char>(text.back())) != 0) {
    text.remove_suffix(1);
  }
  return text;
}

inline bool EqualsIgnoreCaseAscii(std::string_view a, std::string_view b) {
  if (a.size() != b.size()) return false;
  for (size_t i = 0; i < a.size(); ++i) {
    if (std::tolower(static_cast<unsigned char>(a[i])) !=
        std::tolower(static_cast<unsigned char>(b[i]))) {
      return false;
    }
  }
  return true;
}

inline bool TryParseUnlockMode(std::string_view text, UnlockMode* out) {
  if (!out) return false;
  const std::string_view trimmed = TrimAsciiWhitespace(text);
  if (EqualsIgnoreCaseAscii(trimmed, "pin")) {
    *out = UnlockMode::pin;
    return true;
  }
  if (EqualsIgnoreCaseAscii(trimmed, "password")) {
    *out = UnlockMode::password;
    return true;
  }
  return false;
}

inline UnlockMode ParseUnlockModeOrDefault(
    std::string_view text, UnlockMode fallback = UnlockMode::password) {
  UnlockMode parsed = fallback;
  return TryParseUnlockMode(text, &parsed) ? parsed : fallback;
}

// Case-insensitive match against the Windows Hello PIN (NGC) credential
// provider CLSID {D6886603-9D2F-4EB2-B667-1971041FA96B}. Trims whitespace and
// accepts either braced "{...}" or bare 36-character GUID text.
inline bool IsWindowsHelloNgcProviderClsid(std::string_view clsid) {
  std::string_view trimmed = TrimAsciiWhitespace(clsid);
  if (trimmed.size() == 38 && trimmed.front() == '{' &&
      trimmed.back() == '}') {
    trimmed.remove_prefix(1);
    trimmed.remove_suffix(1);
  }
  constexpr std::string_view kNgcBareGuid =
      "D6886603-9D2F-4EB2-B667-1971041FA96B";
  return EqualsIgnoreCaseAscii(trimmed, kNgcBareGuid);
}

inline UnlockMode DefaultUnlockModeForProviderClsid(
    std::string_view last_logged_on_provider) {
  return IsWindowsHelloNgcProviderClsid(last_logged_on_provider)
             ? UnlockMode::pin
             : UnlockMode::password;
}

inline UnlockMode ResolveEffectiveDefaultUnlockMode(UnlockMode detected_mode,
                                                    bool password_supported,
                                                    bool pin_supported) {
  if (detected_mode == UnlockMode::pin) {
    if (pin_supported) return UnlockMode::pin;
    return password_supported ? UnlockMode::password : UnlockMode::pin;
  }
  if (password_supported) return UnlockMode::password;
  return pin_supported ? UnlockMode::pin : UnlockMode::password;
}

inline bool IsValidPinInput(std::string_view utf8_pin) {
  if (utf8_pin.empty() || utf8_pin.size() > kMaxPinBytes) return false;
  for (unsigned char ch : utf8_pin) {
    if (ch < 0x20 || ch == 0x7F) return false;
  }
  return true;
}

struct UnlockProviderInfo {
  UnlockMode default_mode = UnlockMode::password;
  std::string last_logged_on_provider;
  bool standard_password_provider_available = false;
  bool custom_credential_provider_installed = false;
  bool pin_unlock_supported = false;
  uint64_t cooldown_remaining_ms = 0;

  bool PasswordUnlockAvailable() const {
    return custom_credential_provider_installed &&
           standard_password_provider_available;
  }
};

// Escalating anti-lockout cooldown for Windows Hello PIN attempts:
// 1st failure -> 15s, 2nd consecutive -> 60s, 3rd+ consecutive -> 300s.
// Cleared immediately upon any successful unlock.
class PinUnlockFailureBackoff {
 public:
  using Clock = std::chrono::steady_clock;

  static constexpr std::array<Clock::duration, 3> kDefaultCooldownSchedule = {
      std::chrono::seconds(15),
      std::chrono::seconds(60),
      std::chrono::seconds(300),
  };

  explicit PinUnlockFailureBackoff(
      std::array<Clock::duration, 3> schedule = kDefaultCooldownSchedule)
      : schedule_(schedule) {}

  bool IsCoolingDown(Clock::time_point now = Clock::now()) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return cooldown_active_ && now < cooldown_until_;
  }

  Clock::duration RemainingCooldown(Clock::time_point now = Clock::now()) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!cooldown_active_ || now >= cooldown_until_) {
      return Clock::duration::zero();
    }
    return cooldown_until_ - now;
  }

  uint64_t RemainingCooldownMs(Clock::time_point now = Clock::now()) const {
    const auto remaining = RemainingCooldown(now);
    if (remaining <= Clock::duration::zero()) return 0;
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(remaining)
            .count());
  }

  size_t ConsecutiveFailures() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return consecutive_failures_;
  }

  Clock::duration RecordFailure(Clock::time_point now = Clock::now()) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (consecutive_failures_ < schedule_.size()) {
      ++consecutive_failures_;
    }
    const size_t index = consecutive_failures_ - 1;
    const Clock::duration duration = schedule_[index];
    cooldown_active_ = duration > Clock::duration::zero();
    cooldown_until_ = cooldown_active_ ? (now + duration) : Clock::time_point{};
    return duration;
  }

  void RecordSuccess() {
    std::lock_guard<std::mutex> lock(mutex_);
    consecutive_failures_ = 0;
    cooldown_active_ = false;
    cooldown_until_ = {};
  }

  void Reset() { RecordSuccess(); }

 private:
  const std::array<Clock::duration, 3> schedule_;
  mutable std::mutex mutex_;
  size_t consecutive_failures_ = 0;
  bool cooldown_active_ = false;
  Clock::time_point cooldown_until_{};
};

// Minimal dependency-free flat JSON helpers shared with windows_unlock.cpp
// (which is also compiled into crossdeck_unlock.dll without nlohmann_json).
namespace detail {

inline void AppendJsonEscapedString(std::string& out, std::string_view value) {
  out.push_back('"');
  for (unsigned char ch : value) {
    switch (ch) {
      case '\\':
        out += "\\\\";
        break;
      case '"':
        out += "\\\"";
        break;
      case '\b':
        out += "\\b";
        break;
      case '\f':
        out += "\\f";
        break;
      case '\n':
        out += "\\n";
        break;
      case '\r':
        out += "\\r";
        break;
      case '\t':
        out += "\\t";
        break;
      default:
        if (ch < 0x20) {
          constexpr char kHex[] = "0123456789abcdef";
          out += "\\u00";
          out.push_back(kHex[(ch >> 4) & 0xF]);
          out.push_back(kHex[ch & 0xF]);
        } else {
          out.push_back(static_cast<char>(ch));
        }
        break;
    }
  }
  out.push_back('"');
}

inline size_t SkipJsonWhitespace(std::string_view json, size_t pos) {
  while (pos < json.size() &&
         std::isspace(static_cast<unsigned char>(json[pos])) != 0) {
    ++pos;
  }
  return pos;
}

inline bool SkipJsonString(std::string_view json, size_t& pos) {
  if (pos >= json.size() || json[pos] != '"') return false;
  ++pos;
  while (pos < json.size()) {
    const char ch = json[pos++];
    if (ch == '\\') {
      if (pos >= json.size()) return false;
      ++pos;
    } else if (ch == '"') {
      return true;
    }
  }
  return false;
}

inline bool SkipJsonValue(std::string_view json, size_t& pos) {
  pos = SkipJsonWhitespace(json, pos);
  if (pos >= json.size()) return false;
  if (json[pos] == '"') return SkipJsonString(json, pos);
  if (json[pos] == '{' || json[pos] == '[') {
    size_t depth = 0;
    while (pos < json.size()) {
      const char ch = json[pos];
      if (ch == '"') {
        if (!SkipJsonString(json, pos)) return false;
        continue;
      }
      if (ch == '{' || ch == '[') {
        ++depth;
      } else if (ch == '}' || ch == ']') {
        if (depth == 0) return false;
        --depth;
        ++pos;
        if (depth == 0) return true;
        continue;
      }
      ++pos;
    }
    return false;
  }
  while (pos < json.size() && json[pos] != ',' && json[pos] != '}' &&
         json[pos] != ']' &&
         std::isspace(static_cast<unsigned char>(json[pos])) == 0) {
    ++pos;
  }
  return true;
}

inline bool FindFlatJsonValue(std::string_view json, std::string_view key,
                              size_t* value_pos_out) {
  if (!value_pos_out) return false;
  size_t pos = SkipJsonWhitespace(json, 0);
  if (pos >= json.size() || json[pos] != '{') return false;
  ++pos;
  while (true) {
    pos = SkipJsonWhitespace(json, pos);
    if (pos >= json.size() || json[pos] == '}') return false;
    if (json[pos] != '"') return false;
    const size_t key_start = pos + 1;
    if (!SkipJsonString(json, pos)) return false;
    const std::string_view found_key =
        json.substr(key_start, (pos - 1) - key_start);
    pos = SkipJsonWhitespace(json, pos);
    if (pos >= json.size() || json[pos] != ':') return false;
    ++pos;
    pos = SkipJsonWhitespace(json, pos);
    if (pos >= json.size()) return false;
    if (found_key == key) {
      *value_pos_out = pos;
      return true;
    }
    if (!SkipJsonValue(json, pos)) return false;
    pos = SkipJsonWhitespace(json, pos);
    if (pos < json.size() && json[pos] == ',') {
      ++pos;
      continue;
    }
    return false;
  }
}

inline bool ExtractFlatJsonBool(std::string_view json, std::string_view key,
                                bool default_value = false) {
  size_t pos = 0;
  if (!FindFlatJsonValue(json, key, &pos)) return default_value;
  if (json.compare(pos, 4, "true") == 0) return true;
  if (json.compare(pos, 5, "false") == 0) return false;
  return default_value;
}

inline uint64_t ExtractFlatJsonUint64(std::string_view json,
                                      std::string_view key,
                                      uint64_t default_value = 0) {
  size_t pos = 0;
  if (!FindFlatJsonValue(json, key, &pos)) return default_value;
  if (pos >= json.size() ||
      std::isdigit(static_cast<unsigned char>(json[pos])) == 0) {
    return default_value;
  }
  uint64_t value = 0;
  while (pos < json.size() &&
         std::isdigit(static_cast<unsigned char>(json[pos])) != 0) {
    const uint64_t digit = static_cast<uint64_t>(json[pos] - '0');
    if (value > (UINT64_MAX - digit) / 10) return default_value;
    value = value * 10 + digit;
    ++pos;
  }
  return value;
}

inline std::string ExtractFlatJsonString(std::string_view json,
                                         std::string_view key) {
  size_t pos = 0;
  if (!FindFlatJsonValue(json, key, &pos) || pos >= json.size() ||
      json[pos] != '"') {
    return {};
  }
  ++pos;
  std::string result;
  while (pos < json.size()) {
    const char ch = json[pos++];
    if (ch == '"') return result;
    if (ch == '\\') {
      if (pos >= json.size()) return {};
      const char esc = json[pos++];
      switch (esc) {
        case '"':
        case '\\':
        case '/':
          result.push_back(esc);
          break;
        case 'b':
          result.push_back('\b');
          break;
        case 'f':
          result.push_back('\f');
          break;
        case 'n':
          result.push_back('\n');
          break;
        case 'r':
          result.push_back('\r');
          break;
        case 't':
          result.push_back('\t');
          break;
        default:
          result.push_back(esc);
          break;
      }
      continue;
    }
    result.push_back(ch);
  }
  return {};
}

}  // namespace detail

#ifdef _WIN32

inline constexpr wchar_t kProviderId[] = L"{7A4C9E21-5B3F-4D82-8E14-9C6A2F0D3B7E}";
inline constexpr wchar_t kWindowsHelloNgcProviderClsidW[] =
    L"{D6886603-9D2F-4EB2-B667-1971041FA96B}";
inline constexpr wchar_t kWindowsPasswordProviderClsidW[] =
    L"{60B78E88-EAD8-445C-9CFD-0B87F74EA6CD}";
inline constexpr wchar_t kNotifyEvent[] = L"Local\\CrossDeck.Unlock.v1";
inline constexpr ULONGLONG kRequestLifetimeMs = 10000;

struct LockedConsole {
  std::wstring sid;
  DWORD pid = 0;
  bool local_account = false;
  UnlockMode default_mode = UnlockMode::password;
  bool password_supported = false;
  bool pin_supported = false;
};
bool ConsoleLocked();
bool ProviderInstalled();
bool StandardPasswordProviderAvailable();
UnlockProviderInfo QueryUnlockProviderInfo(bool probe_service = true);
LockedConsole CurrentLock();
enum class Outcome { pending, accepted, rejected, expired };
struct PollResult {
  Outcome outcome = Outcome::pending;
  std::string reason;
  uint64_t cooldown_remaining_ms = 0;
};
struct HostRequest;
std::shared_ptr<HostRequest> Request(const LockedConsole& expected, const std::string& nonce,
                                     std::string_view utf8_password, bool blank);
std::shared_ptr<HostRequest> Request(const LockedConsole& expected, const std::string& nonce,
                                     std::string_view utf8_secret, bool blank, UnlockMode mode);
Outcome Poll(const std::shared_ptr<HostRequest>& request);
PollResult PollDetailed(const std::shared_ptr<HostRequest>& request);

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

#endif  // _WIN32

}  // namespace crossdesk::windows_unlock

#endif
