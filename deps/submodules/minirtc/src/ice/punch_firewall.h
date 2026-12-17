/*
 * @Author: DI JUNKUN
 * @Date: 2026-12-15
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _PUNCH_FIREWALL_H_
#define _PUNCH_FIREWALL_H_

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace minirtc {

enum class FirewallProbeState { Idle, Probing, Healthy, Blocked };

struct FirewallProbeTarget {
  std::string host;
  uint16_t port = 3478;
};

struct FirewallProbeConfig {
  bool enabled = true;
  uint32_t delay_ms = 10000;
  uint32_t timeout_ms = 5000;
  // Populated dynamically from configured STUN/TURN endpoints matching the
  // active address family (IPv4/IPv6) or via MINIRTC_PUNCH_FIREWALL_PROBES.
  // Never hardcode external IPv4 DNS servers (breaks IPv6-only & enterprise LANs).
  std::vector<FirewallProbeTarget> targets;

  static FirewallProbeConfig FromEnvironment();
};

struct FirewallProbeResult {
  FirewallProbeState state = FirewallProbeState::Idle;
  size_t total_targets = 0;
  size_t reachable_targets = 0;
  size_t refused_targets = 0;
  size_t timed_out_targets = 0;
  std::string detail;
};

class PunchFirewallProbe {
 public:
  explicit PunchFirewallProbe(
      FirewallProbeConfig config = FirewallProbeConfig::FromEnvironment());
  ~PunchFirewallProbe();

  PunchFirewallProbe(const PunchFirewallProbe&) = delete;
  PunchFirewallProbe& operator=(const PunchFirewallProbe&) = delete;
  PunchFirewallProbe(PunchFirewallProbe&&) = delete;
  PunchFirewallProbe& operator=(PunchFirewallProbe&&) = delete;

  bool Start(const std::string& local_ip,
             std::function<void(const FirewallProbeResult&)> on_complete,
             bool immediate = false);

  void Cancel();

  FirewallProbeState state() const;
  FirewallProbeResult result() const;

  static bool ProbeSingleTarget(const std::string& local_ip,
                                const FirewallProbeTarget& target,
                                uint32_t timeout_ms,
                                int* out_errno = nullptr,
                                bool* out_refused = nullptr);

 private:
  void RunProbe(std::string local_ip,
                std::function<void(const FirewallProbeResult&)> on_complete,
                bool immediate);

  FirewallProbeConfig config_;
  mutable std::mutex state_mutex_;
  std::condition_variable cv_;
  std::mutex lifecycle_mutex_;
  std::thread worker_;
  std::atomic<std::thread::id> worker_id_{std::thread::id{}};
  std::atomic<bool> cancelled_{false};
  FirewallProbeState state_ = FirewallProbeState::Idle;
  FirewallProbeResult result_;
};

}  // namespace minirtc

#endif
