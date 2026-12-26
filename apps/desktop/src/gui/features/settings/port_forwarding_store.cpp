/*
 * Copyright (c) 2026 CrossDeck Contributors, All Rights Reserved.
 */

#include "port_forwarding_store.h"

#include <algorithm>
#include <cctype>
#include <set>
#include <system_error>

#include <bounded_json.h>

#include "common/private_file.h"

namespace crossdesk {
namespace {

bool IsAsciiAlnum(unsigned char ch) {
  return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
         (ch >= '0' && ch <= '9');
}

bool IsSafeTokenChar(unsigned char ch) {
  return IsAsciiAlnum(ch) || ch == '.' || ch == '_' || ch == '-';
}

bool IsHexDigit(unsigned char ch) {
  return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f') ||
         (ch >= 'A' && ch <= 'F');
}

bool IsValidIpv6Literal(std::string_view text) {
  if (text.empty() || text.size() > 45) return false;
  bool has_colon = false;
  bool has_double_colon = false;
  for (std::size_t i = 0; i < text.size(); ++i) {
    const unsigned char ch = static_cast<unsigned char>(text[i]);
    if (ch == ':') {
      has_colon = true;
      if (i + 1 < text.size() && text[i + 1] == ':') {
        if (has_double_colon) return false;
        if (i + 2 < text.size() && text[i + 2] == ':') return false;
        has_double_colon = true;
        ++i;
      }
    } else if (!IsHexDigit(ch) && ch != '.') {
      return false;
    }
  }
  return has_colon;
}

bool IsValidHostNameOrIpv4(std::string_view text) {
  if (text.empty() || text.size() > kMaxPortForwardRemoteHostLength) return false;
  if (text.front() == '.' || text.back() == '.' || text.front() == '-' ||
      text.back() == '-') {
    return false;
  }
  std::size_t label_len = 0;
  char prev = '\0';
  for (unsigned char ch : text) {
    if (ch == '.') {
      if (label_len == 0 || prev == '-') return false;
      label_len = 0;
    } else if (IsAsciiAlnum(ch) || ch == '-') {
      if (label_len == 0 && ch == '-') return false;
      if (++label_len > 63) return false;
    } else {
      return false;
    }
    prev = static_cast<char>(ch);
  }
  return label_len > 0 && prev != '-';
}

bool ParsePortField(const nlohmann::json &obj, const char *key,
                    bool allow_zero, uint16_t &out) {
  const auto it = obj.find(key);
  if (it == obj.end() || !it->is_number_integer()) return false;
  const auto value = it->get<int64_t>();
  const int64_t min_port = allow_zero ? 0 : 1;
  if (value < min_port || value > 65535) return false;
  out = static_cast<uint16_t>(value);
  return true;
}

bool ParseRule(const nlohmann::json &value, PortForwardSavedRule &out) {
  if (!value.is_object()) return false;
  const auto id_it = value.find("id");
  const auto host_it = value.find("remote_host");
  if (id_it == value.end() || !id_it->is_string() ||
      host_it == value.end() || !host_it->is_string()) {
    return false;
  }

  PortForwardSavedRule rule;
  rule.id = id_it->get<std::string>();
  rule.remote_host = host_it->get<std::string>();

  if (!ParsePortField(value, "local_port", true, rule.local_port)) return false;
  if (!ParsePortField(value, "remote_port", false, rule.remote_port)) return false;

  if (const auto label_it = value.find("label"); label_it != value.end()) {
    if (!label_it->is_string()) return false;
    rule.label = label_it->get<std::string>();
  }
  if (const auto user_it = value.find("ssh_user"); user_it != value.end()) {
    if (!user_it->is_string()) return false;
    rule.ssh_user = user_it->get<std::string>();
  }
  if (const auto auto_it = value.find("auto_start"); auto_it != value.end()) {
    if (!auto_it->is_boolean()) return false;
    rule.auto_start = auto_it->get<bool>();
  }

  if (!IsValidPortForwardSavedRule(rule)) return false;
  out = std::move(rule);
  return true;
}

nlohmann::json SerializeRule(const PortForwardSavedRule &rule) {
  return nlohmann::json{
      {"id", rule.id},
      {"label", rule.label},
      {"local_port", rule.local_port},
      {"remote_host", rule.remote_host},
      {"remote_port", rule.remote_port},
      {"ssh_user", rule.ssh_user},
      {"auto_start", rule.auto_start},
  };
}

}  // namespace

bool IsValidPortForwardRuleId(std::string_view id) {
  if (id.empty() || id.size() > kMaxPortForwardRuleIdLength) return false;
  return std::all_of(id.begin(), id.end(), [](unsigned char ch) {
    return IsSafeTokenChar(ch);
  });
}

bool IsValidPortForwardRuleLabel(std::string_view label) {
  if (label.size() > kMaxPortForwardRuleLabelLength) return false;
  return std::all_of(label.begin(), label.end(), [](unsigned char ch) {
    return ch >= 0x20 && ch != 0x7F;
  });
}

bool IsValidPortForwardRemoteHost(std::string_view host) {
  if (host.empty() || host.size() > kMaxPortForwardRemoteHostLength) {
    return false;
  }
  if (host.size() >= 3 && host.front() == '[' && host.back() == ']') {
    return IsValidIpv6Literal(host.substr(1, host.size() - 2));
  }
  if (host.find(':') != std::string_view::npos) {
    return IsValidIpv6Literal(host);
  }
  return IsValidHostNameOrIpv4(host);
}

bool IsValidPortForwardSshUser(std::string_view user) {
  if (user.empty()) return true;
  if (user.size() > kMaxPortForwardSshUserLength) return false;
  // Reject leading '-' to prevent SSH option injection when invoked as a target.
  if (user.front() == '-') return false;
  return std::all_of(user.begin(), user.end(), [](unsigned char ch) {
    return IsSafeTokenChar(ch);
  });
}

bool IsValidPortForwardDeviceKey(std::string_view device_key) {
  if (device_key.empty() || device_key.size() > kMaxPortForwardDeviceKeyLength) {
    return false;
  }
  return std::all_of(device_key.begin(), device_key.end(), [](unsigned char ch) {
    return ch >= 0x20 && ch != 0x7F;
  });
}

bool IsValidPortForwardSavedRule(const PortForwardSavedRule &rule) {
  return IsValidPortForwardRuleId(rule.id) &&
         IsValidPortForwardRuleLabel(rule.label) &&
         IsValidPortForwardRemoteHost(rule.remote_host) &&
         rule.remote_port >= 1 &&
         IsValidPortForwardSshUser(rule.ssh_user);
}

bool PortForwardingStore::Load(const std::filesystem::path &path) {
  std::lock_guard lock(mutex_);
  path_ = path;
  devices_.clear();
  if (path_.empty()) return false;

  std::error_code ec;
  const auto status = std::filesystem::symlink_status(path_, ec);
  if (private_file::IsMissingPathStatus(status, ec)) {
    return true;
  }
  if (ec || status.type() != std::filesystem::file_type::regular) {
    return false;
  }

  try {
    bool needs_hardening = false;
    const std::string raw = private_file::Read(path_, &needs_hardening);
    const auto json = ParseBoundedJson(raw, kMaxPortForwardStoreBytes);
    if (!json.is_object()) return false;
    const auto version = json.find("version");
    const auto devices = json.find("devices");
    if (version == json.end() || !version->is_number_integer() ||
        version->get<int>() != 1 || devices == json.end() ||
        !devices->is_object()) {
      return false;
    }

    DeviceRulesMap loaded;
    for (const auto &[device_key, entries] : devices->items()) {
      if (loaded.size() >= kMaxPortForwardDevices) break;
      if (!IsValidPortForwardDeviceKey(device_key) || !entries.is_array()) {
        continue;
      }
      std::vector<PortForwardSavedRule> parsed_rules;
      std::set<std::string> seen_ids;
      for (const auto &entry : entries) {
        if (parsed_rules.size() >= kMaxPortForwardRulesPerDevice) break;
        PortForwardSavedRule rule;
        if (!ParseRule(entry, rule)) continue;
        if (!seen_ids.insert(rule.id).second) continue;
        parsed_rules.push_back(std::move(rule));
      }
      if (!parsed_rules.empty()) {
        loaded.emplace(device_key, std::move(parsed_rules));
      }
    }
    devices_ = std::move(loaded);
    if (needs_hardening) {
      (void)Save(devices_);
    }
    return true;
  } catch (const std::exception &) {
    return false;
  }
}

std::vector<PortForwardSavedRule> PortForwardingStore::GetRules(
    const std::string &device_key) const {
  std::lock_guard lock(mutex_);
  const auto it = devices_.find(device_key);
  if (it == devices_.end()) return {};
  return it->second;
}

bool PortForwardingStore::SetRules(const std::string &device_key,
                                   std::vector<PortForwardSavedRule> rules) {
  if (!IsValidPortForwardDeviceKey(device_key) ||
      rules.size() > kMaxPortForwardRulesPerDevice) {
    return false;
  }
  std::set<std::string> seen_ids;
  for (const auto &rule : rules) {
    if (!IsValidPortForwardSavedRule(rule)) return false;
    if (!seen_ids.insert(rule.id).second) return false;
  }

  std::lock_guard lock(mutex_);
  auto updated = devices_;
  if (rules.empty()) {
    updated.erase(device_key);
  } else {
    if (!updated.count(device_key) && updated.size() >= kMaxPortForwardDevices) {
      return false;
    }
    updated[device_key] = std::move(rules);
  }
  if (!Save(updated)) return false;
  devices_ = std::move(updated);
  return true;
}

bool PortForwardingStore::UpsertRule(const std::string &device_key,
                                     const PortForwardSavedRule &rule) {
  if (!IsValidPortForwardDeviceKey(device_key) ||
      !IsValidPortForwardSavedRule(rule)) {
    return false;
  }

  std::lock_guard lock(mutex_);
  auto updated = devices_;
  const bool existing_device = updated.count(device_key) > 0;
  if (!existing_device && updated.size() >= kMaxPortForwardDevices) {
    return false;
  }
  auto &rules = updated[device_key];
  const auto found = std::find_if(
      rules.begin(), rules.end(),
      [&](const PortForwardSavedRule &saved) { return saved.id == rule.id; });
  if (found != rules.end()) {
    if (*found == rule) return true;
    *found = rule;
  } else {
    if (rules.size() >= kMaxPortForwardRulesPerDevice) return false;
    rules.push_back(rule);
  }
  if (!Save(updated)) return false;
  devices_ = std::move(updated);
  return true;
}

bool PortForwardingStore::RemoveRule(const std::string &device_key,
                                     const std::string &rule_id) {
  if (!IsValidPortForwardDeviceKey(device_key) ||
      !IsValidPortForwardRuleId(rule_id)) {
    return false;
  }

  std::lock_guard lock(mutex_);
  const auto it = devices_.find(device_key);
  if (it == devices_.end()) return true;
  auto updated = devices_;
  auto &rules = updated[device_key];
  const auto next_end = std::remove_if(
      rules.begin(), rules.end(),
      [&](const PortForwardSavedRule &saved) { return saved.id == rule_id; });
  if (next_end == rules.end()) return true;
  rules.erase(next_end, rules.end());
  if (rules.empty()) updated.erase(device_key);
  if (!Save(updated)) return false;
  devices_ = std::move(updated);
  return true;
}

bool PortForwardingStore::RemoveDevice(const std::string &device_key) {
  if (!IsValidPortForwardDeviceKey(device_key)) return false;
  std::lock_guard lock(mutex_);
  if (!devices_.count(device_key)) return true;
  auto updated = devices_;
  updated.erase(device_key);
  if (!Save(updated)) return false;
  devices_ = std::move(updated);
  return true;
}

bool PortForwardingStore::Save(const DeviceRulesMap &devices) const {
  if (path_.empty()) return false;
  try {
    nlohmann::json root{{"version", 1}, {"devices", nlohmann::json::object()}};
    for (const auto &[device_key, rules] : devices) {
      nlohmann::json list = nlohmann::json::array();
      for (const auto &rule : rules) {
        list.push_back(SerializeRule(rule));
      }
      root["devices"][device_key] = std::move(list);
    }
    const std::string text = root.dump();
    if (text.size() > kMaxPortForwardStoreBytes) return false;
    if (!path_.parent_path().empty()) {
      private_file::EnsureDirectory(path_.parent_path());
    }
    private_file::Write(path_, text);
    return true;
  } catch (const std::exception &) {
    return false;
  }
}

}  // namespace crossdesk
