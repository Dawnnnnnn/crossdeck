/*
 * @Author: DI JUNKUN
 * @Date: 2026-12-06
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _UNLOCK_EXCHANGE_H_
#define _UNLOCK_EXCHANGE_H_

#include "windows_unlock_credentials.h"

#include <openssl/evp.h>

#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>

#include <nlohmann/json.hpp>

namespace crossdesk::unlock {
inline constexpr char kWindowsType[] = "device_trust_windows_unlock";
inline constexpr char kLinuxType[] = "device_trust_linux_unlock";
inline constexpr char kMacosType[] = "device_trust_macos_unlock";
using Clock = std::chrono::steady_clock;
struct Offer {
  std::string nonce, host_key, recipient, account;
  bool allow_blank = false;
  // Optional Windows Hello PIN dual-track capabilities advertised by the host.
  // Defaults preserve full backward compatibility with legacy hosts.
  std::string default_mode = kPasswordMode;
  bool password_supported = true;
  bool pin_supported = false;
  uint64_t cooldown_remaining_ms = 0;
  bool IsLinux() const { return account.compare(0, 6, "linux:") == 0; }
  bool IsMacos() const { return account.compare(0, 6, "macos:") == 0; }
  bool IsWindows() const { return !IsLinux() && !IsMacos(); }
  bool ValidAccount() const;
  std::string Receipt(const std::string& outcome) const;
  const char* MessageType() const {
    return IsMacos() ? kMacosType : IsLinux() ? kLinuxType : kWindowsType;
  }
  std::string Transcript(const std::string& route) const;
};
struct Recipient {
  std::shared_ptr<EVP_PKEY> key;
  std::string encoded;
};
Recipient Generate();
nlohmann::json Seal(const Offer&, const std::string& route, const Password& password);
bool Open(const Recipient&, const Offer&, const std::string& route, const nlohmann::json& payload,
          Password& result);
std::string VaultTarget(const Offer&, const std::string& device);
enum class Step { idle, offered, loading, prompt, submitted, accepted, rejected, done };
struct Viewer {
  std::mutex mutex;
  Step step = Step::idle;
  Offer offer;
  std::string expected_nonce, route, target;
  std::shared_ptr<Password> to_save;
  bool submitted_blank = false;
  std::string submitted_mode = kPasswordMode;
  std::shared_ptr<SavedPassword> saved;
  Clock::time_point deadline{};
  std::string notice;
  std::string result_reason;
  uint64_t cooldown_remaining_ms = 0;
  Clock::time_point cooldown_received_at{};
};
}  // namespace crossdesk::unlock

#endif
