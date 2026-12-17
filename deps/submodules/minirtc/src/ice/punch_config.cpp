#include "punch_config.h"

#include <charconv>
#include <cstdlib>

namespace minirtc {
bool PunchConfig::Validate() const {
  if (mode != PunchMode::Off && mode != PunchMode::PoolWide &&
      mode != PunchMode::EnhancedV2)
    return false;
  if (!mapping_sample_max_age_ms || mapping_sample_max_age_ms > 15000 ||
      !pool_size || pool_size > 128 ||
      !target_port_count || target_port_count > 1024 || !probe_pps ||
      probe_pps > 200 || !burst_packets || burst_packets > 8 ||
      !pool_probe_rounds || pool_probe_rounds > 3 || !round_duration_ms ||
      round_duration_ms > 15000 || ice_finish_reserve_ms < 3000 ||
      ice_finish_reserve_ms > 15000 || !probe_packet_budget ||
      probe_packet_budget > 1024 || !control_packet_budget ||
      control_packet_budget > 48 || !promoted_endpoint_limit ||
      promoted_endpoint_limit > 8)
    return false;
  if (!v2_pool_size || v2_pool_size > 384 || !v2_cone_cone_sockets ||
      v2_cone_cone_sockets > 384 || !v2_cone_cone_ports ||
      v2_cone_cone_ports > 1024 || !v2_linear_linear_sockets ||
      v2_linear_linear_sockets > 128 || !v2_sym_sym_ports ||
      v2_sym_sym_ports > 300 || !v2_target_port_count ||
      v2_target_port_count > 1024 || !v2_linear_port_count ||
      v2_linear_port_count > 256 || !v2_probe_pps || v2_probe_pps > 400 ||
      v2_total_duration_ms < 5000 || v2_total_duration_ms > 300000 ||
      v2_epoch_duration_ms < 2000 || v2_epoch_duration_ms > 60000 ||
      v2_pool_rotate_ms < 1000 || v2_pool_rotate_ms > 60000 ||
      v2_port_reroll_ms < 5000 || v2_port_reroll_ms > 180000 ||
      v2_linear_fallback_ms < 1000 || v2_linear_fallback_ms > 30000 ||
      v2_stagger_delay_ms > 10000 || !v2_cone_cone_swap_epochs ||
      v2_cone_cone_swap_epochs > 20 || v2_verify_timeout_ms < 1000 ||
      v2_verify_timeout_ms > 60000 || v2_sym_verify_timeout_ms < 2000 ||
      v2_sym_verify_timeout_ms > 180000 || !v2_probe_packet_budget ||
      v2_probe_packet_budget > 65536 || !v2_control_packet_budget ||
      v2_control_packet_budget > 256 || !v2_promoted_endpoint_limit ||
      v2_promoted_endpoint_limit > 16 || !v2_mapping_sample_max_age_ms ||
      v2_mapping_sample_max_age_ms > 180000 || !low_ttl_hops ||
      low_ttl_hops > 16)
    return false;
  return true;
}

PunchConfig ReadPunchConfig(const std::function<std::string(const char*)>& get,
                            bool platform_supported) {
  PunchConfig c;
  if (!platform_supported) return c;
  c.mode = PunchMode::EnhancedV2;
  const auto mode_str = get("MINIRTC_UDP_PUNCH_MODE");
  if (!mode_str.empty()) {
    if (mode_str == "off" || mode_str == "0") {
      c.mode = PunchMode::Off;
      return c;
    } else if (mode_str == "v1" || mode_str == "pool-wide") {
      c.mode = PunchMode::PoolWide;
    } else if (mode_str == "v2" || mode_str == "enhanced-v2") {
      c.mode = PunchMode::EnhancedV2;
    } else {
      return {};
    }
  }
  struct Field {
    const char* name;
    uint32_t PunchConfig::* member;
  };
  const Field fields[] = {
      {"SAMPLE_MAX_AGE_MS", &PunchConfig::mapping_sample_max_age_ms},
      {"POOL_SIZE", &PunchConfig::pool_size},
      {"TARGET_PORT_COUNT", &PunchConfig::target_port_count},
      {"PROBE_PPS", &PunchConfig::probe_pps},
      {"BURST_PACKETS", &PunchConfig::burst_packets},
      {"POOL_PROBE_ROUNDS", &PunchConfig::pool_probe_rounds},
      {"ROUND_DURATION_MS", &PunchConfig::round_duration_ms},
      {"ICE_FINISH_RESERVE_MS", &PunchConfig::ice_finish_reserve_ms},
      {"PROBE_PACKET_BUDGET", &PunchConfig::probe_packet_budget},
      {"CONTROL_PACKET_BUDGET", &PunchConfig::control_packet_budget},
      {"PROMOTED_ENDPOINT_LIMIT", &PunchConfig::promoted_endpoint_limit},
      {"V2_POOL_SIZE", &PunchConfig::v2_pool_size},
      {"V2_TARGET_PORT_COUNT", &PunchConfig::v2_target_port_count},
      {"V2_LINEAR_PORT_COUNT", &PunchConfig::v2_linear_port_count},
      {"V2_PROBE_PPS", &PunchConfig::v2_probe_pps},
      {"V2_TOTAL_DURATION_MS", &PunchConfig::v2_total_duration_ms},
      {"V2_EPOCH_DURATION_MS", &PunchConfig::v2_epoch_duration_ms},
      {"V2_POOL_ROTATE_MS", &PunchConfig::v2_pool_rotate_ms},
      {"V2_PORT_REROLL_MS", &PunchConfig::v2_port_reroll_ms},
      {"V2_LINEAR_FALLBACK_MS", &PunchConfig::v2_linear_fallback_ms},
      {"V2_STAGGER_DELAY_MS", &PunchConfig::v2_stagger_delay_ms},
      {"V2_VERIFY_TIMEOUT_MS", &PunchConfig::v2_verify_timeout_ms},
      {"V2_PROBE_PACKET_BUDGET", &PunchConfig::v2_probe_packet_budget},
      {"LOW_TTL_HOPS", &PunchConfig::low_ttl_hops}};
  for (const auto& f : fields) {
    const auto name = std::string("MINIRTC_UDP_PUNCH_") + f.name;
    const auto value = get(name.c_str());
    if (value.empty()) continue;
    uint32_t n = 0;
    const auto parsed =
        std::from_chars(value.data(), value.data() + value.size(), n);
    if (parsed.ec != std::errc{} || parsed.ptr != value.data() + value.size()) {
      return {};
    }
    c.*(f.member) = n;
  }
  const auto parse_bool = [&](const char* suffix, bool& target) -> bool {
    const auto value = get((std::string("MINIRTC_UDP_PUNCH_") + suffix).c_str());
    if (value.empty()) return true;
    if (value == "1" || value == "true") {
      target = true;
      return true;
    }
    if (value == "0" || value == "false") {
      target = false;
      return true;
    }
    return false;
  };
  if (!parse_bool("STANDALONE", c.allow_standalone) ||
      !parse_bool("IPV6", c.allow_ipv6) ||
      !parse_bool("FIREWALL_PROBE", c.firewall_probe_enabled) ||
      !parse_bool("LOW_TTL", c.low_ttl_prewarm_enabled))
    return {};
  if (!c.Validate()) return {};
  return c;
}

bool PunchPlatformSupported() {
#if defined(_WIN32) || defined(__APPLE__) || defined(__linux__)
  return true;
#else
  return false;
#endif
}

const PunchConfig& ProcessPunchConfig() {
  static const PunchConfig value = [] {
    auto c = ReadPunchConfig(
        [](const char* name) {
          const char* v = std::getenv(name);
          return v ? std::string(v) : std::string{};
        },
        PunchPlatformSupported());
    return c;
  }();
  return value;
}
}  // namespace minirtc
