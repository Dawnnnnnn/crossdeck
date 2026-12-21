/*
 * Copyright (c) 2026 CrossDeck Contributors, All Rights Reserved.
 */

#ifndef _PORT_FORWARDING_STORE_H_
#define _PORT_FORWARDING_STORE_H_

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace crossdesk {

struct PortForwardSavedRule {
  std::string id;
  std::string label;
  uint16_t local_port = 0;  // 0 = auto-assign, or 1..65535
  std::string remote_host = "127.0.0.1";
  uint16_t remote_port = 0;  // 1..65535
  std::string ssh_user;      // optional, strict whitelist [A-Za-z0-9._-], <= 64
  bool auto_start = false;

  bool operator==(const PortForwardSavedRule &other) const = default;
};

inline constexpr std::size_t kMaxPortForwardRulesPerDevice = 32;
inline constexpr std::size_t kMaxPortForwardDevices = 256;
inline constexpr std::size_t kMaxPortForwardRuleIdLength = 64;
inline constexpr std::size_t kMaxPortForwardRuleLabelLength = 64;
inline constexpr std::size_t kMaxPortForwardRemoteHostLength = 253;
inline constexpr std::size_t kMaxPortForwardSshUserLength = 64;
inline constexpr std::size_t kMaxPortForwardDeviceKeyLength = 128;
inline constexpr std::size_t kMaxPortForwardStoreBytes = 64 * 1024;

bool IsValidPortForwardRuleId(std::string_view id);
bool IsValidPortForwardRuleLabel(std::string_view label);
bool IsValidPortForwardRemoteHost(std::string_view host);
bool IsValidPortForwardSshUser(std::string_view user);
bool IsValidPortForwardDeviceKey(std::string_view device_key);
bool IsValidPortForwardSavedRule(const PortForwardSavedRule &rule);

class PortForwardingStore {
 public:
  bool Load(const std::filesystem::path &path);
  std::vector<PortForwardSavedRule> GetRules(
      const std::string &device_key) const;
  bool SetRules(const std::string &device_key,
                std::vector<PortForwardSavedRule> rules);
  bool UpsertRule(const std::string &device_key,
                  const PortForwardSavedRule &rule);
  bool RemoveRule(const std::string &device_key, const std::string &rule_id);
  bool RemoveDevice(const std::string &device_key);

 private:
  using DeviceRulesMap = std::map<std::string, std::vector<PortForwardSavedRule>>;
  bool Save(const DeviceRulesMap &devices) const;

  mutable std::mutex mutex_;
  std::filesystem::path path_;
  DeviceRulesMap devices_;
};

}  // namespace crossdesk

#endif
