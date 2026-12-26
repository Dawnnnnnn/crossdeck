/*
 * @Author: DI JUNKUN
 * @Date: 2026-12-14
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _MOBILE_WINDOWS_UNLOCK_H_
#define _MOBILE_WINDOWS_UNLOCK_H_

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

namespace crossdesk::mobile_controller {
class DeviceTrustIdentity;
class DirectConnection;

// One exchange manager per outgoing connection supporting reentrant in-session
// unlock rounds. Only verified, local events cross the platform bridge. Neither
// the account identifier nor plaintext goes into them.
class WindowsUnlock {
 public:
  struct Response {
    bool consumed = false;
    std::string reply;
    std::string event, target;
    bool allow_blank = false;
    std::string platform;
    std::string default_mode = "password";
    bool password_supported = true;
    bool pin_supported = false;
    uint64_t cooldown_remaining_ms = 0;
    std::string reason;
    std::string unlock_nonce;
    bool manual = false;
  };
  WindowsUnlock();
  ~WindowsUnlock();
  void Start(bool enabled, const std::string& server, int port, const std::string& remote);
  static bool MayHandle(std::string_view data);
  static bool IsCredentialRejectionReason(std::string_view reason) noexcept;
  static bool ShouldDeleteSavedCredential(std::string_view event,
                                          std::string_view reason) noexcept;
  Response Handle(std::string_view data, const DeviceTrustIdentity& trust,
                  const std::string& id, const std::string& name,
                  const DirectConnection& direct) noexcept;
  std::string RequestUnlock(std::string_view platform, bool manual) noexcept;
  std::string Submit(const std::string& target, std::string_view password, bool blank,
                     std::string_view mode = {}) noexcept;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};
}  // namespace crossdesk::mobile_controller

#endif
