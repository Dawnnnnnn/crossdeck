/*
 * @Author: DI JUNKUN
 * @Date: 2026-09-14
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _PUNCH_CONFIG_H_
#define _PUNCH_CONFIG_H_

#include <cstdint>
#include <functional>
#include <string>

namespace minirtc {
// Unsupported platforms or invalid budgets disable punching.
enum class PunchMode { Off, PoolWide, EnhancedV2 };

// Copied into each connection, then held const. No public MiniRtcParams ABI change.
struct PunchConfig {
  PunchMode mode = PunchMode::Off;
  // v1 compatibility fields (negotiated with v1 peers)
  uint32_t mapping_sample_max_age_ms = 15000;
  uint32_t pool_size = 128;
  uint32_t target_port_count = 1024;
  uint32_t probe_pps = 128;
  uint32_t burst_packets = 8;
  uint32_t pool_probe_rounds = 3;
  uint32_t round_duration_ms = 10000;
  uint32_t ice_finish_reserve_ms = 3000;
  uint32_t probe_packet_budget = 1024;
  uint32_t control_packet_budget = 48;
  uint32_t promoted_endpoint_limit = 4;

  // v2 enhanced fields (9 NAT combos, rotation, long window, IPv6, standalone)
  uint32_t v2_pool_size = 300;               // Cone<->Random ephemeral socket count (up to 384)
  uint32_t v2_cone_cone_sockets = 300;       // Cone<->Cone fallback socket side
  uint32_t v2_cone_cone_ports = 250;         // Cone<->Cone fallback port side
  uint32_t v2_linear_linear_sockets = 30;    // Linear<->Linear predicted socket count
  uint32_t v2_sym_sym_ports = 180;           // Linear<->Random / Random<->Random port/socket count
  uint32_t v2_target_port_count = 640;       // Cone->Random random port sample size (up to 1024)
  uint32_t v2_linear_port_count = 50;        // Cone->Linear predicted port count
  uint32_t v2_probe_pps = 360;               // ~2.8ms pacing (360 pkt/s, up to 400)
  uint32_t v2_total_duration_ms = 180000;    // Total punch window (up to 300s)
  uint32_t v2_epoch_duration_ms = 8000;      // 8s per epoch for fast multi-NIC failover
  uint32_t v2_pool_rotate_ms = 5000;         // Rotate ephemeral sockets every 5s (~2 Anchor waves)
  uint32_t v2_port_reroll_ms = 5000;         // Fallback Anchor port reroll timer (5s; wave-driven in ConeRandom)
  uint32_t v2_linear_fallback_ms = 5000;     // Auto fallback Linear -> Random after 5s
  uint32_t v2_stagger_delay_ms = 250;        // Delay symmetric full pool by 250ms while pre-opening sockets
  uint32_t v2_cone_cone_swap_epochs = 5;     // Swap Cone<->Cone roles every 5 epochs (100s)
  uint32_t v2_verify_timeout_ms = 5000;      // Restart punch if promoted socket not writable within 5s
  uint32_t v2_sym_verify_timeout_ms = 60000; // Longer verify window for Sym<->Sym
  uint32_t v2_probe_packet_budget = 30000;   // Generous packet cap across multi-epoch runs
  uint32_t v2_control_packet_budget = 128;
  uint32_t v2_promoted_endpoint_limit = 8;
  uint32_t v2_mapping_sample_max_age_ms = 60000;
  bool allow_standalone = true;              // Enable punching without TURN relay
  bool allow_ipv6 = true;                    // Enable global IPv6 UDP hole punching
  bool firewall_probe_enabled = true;        // T+10s dual TCP:53 circuit breaker
  bool low_ttl_prewarm_enabled = true;       // Low-TTL anti-poisoning NAT pre-warm
  uint32_t low_ttl_hops = 3;                 // Low-TTL hop count (1..16)

  bool enabled() const { return mode != PunchMode::Off; }
  bool v2_enabled() const { return mode == PunchMode::EnhancedV2; }
  uint32_t sockets() const { return pool_size; }
  bool Validate() const;
};

// Supported native platforms use EnhancedV2; invalid budgets fail closed.
PunchConfig ReadPunchConfig(const std::function<std::string(const char*)>& get,
                            bool platform_supported);
const PunchConfig& ProcessPunchConfig();
bool PunchPlatformSupported();
inline bool PunchEligible(const PunchConfig& config, bool platform_supported,
                          uint32_t backend_abi, bool reliable, bool turn_auto,
                          uint32_t components, bool turn_disabled = false) {
  const bool mode_ok = turn_auto || (config.allow_standalone && turn_disabled);
  return platform_supported && backend_abi >= 2 && config.enabled() &&
         config.Validate() && !reliable && mode_ok && components == 1;
}
}  // namespace minirtc

#endif
