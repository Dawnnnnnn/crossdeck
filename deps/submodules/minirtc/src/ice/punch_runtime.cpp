#include "punch_runtime.h"

#include <openssl/rand.h>

#include <algorithm>
#include <utility>

#include "log.h"
#include "nice/interfaces.h"
#include "nice/punch.h"

namespace minirtc {
using namespace punch;
namespace {
constexpr uint32_t kAckReserve = 32;
constexpr int64_t kInterfaceCheckIntervalUs = 100000;
constexpr int64_t kDirectProbeIntervalMs = 200;

NiceAddress Address(const std::string& ip, uint16_t port) {
  NiceAddress a;
  nice_address_init(&a);
  if (nice_address_set_from_string(&a, ip.c_str()))
    nice_address_set_port(&a, port);
  return a;
}

std::string Ip(const NiceAddress& a) {
  char ip[NICE_ADDRESS_STRING_LEN] = {};
  nice_address_to_string(&a, ip);
  return ip;
}

std::string Nonce(const Probe& p) {
  return std::string(reinterpret_cast<const char*>(p.nonce.data()),
                     p.nonce.size());
}

PunchRuntimeOptions MakeLegacyOptions(bool offer, uint64_t epoch,
                                      PunchMappingSnapshot snapshot,
                                      int64_t deadline_ms, uint64_t log_id,
                                      bool retry_enabled,
                                      bool allow_stable_pair) {
  PunchRuntimeOptions opts;
  opts.offer = offer;
  opts.epoch = epoch;
  opts.deadline_ms = deadline_ms;
  opts.log_id = log_id;
  opts.retry_enabled = retry_enabled;
  opts.allow_stable_pair = allow_stable_pair;
  opts.v2_enabled = false;
  opts.standalone = false;
  opts.selected_local_ip = snapshot.local_ip;
  opts.snapshots.push_back(std::move(snapshot));
  return opts;
}
}  // namespace

PunchRuntime::PunchRuntime(NiceAgent* a, guint stream, bool offer,
                           uint64_t epoch, const PunchConfig& config,
                           const Keys& keys, Id generation,
                           PunchMappingSnapshot snapshot, int64_t deadline,
                           uint64_t log_id, bool retry_enabled,
                           bool allow_stable_pair)
    : PunchRuntime(a, stream, config, keys, generation,
                   MakeLegacyOptions(offer, epoch, std::move(snapshot),
                                     deadline, log_id, retry_enabled,
                                     allow_stable_pair)) {}

PunchRuntime::PunchRuntime(NiceAgent* a, guint stream,
                           const PunchConfig& config, const Keys& keys,
                           Id generation, PunchRuntimeOptions options)
    : agent_(a),
      stream_(stream),
      offer_(options.offer),
      retry_enabled_(options.retry_enabled),
      allow_stable_pair_(options.allow_stable_pair),
      v2_enabled_(options.v2_enabled && config.v2_enabled()),
      standalone_(options.standalone),
      relay_established_(options.relay_established),
      double_nat_detected_(options.double_nat_detected),
      detected_nat_hops_(options.detected_nat_hops),
      epoch_(options.epoch),
      log_id_(options.log_id),
      initial_control_sequence_(options.initial_control_sequence == 0
                                    ? 1u
                                    : options.initial_control_sequence),
      min_remote_hello_seq_(options.min_remote_hello_seq),
      local_config_(config),
      agreed_(config),
      keys_(keys),
      generation_(generation),
      selected_local_ip_(std::move(options.selected_local_ip)),
      preferred_local_ip_(std::move(options.preferred_local_ip)),
      snapshots_(std::move(options.snapshots)),
      local_tcp_info_(std::move(options.local_tcp_info)),
      on_remote_tcp_info_(std::move(options.on_remote_tcp_info)),
      refresh_base_port_hook_(std::move(options.refresh_base_port_hook)),
      on_stopped_(std::move(options.on_stopped)),
      control_sender_(std::move(options.control_sender)),
      on_inband_observed_addr_(std::move(options.on_inband_observed_addr)),
      local_udp_blocked_(options.local_udp_blocked),
      on_remote_udp_blocked_(std::move(options.on_remote_udp_blocked)),
      firewall_probe_targets_(std::move(options.firewall_probe_targets)),
      original_deadline_(options.deadline_ms),
      ignore_existing_direct_pair_(options.ignore_existing_direct_pair) {
  if (!snapshots_.empty()) {
    snapshot_ = snapshots_.front();
    base_ = Address(snapshot_.local_ip, snapshot_.local_port);
    base_foundation_ = snapshot_.foundation;
    base_interface_ = QueryBaseInterface();
    base_interface_alive_ = base_interface_ != 0;
  }
  {
    std::lock_guard<std::mutex> lock(diag_mutex_);
    diag_.standalone = standalone_;
    diag_.stage = "idle";
    diag_.local_udp_blocked = options.local_udp_blocked;
  }
  InitNegotiation();
}

void PunchRuntime::SetLocalUdpBlocked(bool blocked) {
  local_udp_blocked_.store(blocked, std::memory_order_release);
  std::lock_guard<std::mutex> lock(diag_mutex_);
  diag_.local_udp_blocked = blocked;
}

bool PunchRuntime::local_udp_blocked() const {
  return local_udp_blocked_.load(std::memory_order_acquire);
}

bool PunchRuntime::peer_udp_blocked() const {
  return peer_udp_blocked_.load(std::memory_order_acquire);
}

PunchRuntime::AnchorTargetSlot PunchRuntime::SelectAnchorWeightedTarget(
    size_t ip_count, size_t port_count, size_t& weighted_slot,
    size_t& primary_port_cursor, size_t& secondary_cursor, bool uniform_mode) {
  AnchorTargetSlot res{};
  if (ip_count == 0 || port_count == 0) return res;
  if (ip_count == 1) {
    res.ip_index = 0;
    res.port_index = primary_port_cursor % port_count;
    ++primary_port_cursor;
    if (primary_port_cursor >= port_count) {
      primary_port_cursor = 0;
      res.primary_wave_completed = true;
    }
    return res;
  }
  if (uniform_mode) {
    // 1:1 uniform round-robin across all peer egress IPs after initial 3:1
    // waves see zero hits, preventing a rotated/stale cached preferred egress
    // IP at index 0 from starving active carrier CGNAT egress IPs.
    const size_t slot = weighted_slot++;
    res.ip_index = slot % ip_count;
    if (res.ip_index == 0) {
      res.port_index = primary_port_cursor % port_count;
      ++primary_port_cursor;
      if (primary_port_cursor >= port_count) {
        primary_port_cursor = 0;
        res.primary_wave_completed = true;
      }
    } else {
      const size_t sec_ips = ip_count - 1u;
      res.port_index = (secondary_cursor / sec_ips) % port_count;
      ++secondary_cursor;
    }
    return res;
  }
  // 3:1 weighted scheduling across primary egress IP (75%) and secondary
  // egress IPs (25% round-robin), keeping full port coverage on primary IP.
  const size_t slot = weighted_slot++ % 4u;
  if (slot < 3u) {
    res.ip_index = 0;
    res.port_index = primary_port_cursor % port_count;
    ++primary_port_cursor;
    if (primary_port_cursor >= port_count) {
      primary_port_cursor = 0;
      res.primary_wave_completed = true;
    }
  } else {
    const size_t sec_ips = ip_count - 1u;
    res.ip_index = 1u + (secondary_cursor % sec_ips);
    res.port_index = (secondary_cursor / sec_ips) % port_count;
    ++secondary_cursor;
  }
  return res;
}

bool PunchRuntime::ShouldWaitPrepareConnectedState(
    bool standalone, bool relay_established, NiceComponentState state,
    int64_t now_ms, int64_t& wait_start_ms) {
  constexpr int64_t kRelayConnectedWaitCapMs = 3000;
  if (standalone || state != NICE_COMPONENT_STATE_CONNECTED) {
    wait_start_ms = 0;
    return false;
  }
  if (!relay_established) {
    return true;
  }
  if (wait_start_ms == 0) {
    wait_start_ms = now_ms;
    return true;
  }
  return (now_ms - wait_start_ms) < kRelayConnectedWaitCapMs;
}

size_t PunchRuntime::MergeDiscoveredPeerIps(
    std::vector<std::string>& peer_ips,
    const std::vector<std::string>& prflx_ips,
    const std::vector<std::string>& srflx_ips,
    const std::vector<std::string>& tcp_ips,
    const std::set<std::string>& other_nic_public_ips, uint8_t peer_family,
    bool remote_is_multi_nic, bool allow_tcp_ips, size_t max_ips) {
  size_t added = 0;
  auto try_add = [&](const std::string& ip) {
    if (peer_ips.size() >= max_ips || ip.empty()) return;
    if (!IsPublicAddressForPunch(ip)) return;
    if (peer_family != 0 && DetectIpFamily(ip) != peer_family) return;
    if (other_nic_public_ips.count(ip) != 0) return;
    if (std::find(peer_ips.begin(), peer_ips.end(), ip) != peer_ips.end()) {
      return;
    }
    peer_ips.push_back(ip);
    ++added;
  };
  // Always merge STUN-authenticated PRFLX public IPs even on multi-NIC peers:
  // libnice literally received UDP traffic from this egress IP on this session.
  for (const auto& ip : prflx_ips) try_add(ip);
  // Merge TCP STUN egress IPs advertised on the peer's primary NIC.
  if (allow_tcp_ips) {
    for (const auto& ip : tcp_ips) try_add(ip);
  }
  // Keep SRFLX candidate merging scoped to single-NIC ECMP peers so separate
  // NICs' SRFLX addresses remain isolated to their own candidate pairs.
  if (!remote_is_multi_nic) {
    for (const auto& ip : srflx_ips) try_add(ip);
  }
  return added;
}

bool PunchRuntime::ObserveRemotePrflxIp(const std::string& ip) {
  if (stopped_ || !v2_plan_ || peer_ip_.empty() || ip.empty() ||
      peer_ips_.size() >= 16u) {
    return false;
  }
  const uint8_t peer_family = DetectIpFamily(peer_ip_);
  if (!IsPublicAddressForPunch(ip) ||
      (peer_family != 0 && DetectIpFamily(ip) != peer_family) ||
      other_nic_public_ips_.count(ip) != 0) {
    return false;
  }
  if (std::find(peer_ips_.begin(), peer_ips_.end(), ip) != peer_ips_.end()) {
    return false;
  }
  if (nice_agent_punch_get_v2_abi() >= 3) {
    NiceAddress allow_addr = Address(ip, 0);
    if (!nice_agent_punch_allow_peer_ip(agent_, stream_, 1, &allow_addr)) {
      return false;
    }
  }
  peer_ips_.push_back(ip);
  ++dynamic_peer_ips_learned_;
  {
    std::lock_guard<std::mutex> lock(diag_mutex_);
    diag_.multi_egress_ip_count = static_cast<uint32_t>(peer_ips_.size());
  }
  LOG_INFO(
      "ICE punch v2 session={:016x} event=prflx-peer-ip-merged ip={} "
      "total_ips={}",
      log_id_, ip, peer_ips_.size());
  return true;
}

int64_t PunchRuntime::ComputeAnchorWaveRerollDelayMs(uint32_t control_rtt_ms) {
  const int64_t rtt = control_rtt_ms > 0 ? static_cast<int64_t>(control_rtt_ms)
                                         : 120;
  return std::clamp<int64_t>(rtt, 80, 400);
}

uint32_t PunchRuntime::ComputeNextAimdPps(uint32_t current_pps,
                                          uint32_t target_pps,
                                          uint32_t consecutive_send_errors,
                                          uint32_t rx_delta) {
  if (target_pps == 0) return current_pps;
  if (current_pps >= target_pps) return target_pps;
  if (consecutive_send_errors > 0) return current_pps;
  const uint32_t step = (rx_delta > 0) ? 40u : 20u;
  return std::min<uint32_t>(target_pps, current_pps + step);
}

bool PunchRuntime::ShouldHoldPreferredPairOnEpoch(
    size_t pair_index, PunchStrategy strategy, uint32_t epochs_spent_on_pair,
    bool is_preferred_nic) {
  return pair_index == 0 && strategy == PunchStrategy::ConeRandom &&
         is_preferred_nic && epochs_spent_on_pair < 2u;
}

bool PunchRuntime::IsSymmetricPreferredPair0(
    const std::vector<RankedPunchPair>& ranked) {
  if (ranked.size() <= 1u) return false;
  return ranked[0].offer.nic_cost <= 20u || ranked[0].answer.nic_cost <= 20u;
}

PunchStrategy PunchRuntime::FallbackStrategyAfterLinear(PunchStrategy current) {
  switch (current) {
    case PunchStrategy::ConeLinear:
      return PunchStrategy::ConeRandom;
    case PunchStrategy::LinearLinear:
    case PunchStrategy::LinearRandom:
      return PunchStrategy::RandomRandom;
    default:
      return current;
  }
}

void PunchRuntime::InitNegotiation() {
  PunchNegotiation::Hooks hooks;
  hooks.send = [this](const Bytes& b) {
    ++control_tx_;
    if (control_sender_) {
      if (!control_sender_(b)) {
        ++control_tx_errors_;
      } else {
        control_tx_bytes_ += static_cast<uint32_t>(b.size());
      }
      return;
    }
    const int sent =
        nice_agent_send(agent_, stream_, 1, static_cast<guint>(b.size()),
                        reinterpret_cast<const gchar*>(b.data()));
    if (sent != static_cast<int>(b.size()))
      ++control_tx_errors_;
    else
      control_tx_bytes_ += static_cast<uint32_t>(b.size());
  };
  hooks.remote_hello = [this](const Json& hello, int64_t now) {
    remote_hello_ = hello;
    size_t remote_v4 = 0;
    size_t remote_v6 = 0;
    std::string remote_primary_nat = "unknown";
    if (IsV2Hello(hello) && hello.contains("candidates") &&
        hello["candidates"].is_array()) {
      for (const auto& cand : hello["candidates"]) {
        if (cand.value("family", 4) == 6) {
          ++remote_v6;
        } else {
          ++remote_v4;
        }
      }
      if (!hello["candidates"].empty()) {
        remote_primary_nat = hello["candidates"][0].value("nat", "unknown");
      }
    }
    LOG_INFO(
        "ICE punch session={:016x} event=peer-hello v2={} v4={} v6={} "
        "primary_nat={} has_tcp={}",
        log_id_, IsV2Hello(hello), remote_v4, remote_v6, remote_primary_nat,
        hello.contains("tcp"));
    int64_t age = 0;
    peer_observed_ports_.clear();
    peer_observed_ports_by_ip_.clear();
    for (const auto& sample : hello["samples"]) {
      age = std::max(age, sample["age_ms"].get<int64_t>());
      if (sample.contains("port") && sample["port"].is_number_integer()) {
        const int64_t sp = sample["port"].get<int64_t>();
        if (sp >= 1024 && sp <= 65535) {
          peer_observed_ports_.push_back(static_cast<uint16_t>(sp));
          const std::string sip = sample.value("ip", std::string{});
          if (!sip.empty()) {
            peer_observed_ports_by_ip_[sip].push_back(static_cast<uint16_t>(sp));
          }
        }
      }
    }
    const int64_t max_age = IsV2Hello(hello)
                                ? local_config_.v2_mapping_sample_max_age_ms
                                : local_config_.mapping_sample_max_age_ms;
    remote_snapshot_deadline_ = now + max_age - age;
    if (IsV2Hello(hello) && !hello["candidates"].empty()) {
      for (const auto& cand : hello["candidates"]) {
        if (cand.contains("port") && cand["port"].is_number_integer()) {
          const int64_t cp = cand["port"].get<int64_t>();
          if (cp >= 1024 && cp <= 65535) {
            const std::string cip = cand.value("ip", std::string{});
            if (!cip.empty()) {
              peer_observed_ports_by_ip_[cip].push_back(static_cast<uint16_t>(cp));
            }
            if (hello["candidates"].size() == 1) {
              peer_observed_ports_.push_back(static_cast<uint16_t>(cp));
            }
          }
        }
      }
      const auto& primary = hello["candidates"][0];
      std::lock_guard<std::mutex> lock(diag_mutex_);
      diag_.remote_nat_type = primary.value("nat", "unknown");
      diag_.remote_nat_step = primary.value("step", 0);
      if (primary.contains("filter") && primary["filter"].is_string()) {
        diag_.remote_nat_filter = primary["filter"].get<std::string>();
      }
    }
    if (!peer_observed_ports_.empty()) {
      const auto band = InferPortAllocationBand(peer_observed_ports_);
      if (band != PortAllocationBand::Unknown) {
        std::lock_guard<std::mutex> lock(diag_mutex_);
        diag_.port_band_hint = PortAllocationBandName(band);
      }
    }
    if (IsV2Hello(hello) && hello.contains("tcp") && hello["tcp"].is_object() &&
        on_remote_tcp_info_) {
      const auto& tcp = hello["tcp"];
      const auto local_ips = CollectLocalIps();
      PunchTcpHelloInfo info;
      info.ip = tcp.value("ip", "");
      info.port = tcp.value("port", static_cast<uint16_t>(0));
      info.nat_type = ParseTcpNatType(tcp.value("nat", "unknown"));
      if (tcp.contains("step") && tcp["step"].is_number_integer()) {
        info.port_step = tcp["step"].get<int32_t>();
      }
      if (info.valid() &&
          IsAllowedPunchTargetIp(info.ip, local_ips,
                                 /*allow_same_lan=*/true)) {
        const uint8_t tcp_family = DetectIpFamily(info.ip);
        if (tcp.contains("extra_ips") && tcp["extra_ips"].is_array()) {
          for (const auto& eip : tcp["extra_ips"]) {
            if (eip.is_string() && info.extra_ips.size() < 15) {
              const auto extra = eip.get<std::string>();
              if (IsPublicAddressForPunch(extra) &&
                  DetectIpFamily(extra) == tcp_family && extra != info.ip &&
                  std::find(info.extra_ips.begin(), info.extra_ips.end(),
                            extra) == info.extra_ips.end()) {
                info.extra_ips.push_back(extra);
              }
            }
          }
        }
        on_remote_tcp_info_(info);
      }
    }
    if (IsV2Hello(hello) && IsPeerUdpBlocked(hello)) {
      peer_udp_blocked_.store(true, std::memory_order_release);
      {
        std::lock_guard<std::mutex> lock(diag_mutex_);
        diag_.peer_udp_blocked = true;
      }
      LOG_INFO("ICE punch session={:016x} event=peer-udp-blocked", log_id_);
      if (on_remote_udp_blocked_) {
        on_remote_udp_blocked_(true);
      }
    }
  };
  hooks.plan = [this](const Json& local, const Json& remote) {
    const Json& offer_h = offer_ ? local : remote;
    const Json& answer_h = offer_ ? remote : local;
    if (v2_enabled_ && IsV2Hello(offer_h) && IsV2Hello(answer_h)) {
      return MakePunchPlanV2(offer_h, answer_h, /*pair_index=*/0,
                             /*epoch_index=*/0);
    }
    return MakePunchPlan(offer_h, answer_h, allow_stable_pair_);
  };
  hooks.prepare = [this](const Json& p) { return Prepare(p); };
  hooks.poll_prepare = [this]() { return PrepareBatch(); };
  hooks.start = [this](const Id& id, const Json&, int64_t t) { Start(id, t); };
  hooks.stage_changed = [this](const char* stage) {
    LOG_DEBUG("ICE punch session={:016x} event=stage stage={}", log_id_, stage);
    if (stage) RefreshDiagnosticsStage(stage);
  };
  hooks.stop = [this](const std::string& reason) { Stop(reason, false); };
  hooks.random_round = [](Id& r) {
    return RAND_bytes(r.data(), static_cast<int>(r.size())) == 1;
  };
  negotiation_ = std::make_unique<PunchNegotiation>(
      offer_, generation_, keys_, std::move(hooks), initial_control_sequence_,
      min_remote_hello_seq_);
}

PunchRuntime::~PunchRuntime() { Stop("disconnect", false, true, false); }

PunchDiagnostics PunchRuntime::Diagnostics(int64_t now_ms) const {
  std::lock_guard<std::mutex> lock(diag_mutex_);
  auto copy = diag_;
  if (started_at_ms_ > 0 && now_ms >= started_at_ms_ && !stopped_) {
    copy.elapsed_ms = static_cast<uint32_t>(
        std::min<int64_t>(UINT32_MAX, now_ms - started_at_ms_));
  }
  return copy;
}

void PunchRuntime::RefreshDiagnosticsStage(const std::string& stage) {
  std::lock_guard<std::mutex> lock(diag_mutex_);
  diag_.stage = stage;
}

bool PunchRuntime::Begin(int64_t now) {
  started_at_ms_ = now;
  has_ignored_direct_pair_ = false;
  if (ignore_existing_direct_pair_) {
    NiceCandidate *local = nullptr, *remote = nullptr;
    if (nice_agent_get_selected_pair(agent_, stream_, 1, &local, &remote) &&
        local && remote && local->type != NICE_CANDIDATE_TYPE_RELAYED &&
        remote->type != NICE_CANDIDATE_TYPE_RELAYED) {
      ignored_direct_local_ = local->addr;
      ignored_direct_remote_ = remote->addr;
      has_ignored_direct_pair_ = true;
    }
  }
  const int64_t remaining = original_deadline_ - now;
  LOG_DEBUG(
      "ICE punch session={:016x} event=begin sdp_role={} v2={} standalone={} "
      "snapshots={} remaining_ms={} retry={}",
      log_id_, offer_ ? "offer" : "answer", v2_enabled_, standalone_,
      snapshots_.size(), remaining, retry_enabled_);
  std::optional<Json> hello;
  if (v2_enabled_) {
    const int64_t clamped_remaining = std::min<int64_t>(remaining, 300000);
    const PunchTcpHelloInfo* tcp_ptr =
        local_tcp_info_.valid() ? &local_tcp_info_ : nullptr;
    hello = PunchHelloV2(snapshots_, local_config_, epoch_, now,
                         clamped_remaining, selected_local_ip_, tcp_ptr,
                         local_udp_blocked_.load(std::memory_order_acquire));
    if (hello && !(*hello)["candidates"].empty()) {
      const auto& primary = (*hello)["candidates"][0];
      std::lock_guard<std::mutex> lock(diag_mutex_);
      diag_.local_nat_type = primary.value("nat", "unknown");
      diag_.local_nat_step = primary.value("step", 0);
      if (primary.contains("filter") && primary["filter"].is_string()) {
        diag_.local_nat_filter = primary["filter"].get<std::string>();
      }
    }
  }
  if (!hello) {
    const int64_t clamped_remaining = std::min<int64_t>(remaining, 30000);
    hello = PunchHello(snapshot_, local_config_, epoch_, now, clamped_remaining,
                       retry_enabled_);
    if (hello) {
      const auto mapping = ClassifyPunchMapping(
          snapshot_, epoch_, now, local_config_.mapping_sample_max_age_ms);
      std::lock_guard<std::mutex> lock(diag_mutex_);
      diag_.local_nat_type = mapping == PunchMapping::StableObserved
                                 ? "cone"
                                 : mapping == PunchMapping::DependentObserved
                                       ? "random-symmetric"
                                       : "unknown";
    }
  }
  if (!hello) {
    LOG_INFO(
        "ICE punch session={:016x} event=begin-ineligible sdp_role={} v2={} "
        "standalone={} snapshots={} remaining_ms={}",
        log_id_, offer_ ? "offer" : "answer", v2_enabled_, standalone_,
        snapshots_.size(), remaining);
    Stop("ineligible", false);
    return false;
  }
  size_t local_v4 = 0;
  size_t local_v6 = 0;
  std::string local_primary_nat = "unknown";
  if (IsV2Hello(*hello) && hello->contains("candidates") &&
      (*hello)["candidates"].is_array()) {
    for (const auto& cand : (*hello)["candidates"]) {
      if (cand.value("family", 4) == 6) {
        ++local_v6;
      } else {
        ++local_v4;
      }
    }
    if (!(*hello)["candidates"].empty()) {
      local_primary_nat = (*hello)["candidates"][0].value("nat", "unknown");
    }
  }
  LOG_INFO(
      "ICE punch session={:016x} event=begin sdp_role={} v2={} standalone={} "
      "v4={} v6={} primary_nat={} has_tcp={} remaining_ms={}",
      log_id_, offer_ ? "offer" : "answer", IsV2Hello(*hello), standalone_,
      local_v4, local_v6, local_primary_nat, hello->contains("tcp"), remaining);
  local_hello_ = *hello;
  return negotiation_->Begin(*hello, now, original_deadline_);
}

guint PunchRuntime::QueryBaseInterface() {
  const auto started = g_get_monotonic_time();
  const auto index = nice_interfaces_get_if_index_by_addr(&base_);
  last_interface_query_us_ = started;
  return index;
}

bool PunchRuntime::BaseAlive(bool refresh_interface) {
  const auto started = g_get_monotonic_time();
  if (refresh_interface ||
      started - last_interface_query_us_ >= kInterfaceCheckIntervalUs) {
    base_interface_alive_ = QueryBaseInterface() == base_interface_;
  }
  bool found = false;
  if (base_interface_ && base_interface_alive_) {
    GSList* candidates = nice_agent_get_local_candidates(agent_, stream_, 1);
    for (auto* i = candidates; i; i = i->next) {
      const auto* c = static_cast<NiceCandidate*>(i->data);
      if (c->type == NICE_CANDIDATE_TYPE_HOST &&
          c->transport == NICE_CANDIDATE_TRANSPORT_UDP &&
          nice_address_equal(&c->addr, &base_) &&
          (base_foundation_.empty() || c->foundation == base_foundation_))
        found = true;
    }
    g_slist_free_full(candidates,
                      reinterpret_cast<GDestroyNotify>(nice_candidate_free));
  }
  return found;
}

std::vector<std::string> PunchRuntime::CollectLocalIps() const {
  std::vector<std::string> ips;
  const std::string base_ip = Ip(base_);
  if (!base_ip.empty() && !IsDisallowedSpecialIp(base_ip)) {
    ips.push_back(base_ip);
  }
  for (const auto& s : snapshots_) {
    if (!s.local_ip.empty() && !IsDisallowedSpecialIp(s.local_ip) &&
        std::find(ips.begin(), ips.end(), s.local_ip) == ips.end()) {
      ips.push_back(s.local_ip);
    }
  }
  return ips;
}

bool PunchRuntime::Prepare(const Json& p) {
  if (IsV2Plan(p)) return PrepareV2(p);

  const auto now = g_get_monotonic_time() / 1000;
  const bool observation_valid =
      ClassifyPunchMapping(snapshot_, epoch_, now,
                           local_config_.mapping_sample_max_age_ms) !=
      PunchMapping::Unknown;
  const auto reject = [this](const char* reason) {
    (void)this;
    (void)reason;
    LOG_DEBUG("ICE punch session={:016x} event=prepare-failed reason={}",
              log_id_, reason);
    return false;
  };
  if (stopped_ || prepare_socket_count_ || !endpoints_.empty())
    return reject("already-prepared");
  if (!BaseAlive(true)) return reject("base-unavailable");
  if (!observation_valid) return reject("local-mapping-unusable");
  if (now >= remote_snapshot_deadline_) return reject("peer-mapping-expired");
  v2_plan_ = false;
  stable_pair_ = IsStablePairPlan(p);
  pool_ = (p["anchor"] == "offer") != offer_;
  anchor_ = Address(p["anchor_endpoint"]["ip"], p["anchor_endpoint"]["port"]);
  peer_ip_ = pool_ ? Ip(anchor_) : p["peer_ip"].get<std::string>();
  const auto local_ips = CollectLocalIps();
  if (IsDisallowedSpecialIp(Ip(anchor_)) ||
      !IsAllowedPunchTargetIp(peer_ip_, local_ips, /*allow_same_lan=*/true)) {
    return reject("disallowed-peer-ip");
  }
  peer_ips_.clear();
  peer_ips_.push_back(peer_ip_);
  bool known_ip = false, known_anchor = !pool_;
  GSList* remote = nice_agent_get_remote_candidates(agent_, stream_, 1);
  for (auto* i = remote; i; i = i->next) {
    const auto* c = static_cast<NiceCandidate*>(i->data);
    if (c->type == NICE_CANDIDATE_TYPE_RELAYED ||
        c->transport != NICE_CANDIDATE_TRANSPORT_UDP)
      continue;
    if (Ip(c->addr) == peer_ip_) {
      known_ip = true;
      excluded_ports_.insert(nice_address_get_port(&c->addr));
    }
    if (nice_address_equal(&c->addr, &anchor_)) known_anchor = true;
  }
  g_slist_free_full(remote,
                    reinterpret_cast<GDestroyNotify>(nice_candidate_free));
  if (!known_ip) return reject("peer-ip-missing");
  if (!known_anchor) return reject("anchor-candidate-missing");
  round_ = negotiation_->round();
  const auto& b = p["budget"];
  agreed_.pool_size = b["pool_size"];
  agreed_.target_port_count = b["target_port_count"];
  agreed_.probe_pps = b["probe_pps"];
  agreed_.burst_packets = b["burst_packets"];
  agreed_.pool_probe_rounds = b["pool_probe_rounds"];
  agreed_.round_duration_ms = p["duration_ms"];
  agreed_.ice_finish_reserve_ms = b["ice_finish_reserve_ms"];
  agreed_.probe_packet_budget = b["probe_packet_budget"];
  agreed_.control_packet_budget = b["control_packet_budget"];
  agreed_.promoted_endpoint_limit = b["promoted_endpoint_limit"];
  if (!agreed_.Validate() ||
      !MakePunchDeadlines(now, original_deadline_, agreed_.round_duration_ms,
                          agreed_.ice_finish_reserve_ms)
           .probe)
    return reject("budget-or-window");
  lease_ = std::make_unique<PunchRoundLease>(PunchProcessBudget::Shared());
  if (!lease_->id()) return reject("process-budget");
  if (!pool_) {
    const auto count =
        std::min(agreed_.target_port_count,
                 PunchProbeBudget::ProbeLimit(agreed_, kAckReserve));
    ports_ = SamplePunchPorts(count, excluded_ports_, SecurePunchRandom);
    if (ports_.size() != count) return reject("port-sampling");
    excluded_ports_.insert(ports_.begin(), ports_.end());
  }
  prepare_socket_count_ = pool_ ? agreed_.sockets() : 1;
  prepare_connected_wait_start_ms_ = 0;
  {
    std::lock_guard<std::mutex> lock(diag_mutex_);
    diag_.strategy = stable_pair_ ? "cone-cone-v1" : "cone-sym-v1";
  }
  LOG_DEBUG(
      "ICE punch session={:016x} event=prepare role={} anchor={}:{} "
      "socket_target={} sampled_ports={} stable_pair={}",
      log_id_, pool_ ? "pool" : "anchor", Ip(anchor_),
      nice_address_get_port(&anchor_), prepare_socket_count_, ports_.size(),
      stable_pair_);
  return true;
}

bool PunchRuntime::PrepareV2(const Json& p) {
  const auto now = g_get_monotonic_time() / 1000;
  const auto reject = [this](const char* reason) {
    (void)this;
    (void)reason;
    LOG_INFO("ICE punch v2 session={:016x} event=prepare-failed reason={}",
             log_id_, reason);
    return false;
  };
  if (stopped_ || prepare_socket_count_ || !endpoints_.empty())
    return reject("already-prepared");

  v2_plan_ = true;
  strategy_ = ParsePunchStrategy(p["strategy"].get<std::string>());
  if (strategy_ == PunchStrategy::None) return reject("unknown-strategy");
  local_role_ = p[offer_ ? "offer_role" : "answer_role"].get<std::string>();
  dual_pool_ = p["dual_pool"].get<bool>();
  allow_new_remote_ = p["allow_new_remote"].get<bool>();
  pool_ = (local_role_ == "pool" || local_role_ == "dual-linear" ||
           local_role_ == "dual-random");

  // Switch active local base to the deterministically selected NIC/family group.
  const auto& local_ep = p[offer_ ? "offer_local" : "answer_local"];
  const std::string local_ip = local_ep["ip"].get<std::string>();
  const uint16_t local_port = local_ep["port"].get<uint16_t>();
  base_ = Address(local_ip, local_port);
  base_foundation_.clear();
  for (const auto& s : snapshots_) {
    if (s.local_ip == local_ip && s.local_port == local_port) {
      snapshot_ = s;
      base_foundation_ = s.foundation;
      break;
    }
  }
  base_interface_ = QueryBaseInterface();
  base_interface_alive_ = base_interface_ != 0;
  if (!BaseAlive(true)) return reject("base-unavailable");

  const auto& remote_ep = p[offer_ ? "answer_endpoint" : "offer_endpoint"];
  peer_endpoint_ =
      Address(remote_ep["ip"].get<std::string>(), remote_ep["port"].get<uint16_t>());
  anchor_ = Address(p["anchor_endpoint"]["ip"].get<std::string>(),
                    p["anchor_endpoint"]["port"].get<uint16_t>());
  peer_ip_ = Ip(peer_endpoint_);
  const auto local_ips = CollectLocalIps();
  if (IsDisallowedSpecialIp(Ip(anchor_)) ||
      !IsAllowedPunchTargetIp(peer_ip_, local_ips, /*allow_same_lan=*/true)) {
    return reject("disallowed-peer-ip");
  }
  peer_ips_.clear();
  peer_ips_.push_back(peer_ip_);
  const uint8_t peer_family = DetectIpFamily(peer_ip_);
  const char* peer_extra_key =
      offer_ ? "answer_extra_ips" : "offer_extra_ips";
  if (p.contains(peer_extra_key) && p[peer_extra_key].is_array()) {
    for (const auto& item : p[peer_extra_key]) {
      if (!item.is_string() || peer_ips_.size() >= 16) continue;
      const auto eip = item.get<std::string>();
      // Never accept loopback, link-local/metadata, multicast, unspecified,
      // RFC 2544, or cross-network RFC1918/CGNAT addresses in extra_ips.
      if (IsPublicAddressForPunch(eip) && DetectIpFamily(eip) == peer_family &&
          std::find(peer_ips_.begin(), peer_ips_.end(), eip) ==
              peer_ips_.end()) {
        peer_ips_.push_back(eip);
      }
    }
  }
  const char* peer_filter_key = offer_ ? "answer_filter" : "offer_filter";
  const char* local_filter_key = offer_ ? "offer_filter" : "answer_filter";
  peer_nat_filter_ = p.contains(peer_filter_key) && p[peer_filter_key].is_string()
                         ? ParseNatFilterType(p[peer_filter_key].get<std::string>())
                         : NatFilterType::Unknown;
  local_nat_filter_ =
      p.contains(local_filter_key) && p[local_filter_key].is_string()
          ? ParseNatFilterType(p[local_filter_key].get<std::string>())
          : NatFilterType::Unknown;

  peer_port_step_ =
      p[offer_ ? "answer_port_step" : "offer_port_step"].get<int>();
  peer_port_jitter_ =
      p[offer_ ? "answer_port_jitter" : "offer_port_jitter"].get<int>();

  // Security check: prefer matching a known non-relayed UDP remote candidate;
  // merge additional public same-family UDP egress IPs learned via ICE remote
  // candidates ONLY for single-NIC ECMP peers (never mix other NICs' UDP or
  // TCP passive srflx IPs into the active candidate pair's peer_ips_).
  const std::string remote_local_ip =
      p[offer_ ? "answer_local" : "offer_local"]["ip"].get<std::string>();
  std::set<std::string> other_nic_public_ips;
  if (IsV2Hello(remote_hello_) && !remote_local_ip.empty() &&
      remote_hello_.contains("candidates") &&
      remote_hello_["candidates"].is_array()) {
    std::set<std::string> active_set(peer_ips_.begin(), peer_ips_.end());
    for (const auto& cand : remote_hello_["candidates"]) {
      if (!cand.is_object()) continue;
      const std::string clocal = cand.value("local_ip", std::string{});
      if (clocal.empty() || clocal == remote_local_ip) continue;
      const std::string cip = cand.value("ip", std::string{});
      if (!cip.empty() && active_set.count(cip) == 0) {
        other_nic_public_ips.insert(cip);
      }
      if (cand.contains("extra_ips") && cand["extra_ips"].is_array()) {
        for (const auto& item : cand["extra_ips"]) {
          if (!item.is_string()) continue;
          const auto eip = item.get<std::string>();
          if (!eip.empty() && active_set.count(eip) == 0) {
            other_nic_public_ips.insert(eip);
          }
        }
      }
    }
  }
  other_nic_public_ips_ = other_nic_public_ips;
  bool known_ip = false;
  bool has_any_remote_candidate = false;
  std::set<std::string> udp_remote_candidate_ips;
  std::set<std::string> remote_host_ips;
  std::vector<std::string> discovered_prflx_ips;
  std::vector<std::string> discovered_srflx_ips;
  GSList* remote = nice_agent_get_remote_candidates(agent_, stream_, 1);
  for (auto* i = remote; i; i = i->next) {
    has_any_remote_candidate = true;
    const auto* c = static_cast<NiceCandidate*>(i->data);
    if (c->type == NICE_CANDIDATE_TYPE_RELAYED) continue;
    const std::string cip = Ip(c->addr);
    if (c->transport == NICE_CANDIDATE_TRANSPORT_UDP) {
      udp_remote_candidate_ips.insert(cip);
      if (c->type == NICE_CANDIDATE_TYPE_HOST &&
          DetectIpFamily(cip) == peer_family) {
        remote_host_ips.insert(cip);
      }
      if (std::find(peer_ips_.begin(), peer_ips_.end(), cip) !=
          peer_ips_.end()) {
        known_ip = true;
        const uint16_t rp = nice_address_get_port(&c->addr);
        known_remote_ports_.insert(rp);
        excluded_ports_.insert(rp);
      }
      if (c->type == NICE_CANDIDATE_TYPE_PEER_REFLEXIVE &&
          IsPublicAddressForPunch(cip) && DetectIpFamily(cip) == peer_family &&
          other_nic_public_ips.count(cip) == 0 &&
          std::find(discovered_prflx_ips.begin(), discovered_prflx_ips.end(),
                    cip) == discovered_prflx_ips.end()) {
        discovered_prflx_ips.push_back(cip);
      } else if (c->type == NICE_CANDIDATE_TYPE_SERVER_REFLEXIVE &&
                 IsPublicAddressForPunch(cip) &&
                 DetectIpFamily(cip) == peer_family &&
                 other_nic_public_ips.count(cip) == 0 &&
                 std::find(discovered_srflx_ips.begin(),
                           discovered_srflx_ips.end(),
                           cip) == discovered_srflx_ips.end()) {
        discovered_srflx_ips.push_back(cip);
      }
    }
  }
  g_slist_free_full(remote,
                    reinterpret_cast<GDestroyNotify>(nice_candidate_free));
  if (!known_ip && allow_new_remote_ && has_any_remote_candidate &&
      IsPublicAddressForPunch(peer_ip_) &&
      nice_agent_punch_get_v2_abi() >= 3) {
    NiceAddress allow_addr = Address(peer_ip_, 0);
    if (nice_agent_punch_allow_peer_ip(agent_, stream_, 1, &allow_addr)) {
      known_ip = true;
    }
  }
  if (!known_ip) return reject("peer-ip-missing");
  const bool remote_is_multi_nic =
      IsV2Hello(remote_hello_) &&
      (remote_host_ips.size() > 1 || !other_nic_public_ips.empty());
  std::vector<std::string> remote_tcp_ips;
  bool allow_remote_tcp_ips = false;
  if (IsV2Hello(remote_hello_) && remote_hello_.contains("tcp") &&
      remote_hello_["tcp"].is_object()) {
    bool is_remote_primary_nic = true;
    if (!remote_local_ip.empty() && remote_hello_.contains("candidates") &&
        remote_hello_["candidates"].is_array() &&
        !remote_hello_["candidates"].empty()) {
      const std::string primary_remote_local =
          remote_hello_["candidates"][0].value("local_ip", std::string{});
      is_remote_primary_nic = primary_remote_local.empty() ||
                              primary_remote_local == remote_local_ip;
    }
    if (is_remote_primary_nic) {
      allow_remote_tcp_ips = true;
      const auto& tcp = remote_hello_["tcp"];
      const std::string tip = tcp.value("ip", std::string{});
      if (!tip.empty()) remote_tcp_ips.push_back(tip);
      if (tcp.contains("extra_ips") && tcp["extra_ips"].is_array()) {
        for (const auto& item : tcp["extra_ips"]) {
          if (item.is_string()) remote_tcp_ips.push_back(item.get<std::string>());
        }
      }
    }
  }
  MergeDiscoveredPeerIps(peer_ips_, discovered_prflx_ips, discovered_srflx_ips,
                         remote_tcp_ips, other_nic_public_ips, peer_family,
                         remote_is_multi_nic, allow_remote_tcp_ips, 16u);
  if (nice_agent_punch_get_v2_abi() >= 3) {
    for (const auto& pip : peer_ips_) {
      // Only consume libnice's 16-slot dynamic allowlist for validated public
      // peer IPs not already present as non-relayed UDP remote candidates.
      if (udp_remote_candidate_ips.count(pip) != 0) continue;
      if (!IsPublicAddressForPunch(pip)) continue;
      NiceAddress allow_addr = Address(pip, 0);
      nice_agent_punch_allow_peer_ip(agent_, stream_, 1, &allow_addr);
    }
  }

  round_ = negotiation_->round();
  v2_pool_size_ = p["pool_size"].get<uint32_t>();
  v2_target_port_count_ = p["target_port_count"].get<uint32_t>();
  v2_linear_port_count_ = p["linear_port_count"].get<uint32_t>();
  v2_probe_pps_ = p["probe_pps"].get<uint32_t>();
  v2_epoch_ms_ = p["epoch_ms"].get<uint32_t>();
  v2_pool_rotate_ms_ = p["pool_rotate_ms"].get<uint32_t>();
  v2_port_reroll_ms_ = p["port_reroll_ms"].get<uint32_t>();
  v2_linear_fallback_ms_ = p["linear_fallback_ms"].get<uint32_t>();
  v2_stagger_ms_ = p["stagger_ms"].get<uint32_t>();
  v2_swap_epochs_ = p["swap_epochs"].get<uint32_t>();
  v2_verify_timeout_ms_ = p["verify_timeout_ms"].get<uint32_t>();
  v2_probe_packet_budget_ = p["probe_packet_budget"].get<uint32_t>();
  v2_promoted_limit_ = p["promoted_endpoint_limit"].get<uint32_t>();
  agreed_.ice_finish_reserve_ms = p["reserve_ms"].get<uint32_t>();
  agreed_.round_duration_ms = p["duration_ms"].get<uint32_t>();
  agreed_.burst_packets = p["burst"].get<uint32_t>();

  if (!MakePunchDeadlinesV2(now, original_deadline_, agreed_.round_duration_ms,
                            agreed_.ice_finish_reserve_ms)
           .probe)
    return reject("budget-or-window");

  lease_ = std::make_unique<PunchRoundLease>(PunchProcessBudget::Shared());
  if (!lease_->id()) return reject("process-budget");

  in_linear_phase_ = false;
  fullcone_probe_active_ = false;
  v2_linear_round_ = 0;
  v2_linear_cross_wave_ = 0;
  local_ipv6_verified_ =
      (snapshot_.addr_family == 6) &&
      (snapshot_.ipv6_verified || !snapshot_.samples.empty());
  has_ipv4_fallback_pair_ = false;
  if (IsV2Hello(local_hello_) && IsV2Hello(remote_hello_)) {
    const Json& offer_h = offer_ ? local_hello_ : remote_hello_;
    const Json& answer_h = offer_ ? remote_hello_ : local_hello_;
    const auto ranked = RankPunchPairs(ParseHelloCandidateGroups(offer_h),
                                       ParseHelloCandidateGroups(answer_h), true);
    for (const auto& rp : ranked) {
      if (rp.offer.addr_family == 4) {
        has_ipv4_fallback_pair_ = true;
        break;
      }
    }
  }
  ports_.clear();
  uint16_t peer_base_port = nice_address_get_port(&peer_endpoint_);

  if (local_role_ == "direct") {
    ports_.push_back(peer_base_port);
    v2_desired_sockets_ = 1;
  } else if (local_role_ == "anchor") {
    v2_desired_sockets_ = 1;
    if (strategy_ == PunchStrategy::ConeLinear && v2_linear_port_count_ > 0) {
      in_linear_phase_ = true;
      if (refresh_base_port_hook_) {
        if (const auto fresh = refresh_base_port_hook_(); fresh && *fresh) {
          peer_base_port = *fresh;
        }
      }
      ports_ = GenerateLinearPredictedPorts(peer_base_port, peer_port_step_,
                                            peer_port_jitter_,
                                            v2_linear_port_count_,
                                            known_remote_ports_);
      if (ports_.empty()) {
        in_linear_phase_ = false;
        strategy_ = FallbackStrategyAfterLinear(strategy_);
        ports_ = SampleV2AnchorPorts();
      }
    } else {
      ports_ = SampleV2AnchorPorts();
    }
    if (ports_.empty()) return reject("port-sampling");
  } else if (local_role_ == "pool") {
    if (strategy_ == PunchStrategy::ConeLinear && v2_linear_port_count_ > 0) {
      in_linear_phase_ = true;
      v2_pool_target_sockets_ = std::min<uint32_t>(30u, v2_pool_size_);
    } else {
      v2_pool_target_sockets_ = v2_pool_size_;
    }
    // Gap 5 (FullCone single-packet short-circuit + async pool pre-open):
    // prepare only 1 socket during handshake so READY replies immediately,
    // then pre-open the remaining local UDP sockets asynchronously during the
    // 250ms FullCone/stagger window (binding sockets creates no NAT4 mappings
    // until sendto) so the full 300-socket pool fires immediately at T+250ms.
    if (v2_pool_target_sockets_ > 1) {
      fullcone_probe_active_ = true;
      fullcone_probe_window_ms_ =
          (peer_nat_filter_ == NatFilterType::FullCone)
              ? 350u
              : std::min<uint32_t>(250u,
                                   std::max<uint32_t>(150u, v2_stagger_ms_));
      v2_desired_sockets_ = v2_pool_target_sockets_;
    } else {
      v2_desired_sockets_ = v2_pool_target_sockets_;
    }
  } else if (local_role_ == "dual-linear") {
    in_linear_phase_ = true;
    if (refresh_base_port_hook_) {
      if (const auto fresh = refresh_base_port_hook_(); fresh && *fresh) {
        peer_base_port = *fresh;
      }
    }
    if (strategy_ == PunchStrategy::LinearRandom) {
      // A1 (Random side in Linear <-> Random): multi-socket burst focused on
      // the Linear peer's base + k*step +/- jitter prediction window.
      v2_desired_sockets_ = v2_pool_size_;
      const size_t pred_cnt = std::max<size_t>(
          static_cast<size_t>(v2_linear_port_count_), size_t{64});
      ports_ = GenerateLinearPredictedPorts(peer_base_port, peer_port_step_,
                                            peer_port_jitter_, pred_cnt,
                                            known_remote_ports_);
      if (peer_base_port >= 1024 &&
          std::find(ports_.begin(), ports_.end(), peer_base_port) ==
              ports_.end()) {
        ports_.insert(ports_.begin(), peer_base_port);
      }
    } else {
      // A2 (Linear <-> Linear): allocate wider linear target window so
      // sliding-window cross-matrix (+/- [0..3] offsets) absorbs drift.
      v2_desired_sockets_ = v2_pool_size_;
      const size_t pred_cnt = std::max<size_t>(
          static_cast<size_t>(v2_linear_port_count_),
          static_cast<size_t>(v2_desired_sockets_) + 16u);
      ports_ = GenerateLinearPredictedPorts(peer_base_port, peer_port_step_,
                                            peer_port_jitter_, pred_cnt,
                                            known_remote_ports_);
    }
    if (ports_.empty()) {
      in_linear_phase_ = false;
      local_role_ = "dual-random";
      strategy_ = FallbackStrategyAfterLinear(strategy_);
      v2_desired_sockets_ = v2_target_port_count_;
      ports_ = SampleV2Ports(v2_target_port_count_);
    }
    if (ports_.empty()) return reject("port-sampling");
  } else if (local_role_ == "dual-random") {
    if (strategy_ == PunchStrategy::LinearRandom) {
      // A1 (Linear side in Linear <-> Random): keep bounded sequential socket
      // count so our own linear allocations remain within the Random peer's
      // prediction window while probing Random peer's observed + adjacent +
      // birthday band.
      v2_desired_sockets_ = std::min<uint32_t>(v2_pool_size_, 64u);
      ports_ = BuildLinearRandomTargetPorts();
      if (ports_.empty()) return reject("port-sampling");
      v2_pool_rotate_ms_ = std::max<uint32_t>(v2_pool_rotate_ms_, 15000u);
      v2_port_reroll_ms_ = std::max<uint32_t>(v2_port_reroll_ms_, 15000u);
      v2_pba_core_ports_ = 0;
    } else {
      v2_desired_sockets_ = v2_pool_size_;
      const auto active_obs = ActivePeerObservedPorts();
      const bool pba_band =
          InferPortAllocationBand(active_obs) == PortAllocationBand::CgnatPba;
      const uint32_t sample_cnt =
          pba_band ? std::min<uint32_t>(512u,
                                        std::max<uint32_t>(v2_target_port_count_,
                                                           420u))
                   : v2_target_port_count_;
      ports_ = SampleV2Ports(sample_cnt);
      if (ports_.empty()) return reject("port-sampling");
      v2_pool_rotate_ms_ = std::max<uint32_t>(v2_pool_rotate_ms_, 18000u);
      v2_port_reroll_ms_ = std::max<uint32_t>(v2_port_reroll_ms_, 15000u);
      if (pba_band) {
        v2_pba_core_ports_ =
            std::min<size_t>(ports_.size(), (ports_.size() * 60 + 50) / 100);
        v2_probe_pps_ = std::min<uint32_t>(400u, std::max<uint32_t>(v2_probe_pps_, 320u));
      } else {
        v2_pba_core_ports_ = 0;
      }
    }
  }
  current_aimd_pps_ = v2_probe_pps_;
  consecutive_send_errors_ = 0;
  aimd_probes_mark_ = 0;
  aimd_rx_mark_ = 0;
  last_aimd_check_ms_ = now;
  v2_pair_epochs_spent_ = 0;
  anchor_weighted_slot_ = 0;
  anchor_primary_port_cursor_ = 0;
  anchor_secondary_cursor_ = 0;
  anchor_waves_completed_ = 0;
  anchor_wave_completed_at_ms_ = 0;
  anchor_uniform_egress_logged_ = false;
  prepare_connected_wait_start_ms_ = 0;

  prepare_socket_count_ = fullcone_probe_active_ ? 1u : v2_desired_sockets_;
  {
    std::lock_guard<std::mutex> lock(diag_mutex_);
    diag_.strategy = PunchStrategyName(strategy_);
    diag_.stage = fullcone_probe_active_
                      ? "fullcone-probe"
                      : (in_linear_phase_ ? "linear" : "allocating");
    diag_.epoch = 1;
    diag_.multi_egress_ip_count = static_cast<uint32_t>(peer_ips_.size());
    if (local_nat_filter_ != NatFilterType::Unknown) {
      diag_.local_nat_filter = NatFilterTypeName(local_nat_filter_);
    }
    if (peer_nat_filter_ != NatFilterType::Unknown) {
      diag_.remote_nat_filter = NatFilterTypeName(peer_nat_filter_);
    }
  }
  LOG_INFO(
      "ICE punch v2 session={:016x} event=prepare strategy={} role={} "
      "base={}:{} peer={}:{} peer_ips={} peer_filter={} sockets={} "
      "pool_target={} ports={} linear={}",
      log_id_, PunchStrategyName(strategy_), local_role_, local_ip, local_port,
      peer_ip_, peer_base_port, peer_ips_.size(),
      NatFilterTypeName(peer_nat_filter_), prepare_socket_count_,
      v2_pool_target_sockets_, ports_.size(), in_linear_phase_);
  return true;
}

PunchNegotiation::Preparation PunchRuntime::PrepareBatch() {
  using Result = PunchNegotiation::Preparation;
  constexpr int64_t kBatchBudgetUs = 4000;
  constexpr uint32_t kBatchSocketLimit = 16;
  const int64_t started = g_get_monotonic_time();
  const int64_t now = started / 1000;
  if (stopped_) return Result::Failed;
  if (now >= original_deadline_) {
    LOG_DEBUG("ICE punch session={:016x} event=prepare-failed reason=expired",
              log_id_);
    return Result::Failed;
  }
  if (!v2_plan_) {
    const bool observation_valid =
        ClassifyPunchMapping(snapshot_, epoch_, now,
                             local_config_.mapping_sample_max_age_ms) !=
        PunchMapping::Unknown;
    if (now >= remote_snapshot_deadline_ || !observation_valid) {
      return Result::Failed;
    }
  }
  if (ShouldWaitPrepareConnectedState(
          standalone_, relay_established_,
          nice_agent_get_component_state(agent_, stream_, 1), now,
          prepare_connected_wait_start_ms_)) {
    return Result::Pending;
  }
  uint32_t opened = 0;
  const bool open_extra = pool_;
  while (endpoints_.size() < prepare_socket_count_ &&
         opened < kBatchSocketLimit) {
    Endpoint e{};
    e.extra = open_extra;
    e.id = nice_agent_punch_open_v1(agent_, stream_, 1, epoch_, &base_,
                                    open_extra, &e.bound);
    if (!e.id) {
      LOG_DEBUG(
          "ICE punch session={:016x} event=prepare-failed reason=socket-open "
          "opened={} target={}",
          log_id_, endpoints_.size(), prepare_socket_count_);
      // In v2, gracefully proceed with partial socket pool if at least 8 opened.
      if (v2_plan_ && open_extra && endpoints_.size() >= 8) {
        prepare_socket_count_ = static_cast<uint32_t>(endpoints_.size());
        v2_desired_sockets_ = prepare_socket_count_;
        break;
      }
      return Result::Failed;
    }
    endpoints_.push_back(e);
    ++opened;
    const int64_t finished = g_get_monotonic_time();
    if (finished - started >= kBatchBudgetUs) break;
  }
  if (g_get_monotonic_time() / 1000 >= original_deadline_) {
    return Result::Failed;
  }
  return endpoints_.size() < prepare_socket_count_ ? Result::Pending
                                                   : Result::Ready;
}

void PunchRuntime::StartFirewallProbeIfEnabled() {
  if (!local_config_.firewall_probe_enabled || firewall_probe_) return;
  const std::string local_ip = Ip(base_);
  const uint8_t active_family = DetectIpFamily(local_ip);
  // C2: Never cancel IPv6-only or DirectIpv6 P2P based on external TCP probes.
  if (active_family == 6 || strategy_ == PunchStrategy::DirectIpv6) return;

  auto cfg = FirewallProbeConfig::FromEnvironment();
  if (!cfg.enabled) return;

  if (cfg.targets.empty()) {
    std::set<std::string> seen;
    auto push_target = [&](const std::string& host, uint16_t port) {
      if (host.empty() || port == 0 || cfg.targets.size() >= 3) return;
      const uint8_t tfam = DetectIpFamily(host);
      if (tfam != 0 && active_family != 0 && tfam != active_family) return;
      const std::string key = host + ":" + std::to_string(port);
      if (seen.insert(key).second) {
        cfg.targets.push_back(FirewallProbeTarget{host, port});
      }
    };
    for (const auto& t : firewall_probe_targets_) {
      push_target(t.host, t.port);
    }
    if (cfg.targets.empty()) {
      for (const auto& snap : snapshots_) {
        for (const auto& sample : snap.samples) {
          push_target(sample.server_ip, sample.server_port);
        }
      }
    }
  }
  if (cfg.targets.empty()) return;

  firewall_probe_ = std::make_unique<PunchFirewallProbe>(cfg);
  firewall_probe_->Start(
      local_ip,
      [this](const FirewallProbeResult& res) {
        if (res.state == FirewallProbeState::Blocked) {
          firewall_blocked_atomic_.store(true, std::memory_order_release);
          LOG_WARN(
              "ICE punch session={:016x} event=firewall-blocked detail={}",
              log_id_, res.detail);
        } else {
          LOG_DEBUG("ICE punch session={:016x} event=firewall-healthy detail={}",
                    log_id_, res.detail);
        }
      },
      /*immediate=*/false);
}

void PunchRuntime::Start(const Id& round, int64_t now) {
  if (stopped_ || budget_) return;
  if (!BaseAlive(true)) {
    Stop("ineligible");
    return;
  }
  round_ = round;
  if (v2_plan_) {
    deadlines_ = MakePunchDeadlinesV2(now, original_deadline_,
                                      agreed_.round_duration_ms,
                                      agreed_.ice_finish_reserve_ms);
    if (!deadlines_.probe) {
      Stop("timeout");
      return;
    }
    attempt_ = 1;
    v2_epoch_index_ = 0;
    v2_pair_epochs_spent_ = 0;
    v2_cursor_ = 0;
    anchor_weighted_slot_ = 0;
    anchor_primary_port_cursor_ = 0;
    anchor_secondary_cursor_ = 0;
    anchor_waves_completed_ = 0;
    anchor_wave_completed_at_ms_ = 0;
    epoch_started_ms_ = now;
    phase_started_ms_ = now;
    last_pool_rotate_ms_ = now;
    last_port_reroll_ms_ = now;
    last_direct_probe_ms_ = 0;
    fullcone_probe_start_ms_ = now;
    last_fullcone_probe_ms_ = 0;
    first_promoted_ms_ = 0;
    // Apply stagger delay on symmetric/pool side so Cone opens pinholes first,
    // EXCEPT when peer is confirmed FullCone (0ms immediate single-packet hit).
    const bool apply_stagger = (local_role_ == "pool" && v2_stagger_ms_ > 0 &&
                                peer_nat_filter_ != NatFilterType::FullCone);
    // RTT/2 synchronized simultaneous open: delay Offer's first
    // probe by RTT/2 when not already staggered so Offer & Answer probes cross
    // mid-air even on high-latency WAN links.
    const uint32_t sync_delay =
        negotiation_ ? negotiation_->local_sync_delay_ms() : 0u;
    const uint32_t applied_sync_ms =
        (!apply_stagger && sync_delay > 0) ? sync_delay : 0u;
    probe_start_at_ms_ = apply_stagger
                             ? (now + v2_stagger_ms_)
                             : (now + static_cast<int64_t>(applied_sync_ms));
    prewarm_remaining_ = 0;
    prewarm_total_ = 0;
    prewarm_deadline_ms_ = 0;
    if (local_config_.low_ttl_prewarm_enabled && SupportsLowTtl() &&
        !fullcone_probe_active_ &&
        (local_role_ == "anchor" || local_role_ == "pool" ||
         local_role_ == "dual-linear" || local_role_ == "dual-random")) {
      const size_t target = (local_role_ == "anchor")
                                ? ports_.size()
                                : std::max<size_t>(endpoints_.size(), size_t{1});
      prewarm_remaining_ = std::min<size_t>(target, size_t{16});
      prewarm_total_ = prewarm_remaining_;
      prewarm_deadline_ms_ = probe_start_at_ms_ + 200;
    }
    {
      std::lock_guard<std::mutex> lock(diag_mutex_);
      diag_.rtt_sync_ms = applied_sync_ms;
    }
    budget_ = std::make_unique<PunchProbeBudget>(
        v2_probe_pps_, std::max<uint32_t>(8u, agreed_.burst_packets),
        v2_probe_packet_budget_, now, /*max_rounds=*/16, kAckReserve);
    RefreshDiagnosticsStage(fullcone_probe_active_
                                ? "fullcone-probe"
                                : (in_linear_phase_ ? "linear" : "probing"));
    StartFirewallProbeIfEnabled();
    return;
  }

  const bool observation_valid =
      ClassifyPunchMapping(snapshot_, epoch_, now,
                           local_config_.mapping_sample_max_age_ms) !=
      PunchMapping::Unknown;
  if (!observation_valid || now >= remote_snapshot_deadline_) {
    Stop("ineligible");
    return;
  }
  deadlines_ =
      MakePunchDeadlines(now, original_deadline_, agreed_.round_duration_ms,
                         agreed_.ice_finish_reserve_ms);
  if (!deadlines_.probe) {
    Stop("timeout");
    return;
  }
  attempt_ = 1;
  budget_ = std::make_unique<PunchProbeBudget>(
      agreed_, now, retry_enabled_ && !stable_pair_, kAckReserve);
  schedule_ = std::make_unique<PunchRoundRobin>(
      pool_ ? endpoints_.size() : ports_.size(),
      pool_ ? agreed_.pool_probe_rounds : 1, now);
  StartFirewallProbeIfEnabled();
}

void PunchRuntime::Drain() {
  if (draining_ || stopped_) return;
  draining_ = true;
  schedule_.reset();
}

bool PunchRuntime::StartRetry(int64_t now) {
  if (!retry_enabled_ || attempt_ != 1) return false;
  if (original_deadline_ - now < agreed_.ice_finish_reserve_ms + 1000) {
    return false;
  }
  if (!BaseAlive(true)) {
    Stop("interface-change");
    return false;
  }
  const auto deadlines =
      MakePunchDeadlines(now, original_deadline_, agreed_.round_duration_ms,
                         agreed_.ice_finish_reserve_ms);
  if (!deadlines.probe) return false;
  if (!pool_) {
    const auto count =
        std::min(agreed_.target_port_count, budget_->probe_limit());
    auto ports = SamplePunchPorts(count, excluded_ports_, SecurePunchRandom);
    if (ports.size() != count) {
      return false;
    }
    ports_ = std::move(ports);
    excluded_ports_.insert(ports_.begin(), ports_.end());
  }
  if (!budget_->NextAttempt()) return false;
  ++attempt_;
  deadlines_ = deadlines;
  draining_ = false;
  schedule_ = std::make_unique<PunchRoundRobin>(
      pool_ ? endpoints_.size() : ports_.size(),
      pool_ ? agreed_.pool_probe_rounds : 1, now);
  return true;
}

void PunchRuntime::TriggerLinearFallback(int64_t now) {
  in_linear_phase_ = false;
  strategy_ = FallbackStrategyAfterLinear(strategy_);
  prewarm_remaining_ = 0;
  phase_started_ms_ = now;
  // Reset the epoch clock so random fallback gets a full epoch window instead
  // of being cut short by the elapsed linear probe phase.
  epoch_started_ms_ = now;
  v2_cursor_ = 0;
  v2_linear_round_ = 0;
  v2_linear_cross_wave_ = 0;
  v2_dual_round_offset_ = 0;
  anchor_weighted_slot_ = 0;
  anchor_primary_port_cursor_ = 0;
  anchor_secondary_cursor_ = 0;
  anchor_waves_completed_ = 0;
  anchor_wave_completed_at_ms_ = 0;
  anchor_uniform_egress_logged_ = false;
  if (budget_ && budget_->exhausted()) {
    budget_->NextAttempt();
  }
  // Remember that this (local_ip -> peer_ip) pair fell back from linear to
  // random so subsequent multi-NIC rotations never waste another 5s re-running
  // a false-linear probe window.
  const std::string pair_key = Ip(base_) + "->" + peer_ip_;
  if (!pair_key.empty()) {
    linear_fallback_pairs_.insert(pair_key);
  }
  {
    std::lock_guard<std::mutex> lock(diag_mutex_);
    diag_.strategy = PunchStrategyName(strategy_);
    diag_.stage = "random-fallback";
  }
  LOG_INFO(
      "ICE punch v2 session={:016x} event=linear-to-random-fallback "
      "strategy={} role={}",
      log_id_, PunchStrategyName(strategy_), local_role_);
  if (local_role_ == "anchor") {
    auto random_ports = SampleV2AnchorPorts();
    if (!random_ports.empty()) ports_ = std::move(random_ports);
    last_port_reroll_ms_ = now;
  } else if (local_role_ == "pool") {
    fullcone_probe_active_ = false;
    v2_pool_target_sockets_ = v2_pool_size_;
    v2_desired_sockets_ = v2_pool_size_;
    last_pool_rotate_ms_ = now;
  } else if (local_role_ == "dual-linear") {
    local_role_ = "dual-random";
    v2_desired_sockets_ = v2_target_port_count_;
    auto random_ports = SampleV2Ports(v2_target_port_count_);
    if (!random_ports.empty()) ports_ = std::move(random_ports);
    last_pool_rotate_ms_ = now;
    last_port_reroll_ms_ = now;
  }
}

void PunchRuntime::RotateEphemeralPool(int64_t now) {
  last_pool_rotate_ms_ = now;
  if (!pool_) return;
  size_t closed = 0;
  for (auto it = endpoints_.begin(); it != endpoints_.end();) {
    if (it->extra && !it->promoted) {
      nice_agent_punch_close_endpoint(agent_, stream_, 1, epoch_, it->id);
      it = endpoints_.erase(it);
      ++closed;
    } else {
      ++it;
    }
  }
  v2_cursor_ = 0;
  if (closed > 0) {
    LOG_DEBUG("ICE punch v2 session={:016x} event=rotate-pool closed={} target={}",
              log_id_, closed, v2_desired_sockets_);
  }
}

void PunchRuntime::RerollRandomPorts(int64_t now) {
  last_port_reroll_ms_ = now;
  anchor_wave_completed_at_ms_ = 0;
  auto random_ports = (local_role_ == "anchor")
                          ? SampleV2AnchorPorts(/*is_reroll=*/true)
                          : SampleV2Ports(v2_target_port_count_);
  if (!random_ports.empty()) {
    ports_ = std::move(random_ports);
    v2_cursor_ = 0;
    anchor_weighted_slot_ = 0;
    anchor_primary_port_cursor_ = 0;
    anchor_secondary_cursor_ = 0;
    LOG_DEBUG("ICE punch v2 session={:016x} event=reroll-ports count={}",
              log_id_, ports_.size());
  }
}

void PunchRuntime::OpenIncrementalV2Sockets(int64_t now) {
  if (!pool_ || endpoints_.size() >= v2_desired_sockets_) return;
  constexpr int64_t kBatchBudgetUs = 4000;
  constexpr uint32_t kBatchLimit = 16;
  const int64_t started = g_get_monotonic_time();
  uint32_t opened = 0;
  while (endpoints_.size() < v2_desired_sockets_ && opened < kBatchLimit) {
    Endpoint e{};
    e.extra = true;
    e.id = nice_agent_punch_open_v1(agent_, stream_, 1, epoch_, &base_, TRUE,
                                    &e.bound);
    if (!e.id) break;
    endpoints_.push_back(e);
    ++opened;
    if (g_get_monotonic_time() - started >= kBatchBudgetUs) break;
  }
  (void)now;
}

bool PunchRuntime::RotateV2CandidatePair(int64_t now) {
  if (!v2_plan_ || promoted_ > 0 || !IsV2Hello(local_hello_) ||
      !IsV2Hello(remote_hello_))
    return false;
  const Json& offer_h = offer_ ? local_hello_ : remote_hello_;
  const Json& answer_h = offer_ ? remote_hello_ : local_hello_;
  const auto ranked = RankPunchPairs(ParseHelloCandidateGroups(offer_h),
                                     ParseHelloCandidateGroups(answer_h), true);
  if (ranked.size() <= 1) return false;

  for (size_t step = 1; step < ranked.size(); ++step) {
    const size_t cand_idx = (v2_pair_index_ + step) % ranked.size();
    // D1: If unverified IPv6 already proved blackholed and an IPv4 fallback
    // pair exists, skip dead DirectIpv6 pairs on subsequent rotations.
    if (ipv6_blackholed_ && has_ipv4_fallback_pair_ &&
        ranked[cand_idx].strategy == PunchStrategy::DirectIpv6) {
      continue;
    }
    const auto next_plan =
        MakePunchPlanV2(offer_h, answer_h, cand_idx, v2_epoch_index_);
    if (!next_plan) continue;
    const auto& p = *next_plan;
    const auto& local_ep = p[offer_ ? "offer_local" : "answer_local"];
    const std::string next_local_ip = local_ep["ip"].get<std::string>();
    const uint16_t next_local_port = local_ep["port"].get<uint16_t>();
    const auto& next_remote_ep = p[offer_ ? "answer_endpoint" : "offer_endpoint"];
    const std::string next_peer_ip = next_remote_ep["ip"].get<std::string>();
    const std::string next_anchor_ip =
        p["anchor_endpoint"]["ip"].get<std::string>();
    auto next_local_ips = CollectLocalIps();
    if (!next_local_ip.empty() && !IsDisallowedSpecialIp(next_local_ip) &&
        std::find(next_local_ips.begin(), next_local_ips.end(),
                  next_local_ip) == next_local_ips.end()) {
      next_local_ips.push_back(next_local_ip);
    }
    if (IsDisallowedSpecialIp(next_anchor_ip) ||
        !IsAllowedPunchTargetIp(next_peer_ip, next_local_ips,
                                /*allow_same_lan=*/true)) {
      continue;
    }
    const NiceAddress saved_base = base_;
    const std::string saved_foundation = base_foundation_;
    const guint saved_if = base_interface_;
    const bool saved_alive = base_interface_alive_;

    base_ = Address(next_local_ip, next_local_port);
    base_foundation_.clear();
    for (const auto& s : snapshots_) {
      if (s.local_ip == next_local_ip && s.local_port == next_local_port) {
        base_foundation_ = s.foundation;
        break;
      }
    }
    base_interface_ = QueryBaseInterface();
    base_interface_alive_ = base_interface_ != 0;
    if (!BaseAlive(true)) {
      base_ = saved_base;
      base_foundation_ = saved_foundation;
      base_interface_ = saved_if;
      base_interface_alive_ = saved_alive;
      continue;
    }

    // Close all unpromoted endpoints bound to the previous local base.
    for (auto it = endpoints_.begin(); it != endpoints_.end();) {
      if (!it->promoted) {
        nice_agent_punch_close_endpoint(agent_, stream_, 1, epoch_, it->id);
        it = endpoints_.erase(it);
      } else {
        ++it;
      }
    }

    for (const auto& s : snapshots_) {
      if (s.local_ip == next_local_ip && s.local_port == next_local_port) {
        snapshot_ = s;
        break;
      }
    }
    v2_pair_index_ = cand_idx;
    strategy_ = ParsePunchStrategy(p["strategy"].get<std::string>());
    local_role_ = p[offer_ ? "offer_role" : "answer_role"].get<std::string>();
    dual_pool_ = p["dual_pool"].get<bool>();
    allow_new_remote_ = p["allow_new_remote"].get<bool>();
    pool_ = (local_role_ == "pool" || local_role_ == "dual-linear" ||
             local_role_ == "dual-random");
    in_linear_phase_ = false;
    fullcone_probe_active_ = false;
    v2_linear_round_ = 0;
    v2_linear_cross_wave_ = 0;
    local_ipv6_verified_ =
        (snapshot_.addr_family == 6) &&
        (snapshot_.ipv6_verified || !snapshot_.samples.empty());

    // Reload strategy-specific parameters from next_plan (critical when
    // rotating from short-lead DirectIpv6 to an IPv4 ConeLinear/LinearLinear
    // pair, and preserves in_linear_phase_ across candidate pair rotation).
    v2_pool_size_ = p["pool_size"].get<uint32_t>();
    v2_target_port_count_ = p["target_port_count"].get<uint32_t>();
    v2_linear_port_count_ = p["linear_port_count"].get<uint32_t>();
    v2_probe_pps_ = p["probe_pps"].get<uint32_t>();
    v2_epoch_ms_ = p["epoch_ms"].get<uint32_t>();
    v2_pool_rotate_ms_ = p["pool_rotate_ms"].get<uint32_t>();
    v2_port_reroll_ms_ = p["port_reroll_ms"].get<uint32_t>();
    v2_linear_fallback_ms_ = p["linear_fallback_ms"].get<uint32_t>();
    v2_stagger_ms_ = p["stagger_ms"].get<uint32_t>();
    v2_verify_timeout_ms_ = p["verify_timeout_ms"].get<uint32_t>();
    peer_port_step_ =
        p[offer_ ? "answer_port_step" : "offer_port_step"].get<int>();
    peer_port_jitter_ =
        p[offer_ ? "answer_port_jitter" : "offer_port_jitter"].get<int>();
    const char* peer_filter_key = offer_ ? "answer_filter" : "offer_filter";
    const char* local_filter_key = offer_ ? "offer_filter" : "answer_filter";
    peer_nat_filter_ =
        p.contains(peer_filter_key) && p[peer_filter_key].is_string()
            ? ParseNatFilterType(p[peer_filter_key].get<std::string>())
            : NatFilterType::Unknown;
    local_nat_filter_ =
        p.contains(local_filter_key) && p[local_filter_key].is_string()
            ? ParseNatFilterType(p[local_filter_key].get<std::string>())
            : NatFilterType::Unknown;

    const auto& remote_ep = p[offer_ ? "answer_endpoint" : "offer_endpoint"];
    peer_endpoint_ = Address(remote_ep["ip"].get<std::string>(),
                             remote_ep["port"].get<uint16_t>());
    anchor_ = Address(p["anchor_endpoint"]["ip"].get<std::string>(),
                      p["anchor_endpoint"]["port"].get<uint16_t>());
    peer_ip_ = Ip(peer_endpoint_);
    peer_ips_.clear();
    peer_ips_.push_back(peer_ip_);
    const uint8_t peer_family = DetectIpFamily(peer_ip_);
    const char* peer_extra_key =
        offer_ ? "answer_extra_ips" : "offer_extra_ips";
    if (p.contains(peer_extra_key) && p[peer_extra_key].is_array()) {
      for (const auto& item : p[peer_extra_key]) {
        if (!item.is_string() || peer_ips_.size() >= 16) continue;
        const auto eip = item.get<std::string>();
        if (IsPublicAddressForPunch(eip) &&
            DetectIpFamily(eip) == peer_family &&
            std::find(peer_ips_.begin(), peer_ips_.end(), eip) ==
                peer_ips_.end()) {
          peer_ips_.push_back(eip);
        }
      }
    }
    const std::string next_remote_local_ip =
        p[offer_ ? "answer_local" : "offer_local"]["ip"].get<std::string>();
    std::set<std::string> other_nic_public_ips;
    if (IsV2Hello(remote_hello_) && !next_remote_local_ip.empty() &&
        remote_hello_.contains("candidates") &&
        remote_hello_["candidates"].is_array()) {
      std::set<std::string> active_set(peer_ips_.begin(), peer_ips_.end());
      for (const auto& cand : remote_hello_["candidates"]) {
        if (!cand.is_object()) continue;
        const std::string clocal = cand.value("local_ip", std::string{});
        if (clocal.empty() || clocal == next_remote_local_ip) continue;
        const std::string cip = cand.value("ip", std::string{});
        if (!cip.empty() && active_set.count(cip) == 0) {
          other_nic_public_ips.insert(cip);
        }
        if (cand.contains("extra_ips") && cand["extra_ips"].is_array()) {
          for (const auto& item : cand["extra_ips"]) {
            if (!item.is_string()) continue;
            const auto eip = item.get<std::string>();
            if (!eip.empty() && active_set.count(eip) == 0) {
              other_nic_public_ips.insert(eip);
            }
          }
        }
      }
    }
    other_nic_public_ips_ = other_nic_public_ips;
    known_remote_ports_.clear();
    anchor_reroll_excluded_.clear();
    std::set<std::string> udp_remote_ips;
    std::set<std::string> remote_host_ips;
    std::vector<std::string> discovered_prflx_ips;
    std::vector<std::string> discovered_srflx_ips;
    GSList* remote = nice_agent_get_remote_candidates(agent_, stream_, 1);
    for (auto* i = remote; i; i = i->next) {
      const auto* c = static_cast<NiceCandidate*>(i->data);
      if (c->type == NICE_CANDIDATE_TYPE_RELAYED) continue;
      const std::string cip = Ip(c->addr);
      if (c->transport == NICE_CANDIDATE_TRANSPORT_UDP) {
        udp_remote_ips.insert(cip);
        if (c->type == NICE_CANDIDATE_TYPE_HOST &&
            DetectIpFamily(cip) == peer_family) {
          remote_host_ips.insert(cip);
        }
        if (std::find(peer_ips_.begin(), peer_ips_.end(), cip) !=
            peer_ips_.end()) {
          known_remote_ports_.insert(nice_address_get_port(&c->addr));
        }
        if (c->type == NICE_CANDIDATE_TYPE_PEER_REFLEXIVE &&
            IsPublicAddressForPunch(cip) &&
            DetectIpFamily(cip) == peer_family &&
            other_nic_public_ips.count(cip) == 0 &&
            std::find(discovered_prflx_ips.begin(), discovered_prflx_ips.end(),
                      cip) == discovered_prflx_ips.end()) {
          discovered_prflx_ips.push_back(cip);
        } else if (c->type == NICE_CANDIDATE_TYPE_SERVER_REFLEXIVE &&
                   IsPublicAddressForPunch(cip) &&
                   DetectIpFamily(cip) == peer_family &&
                   other_nic_public_ips.count(cip) == 0 &&
                   std::find(discovered_srflx_ips.begin(),
                             discovered_srflx_ips.end(),
                             cip) == discovered_srflx_ips.end()) {
          discovered_srflx_ips.push_back(cip);
        }
      }
    }
    g_slist_free_full(remote,
                      reinterpret_cast<GDestroyNotify>(nice_candidate_free));
    const bool remote_is_multi_nic =
        IsV2Hello(remote_hello_) &&
        (remote_host_ips.size() > 1 || !other_nic_public_ips.empty());
    std::vector<std::string> remote_tcp_ips;
    bool allow_remote_tcp_ips = false;
    if (IsV2Hello(remote_hello_) && remote_hello_.contains("tcp") &&
        remote_hello_["tcp"].is_object()) {
      bool is_remote_primary_nic = true;
      if (!next_remote_local_ip.empty() &&
          remote_hello_.contains("candidates") &&
          remote_hello_["candidates"].is_array() &&
          !remote_hello_["candidates"].empty()) {
        const std::string primary_remote_local =
            remote_hello_["candidates"][0].value("local_ip", std::string{});
        is_remote_primary_nic = primary_remote_local.empty() ||
                                primary_remote_local == next_remote_local_ip;
      }
      if (is_remote_primary_nic) {
        allow_remote_tcp_ips = true;
        const auto& tcp = remote_hello_["tcp"];
        const std::string tip = tcp.value("ip", std::string{});
        if (!tip.empty()) remote_tcp_ips.push_back(tip);
        if (tcp.contains("extra_ips") && tcp["extra_ips"].is_array()) {
          for (const auto& item : tcp["extra_ips"]) {
            if (item.is_string()) {
              remote_tcp_ips.push_back(item.get<std::string>());
            }
          }
        }
      }
    }
    MergeDiscoveredPeerIps(peer_ips_, discovered_prflx_ips,
                           discovered_srflx_ips, remote_tcp_ips,
                           other_nic_public_ips, peer_family,
                           remote_is_multi_nic, allow_remote_tcp_ips, 16u);
    // Re-validate rotated peer_ips_: keep only validated public IPs or
    // same-LAN private IPs explicitly present in UDP remote candidates.
    peer_ips_.erase(
        std::remove_if(peer_ips_.begin(), peer_ips_.end(),
                       [&](const std::string& pip) {
                         if (IsPublicAddressForPunch(pip)) return false;
                         return udp_remote_ips.count(pip) == 0 ||
                                !IsAllowedPunchTargetIp(pip, next_local_ips,
                                                        true);
                       }),
        peer_ips_.end());
    if (nice_agent_punch_get_v2_abi() >= 3) {
      for (const auto& pip : peer_ips_) {
        if (udp_remote_ips.count(pip) != 0) continue;
        if (!IsPublicAddressForPunch(pip)) continue;
        NiceAddress allow_addr = Address(pip, 0);
        nice_agent_punch_allow_peer_ip(agent_, stream_, 1, &allow_addr);
      }
    }

    ports_.clear();
    const std::string next_pair_key = next_local_ip + "->" + peer_ip_;
    const bool skip_remembered_linear =
        linear_fallback_pairs_.count(next_pair_key) > 0;
    uint16_t peer_base_port = nice_address_get_port(&peer_endpoint_);
    if (local_role_ == "direct") {
      ports_.push_back(peer_base_port);
      v2_desired_sockets_ = 1;
    } else if (local_role_ == "anchor") {
      v2_desired_sockets_ = 1;
      if (strategy_ == PunchStrategy::ConeLinear && v2_linear_port_count_ > 0 &&
          !skip_remembered_linear) {
        in_linear_phase_ = true;
        if (refresh_base_port_hook_) {
          if (const auto fresh = refresh_base_port_hook_(); fresh && *fresh) {
            peer_base_port = *fresh;
          }
        }
        ports_ = GenerateLinearPredictedPorts(peer_base_port, peer_port_step_,
                                              peer_port_jitter_,
                                              v2_linear_port_count_,
                                              known_remote_ports_);
        if (ports_.empty()) {
          in_linear_phase_ = false;
          strategy_ = FallbackStrategyAfterLinear(strategy_);
          ports_ = SampleV2AnchorPorts();
        }
      } else {
        if (strategy_ == PunchStrategy::ConeLinear) {
          strategy_ = PunchStrategy::ConeRandom;
        }
        ports_ = SampleV2AnchorPorts();
      }
    } else if (local_role_ == "pool") {
      if (strategy_ == PunchStrategy::ConeLinear && v2_linear_port_count_ > 0 &&
          !skip_remembered_linear) {
        in_linear_phase_ = true;
        v2_pool_target_sockets_ = std::min<uint32_t>(30u, v2_pool_size_);
      } else {
        if (strategy_ == PunchStrategy::ConeLinear) {
          strategy_ = PunchStrategy::ConeRandom;
        }
        v2_pool_target_sockets_ = v2_pool_size_;
      }
      v2_desired_sockets_ = v2_pool_target_sockets_;
    } else if (local_role_ == "dual-linear") {
      if (!skip_remembered_linear) {
        in_linear_phase_ = true;
        if (refresh_base_port_hook_) {
          if (const auto fresh = refresh_base_port_hook_(); fresh && *fresh) {
            peer_base_port = *fresh;
          }
        }
        v2_desired_sockets_ = v2_pool_size_;
        const size_t pred_cnt =
            (strategy_ == PunchStrategy::LinearRandom)
                ? std::max<size_t>(static_cast<size_t>(v2_linear_port_count_),
                                   size_t{64})
                : std::max<size_t>(
                      static_cast<size_t>(v2_linear_port_count_),
                      static_cast<size_t>(v2_desired_sockets_) + 16u);
        ports_ = GenerateLinearPredictedPorts(peer_base_port, peer_port_step_,
                                              peer_port_jitter_, pred_cnt,
                                              known_remote_ports_);
        if (strategy_ == PunchStrategy::LinearRandom &&
            peer_base_port >= 1024 &&
            std::find(ports_.begin(), ports_.end(), peer_base_port) ==
                ports_.end()) {
          ports_.insert(ports_.begin(), peer_base_port);
        }
      }
      if (skip_remembered_linear || ports_.empty()) {
        in_linear_phase_ = false;
        local_role_ = "dual-random";
        strategy_ = FallbackStrategyAfterLinear(strategy_);
        v2_desired_sockets_ = v2_target_port_count_;
        ports_ = SampleV2Ports(v2_target_port_count_);
        v2_pool_rotate_ms_ = std::max<uint32_t>(v2_pool_rotate_ms_, 18000u);
        v2_port_reroll_ms_ = std::max<uint32_t>(v2_port_reroll_ms_, 15000u);
      }
    } else {
      if (strategy_ == PunchStrategy::LinearRandom) {
        v2_desired_sockets_ = std::min<uint32_t>(v2_pool_size_, 64u);
        ports_ = BuildLinearRandomTargetPorts();
        v2_pool_rotate_ms_ = std::max<uint32_t>(v2_pool_rotate_ms_, 15000u);
        v2_port_reroll_ms_ = std::max<uint32_t>(v2_port_reroll_ms_, 15000u);
      } else {
        v2_desired_sockets_ = v2_pool_size_;
        ports_ = SampleV2Ports(v2_target_port_count_);
        v2_pool_rotate_ms_ = std::max<uint32_t>(v2_pool_rotate_ms_, 18000u);
        v2_port_reroll_ms_ = std::max<uint32_t>(v2_port_reroll_ms_, 15000u);
      }
    }

    if (!pool_) {
      Endpoint base_ep{};
      base_ep.extra = false;
      base_ep.id = nice_agent_punch_open_v1(agent_, stream_, 1, epoch_, &base_,
                                            FALSE, &base_ep.bound);
      if (base_ep.id) endpoints_.push_back(base_ep);
    }
    v2_cursor_ = 0;
    v2_pair_epochs_spent_ = 0;
    anchor_weighted_slot_ = 0;
    anchor_primary_port_cursor_ = 0;
    anchor_secondary_cursor_ = 0;
    anchor_waves_completed_ = 0;
    anchor_wave_completed_at_ms_ = 0;
    anchor_uniform_egress_logged_ = false;
    epoch_started_ms_ = now;
    phase_started_ms_ = now;
    last_pool_rotate_ms_ = now;
    last_port_reroll_ms_ = now;
    current_aimd_pps_ = v2_probe_pps_;
    if (budget_) budget_->SetRate(current_aimd_pps_);
    {
      std::lock_guard<std::mutex> lock(diag_mutex_);
      diag_.strategy = PunchStrategyName(strategy_);
      diag_.stage = in_linear_phase_ ? "linear" : "probing";
      diag_.multi_egress_ip_count = static_cast<uint32_t>(peer_ips_.size());
    }
    LOG_INFO(
        "ICE punch v2 session={:016x} event=pair-rotate pair_idx={}/{} "
        "strategy={} role={} base={}:{} peer={}:{} peer_ips={} linear={}",
        log_id_, cand_idx, ranked.size(), PunchStrategyName(strategy_),
        local_role_, next_local_ip, next_local_port, peer_ip_,
        nice_address_get_port(&peer_endpoint_), peer_ips_.size(),
        in_linear_phase_);
    return true;
  }
  return false;
}

void PunchRuntime::AdvanceV2Epoch(int64_t now, bool swap_cone_roles) {
  ++v2_epoch_index_;
  ++v2_pair_epochs_spent_;
  prewarm_remaining_ = 0;
  prewarm_total_ = 0;
  epoch_started_ms_ = now;
  first_promoted_ms_ = 0;
  v2_cursor_ = 0;
  ++v2_dual_round_offset_;
  if (budget_ && budget_->exhausted()) {
    budget_->NextAttempt();
  }
  {
    std::lock_guard<std::mutex> lock(diag_mutex_);
    diag_.epoch = v2_epoch_index_ + 1;
    diag_.stage = in_linear_phase_ ? "linear" : "probing";
  }
  LOG_DEBUG("ICE punch v2 session={:016x} event=epoch-advance epoch={} role={}",
            log_id_, v2_epoch_index_ + 1, local_role_);

  // Give the top-ranked preferred pair 2 consecutive epochs of stickiness in
  // ConeRandom before rotating to a secondary/VPN NIC, evaluated symmetrically
  // from the negotiated ranked plan so both peers hold and rotate in lockstep.
  bool is_preferred_pair =
      (!preferred_local_ip_.empty() &&
       snapshot_.local_ip == preferred_local_ip_) ||
      snapshot_.nic_cost <= 20u;
  if (v2_plan_ && IsV2Hello(local_hello_) && IsV2Hello(remote_hello_)) {
    const Json& offer_h = offer_ ? local_hello_ : remote_hello_;
    const Json& answer_h = offer_ ? remote_hello_ : local_hello_;
    const auto ranked = RankPunchPairs(ParseHelloCandidateGroups(offer_h),
                                       ParseHelloCandidateGroups(answer_h),
                                       true);
    is_preferred_pair = IsSymmetricPreferredPair0(ranked);
  }
  if (!ShouldHoldPreferredPairOnEpoch(v2_pair_index_, strategy_,
                                      v2_pair_epochs_spent_,
                                      is_preferred_pair) &&
      RotateV2CandidatePair(now)) {
    return;
  }

  // Refresh linear prediction cursor on epoch advance if hook is available.
  if (in_linear_phase_ && refresh_base_port_hook_ &&
      (local_role_ == "anchor" || local_role_ == "dual-linear")) {
    if (const auto fresh = refresh_base_port_hook_(); fresh && *fresh) {
      const size_t target_cnt =
          (local_role_ == "dual-linear") ? v2_desired_sockets_
                                         : v2_linear_port_count_;
      auto refreshed_ports = GenerateLinearPredictedPorts(
          *fresh, peer_port_step_, peer_port_jitter_, target_cnt,
          known_remote_ports_);
      if (!refreshed_ports.empty()) {
        ports_ = std::move(refreshed_ports);
      }
    }
  }

  if (swap_cone_roles && strategy_ == PunchStrategy::ConeCone &&
      v2_swap_epochs_ > 0 && (v2_epoch_index_ % v2_swap_epochs_) == 0) {
    // Complementary Cone<->Cone role swap every `v2_swap_epochs_` epochs (default 100s).
    const bool becoming_pool = (local_role_ == "anchor");
    for (auto it = endpoints_.begin(); it != endpoints_.end();) {
      if (!it->promoted) {
        nice_agent_punch_close_endpoint(agent_, stream_, 1, epoch_, it->id);
        it = endpoints_.erase(it);
      } else {
        ++it;
      }
    }
    local_role_ = becoming_pool ? "pool" : "anchor";
    pool_ = becoming_pool;
    if (becoming_pool) {
      v2_desired_sockets_ = v2_pool_size_;
      ports_.clear();
      last_pool_rotate_ms_ = now;
    } else {
      v2_desired_sockets_ = 1;
      Endpoint base_ep{};
      base_ep.extra = false;
      base_ep.id = nice_agent_punch_open_v1(agent_, stream_, 1, epoch_, &base_,
                                            FALSE, &base_ep.bound);
      if (base_ep.id) endpoints_.push_back(base_ep);
      RerollRandomPorts(now);
    }
    LOG_INFO("ICE punch v2 session={:016x} event=cone-role-swap new_role={}",
             log_id_, local_role_);
  }
}

void PunchRuntime::Stop(const std::string& reason, bool notify,
                        bool prune_checks, bool invoke_stopped_cb) {
  if (stopped_) return;
  stopped_ = true;
  if (firewall_probe_) {
    firewall_probe_->Cancel();
  }
  const bool fw_blocked =
      (reason == "firewall") ||
      firewall_blocked_atomic_.load(std::memory_order_acquire);
  {
    std::lock_guard<std::mutex> lock(diag_mutex_);
    if (started_at_ms_ > 0) {
      const int64_t now = g_get_monotonic_time() / 1000;
      if (now >= started_at_ms_) {
        diag_.elapsed_ms = static_cast<uint32_t>(
            std::min<int64_t>(UINT32_MAX, now - started_at_ms_));
      }
    }
    diag_.firewall_blocked = fw_blocked;
    diag_.rewrite_replies_sent = rewrite_replies_sent_;
    diag_.low_ttl_prewarm_packets = low_ttl_prewarm_packets_;
    if (reason == "direct_selected") {
      diag_.stage = "direct";
    } else if (fw_blocked) {
      diag_.stage = "firewall-blocked";
    } else {
      diag_.stage = reason;
    }
  }
  if (negotiation_) negotiation_->Stop(reason, notify);
  std::string local_nat, remote_nat, local_filter, remote_filter, strat;
  uint32_t elapsed_ms = 0;
  {
    std::lock_guard<std::mutex> lock(diag_mutex_);
    local_nat = diag_.local_nat_type.empty() ? "unknown" : diag_.local_nat_type;
    remote_nat = diag_.remote_nat_type.empty() ? "unknown" : diag_.remote_nat_type;
    local_filter =
        diag_.local_nat_filter.empty() ? "unknown" : diag_.local_nat_filter;
    remote_filter =
        diag_.remote_nat_filter.empty() ? "unknown" : diag_.remote_nat_filter;
    strat = diag_.strategy.empty() ? "none" : diag_.strategy;
    elapsed_ms = diag_.elapsed_ms;
  }
  (void)elapsed_ms;
  LOG_INFO(
      "ICE punch session={:016x} event=stop reason={} v2={} strategy={} "
      "local_nat={}/{} remote_nat={}/{} pair_idx={} peer_ips={} dyn_ips={} "
      "attempt={} epoch={} elapsed_ms={} sockets={} probes_tx={} probes_rx={} "
      "acks_tx={} acks_matched={} promoted={} rewrite_replies={} fw_blocked={}",
      log_id_, reason, v2_plan_, strat, local_nat, local_filter, remote_nat,
      remote_filter, v2_pair_index_, peer_ips_.size(), dynamic_peer_ips_learned_,
      attempt_, v2_epoch_index_ + 1, elapsed_ms, endpoints_.size(), probes_tx_,
      probes_rx_, acks_tx_, acks_matched_, promoted_, rewrite_replies_sent_,
      fw_blocked);
  nice_agent_punch_stop(agent_, stream_, 1, epoch_, prune_checks);
  if (lease_) lease_->Reset();
  acks_.clear();
  ack_cache_.clear();
  outstanding_.clear();
  outstanding_order_.clear();
  schedule_.reset();
  keys_.Clear();
  if (invoke_stopped_cb && on_stopped_) {
    auto cb = std::move(on_stopped_);
    cb(reason);
  }
}

bool PunchRuntime::DirectSelected() {
  NiceCandidate *local = nullptr, *remote = nullptr;
  if (!nice_agent_get_selected_pair(agent_, stream_, 1, &local, &remote) ||
      !local || !remote || local->type == NICE_CANDIDATE_TYPE_RELAYED ||
      remote->type == NICE_CANDIDATE_TYPE_RELAYED)
    return false;
  if (has_ignored_direct_pair_ &&
      nice_address_equal(&local->addr, &ignored_direct_local_) &&
      nice_address_equal(&remote->addr, &ignored_direct_remote_)) {
    return false;
  }
  Stop("direct_selected", false);
  return true;
}

bool PunchRuntime::Tick(int64_t now) {
  if (stopped_) return false;
  // C2: Never cancel IPv6 P2P or an already-hearing session via firewall probe.
  if (firewall_blocked_atomic_.load(std::memory_order_acquire) &&
      probes_rx_ == 0 && acks_matched_ == 0 && promoted_ == 0 &&
      strategy_ != PunchStrategy::DirectIpv6) {
    Stop("firewall", /*notify=*/true, /*prune_checks=*/true);
    return false;
  }
  if (DirectSelected()) return false;
  if (now >= original_deadline_) {
    Stop("timeout", /*notify=*/false, /*prune_checks=*/false);
    return false;
  }
  if (!base_interface_ || !BaseAlive()) {
    // Before v2 Prepare finishes, base_ might be switched; only fail if already prepared or v1.
    if (!v2_enabled_ || v2_plan_ || !endpoints_.empty()) {
      Stop("interface-change");
      return false;
    }
  }
  negotiation_->Tick(now);
  if (stopped_) return false;
  if (!budget_) return true;

  if (v2_plan_) {
    if (now >= deadlines_.finish) {
      Stop("round-complete", /*notify=*/false, /*prune_checks=*/false);
      return false;
    }
    if (!draining_ && now >= deadlines_.probe) {
      Drain();
    }
    if (!draining_) {
      // 0. FullCone single-packet short-circuit window management:
      // Socket #0 probes immediately at T+0 while OpenIncrementalV2Sockets
      // pre-opens the rest of the local UDP socket pool in parallel (no sendto
      // on sockets #1..N until the window ends). If promoted during the window,
      // close unneeded pre-opened sockets; otherwise release the pre-opened
      // pool immediately at T+250ms with zero allocation stall.
      if (fullcone_probe_active_) {
        if (promoted_ > 0) {
          fullcone_probe_active_ = false;
          v2_desired_sockets_ = static_cast<uint32_t>(promoted_);
          for (auto it = endpoints_.begin(); it != endpoints_.end();) {
            if (it->extra && !it->promoted) {
              nice_agent_punch_close_endpoint(agent_, stream_, 1, epoch_,
                                              it->id);
              it = endpoints_.erase(it);
            } else {
              ++it;
            }
          }
          std::lock_guard<std::mutex> lock(diag_mutex_);
          diag_.fullcone_short_circuit_used = true;
        } else if (now >=
                   fullcone_probe_start_ms_ + fullcone_probe_window_ms_) {
          fullcone_probe_active_ = false;
          v2_desired_sockets_ = v2_pool_target_sockets_;
          last_pool_rotate_ms_ = now;
          phase_started_ms_ = now;
          RefreshDiagnosticsStage(in_linear_phase_ ? "linear" : "probing");
          LOG_DEBUG(
              "ICE punch v2 session={:016x} event=fullcone-short-circuit-miss "
              "preopened_sockets={} target_pool={}",
              log_id_, endpoints_.size(), v2_desired_sockets_);
        }
      }
      // 1. 5s automatic Linear -> Random fallback
      if (in_linear_phase_ && !fullcone_probe_active_ && promoted_ == 0 &&
          now >= phase_started_ms_ + v2_linear_fallback_ms_) {
        TriggerLinearFallback(now);
      }
      // 2. Maybe restart punch if promoted socket failed to become writable P2P in time
      if (promoted_ > 0 && first_promoted_ms_ > 0 &&
          now >= first_promoted_ms_ + v2_verify_timeout_ms_) {
        LOG_INFO(
            "ICE punch v2 session={:016x} event=verify-timeout-restart "
            "promoted={} verify_ms={}",
            log_id_, promoted_, v2_verify_timeout_ms_);
        for (auto& ep : endpoints_) ep.promoted = false;
        promoted_ = 0;
        AdvanceV2Epoch(now, /*swap_cone_roles=*/true);
        if (pool_) RotateEphemeralPool(now);
        if (!ports_.empty() && local_role_ != "direct") RerollRandomPorts(now);
      }
      // 3. Periodic 6s ephemeral socket pool rotation (birthday collision engine)
      if (pool_ && !fullcone_probe_active_ && !in_linear_phase_ &&
          promoted_ == 0 && now >= last_pool_rotate_ms_ + v2_pool_rotate_ms_) {
        RotateEphemeralPool(now);
      }
      // 4. Incremental non-blocking socket allocation for pool/rotation
      // (also runs during fullcone_probe_active_ to pre-open local UDP sockets
      // before T+v2_stagger_ms_ without sending packets on them yet).
      OpenIncrementalV2Sockets(now);
      // 5. Wave-driven non-overlapping Anchor port reroll in ConeRandom
      // (rerolls immediately after 1 complete primary sweep + 1xRTT drain
      // buffer to eliminate zero-entropy repetition), plus periodic timer
      // fallback for dual-random / non-wave roles.
      if (!in_linear_phase_ && local_role_ == "anchor" &&
          strategy_ == PunchStrategy::ConeRandom &&
          anchor_wave_completed_at_ms_ > 0) {
        const int64_t rtt_drain_ms =
            ComputeAnchorWaveRerollDelayMs(control_rtt_ms());
        if (now >= anchor_wave_completed_at_ms_ + rtt_drain_ms) {
          RerollRandomPorts(now);
        }
      } else if (!in_linear_phase_ &&
                 (local_role_ == "anchor" || local_role_ == "dual-random") &&
                 now >= last_port_reroll_ms_ + v2_port_reroll_ms_) {
        RerollRandomPorts(now);
      }
      // 6. Epoch rotation with Happy-Eyeballs DirectIpv6 short lead cap (D1):
      // Unverified IPv6 (no IPv6 STUN confirmation) is capped to <= 1500ms so a
      // broken IPv6 blackhole falls through to IPv4 P2P in <= 3s.
      uint32_t effective_epoch_ms = v2_epoch_ms_;
      if (strategy_ == PunchStrategy::DirectIpv6) {
        if (!local_ipv6_verified_) {
          effective_epoch_ms = std::min<uint32_t>(effective_epoch_ms, 1500u);
        } else if (has_ipv4_fallback_pair_) {
          effective_epoch_ms = std::min<uint32_t>(effective_epoch_ms, 3000u);
        }
      }
      if (now >= epoch_started_ms_ + effective_epoch_ms) {
        if (strategy_ == PunchStrategy::DirectIpv6 && probes_rx_ == 0 &&
            acks_matched_ == 0 && promoted_ == 0) {
          ipv6_blackholed_ = true;
        }
        AdvanceV2Epoch(now, /*swap_cone_roles=*/true);
      }
      // Periodic AIMD pacing recovery: never throttle on zero-RX during
      // birthday probing (zero RX before collision is expected, not congestion;
      // step-down happens only in UpdateAimdPacing on actual send errors).
      if (last_aimd_check_ms_ == 0) {
        last_aimd_check_ms_ = now;
        aimd_probes_mark_ = probes_tx_;
        aimd_rx_mark_ = probes_rx_ + acks_matched_;
      } else if (now - last_aimd_check_ms_ >= 3500) {
        const uint32_t rx_delta = (probes_rx_ + acks_matched_) - aimd_rx_mark_;
        const uint32_t next_pps = ComputeNextAimdPps(
            current_aimd_pps_, v2_probe_pps_, consecutive_send_errors_,
            rx_delta);
        if (next_pps != current_aimd_pps_) {
          current_aimd_pps_ = next_pps;
          if (budget_) budget_->SetRate(current_aimd_pps_);
        }
        last_aimd_check_ms_ = now;
        aimd_probes_mark_ = probes_tx_;
        aimd_rx_mark_ = probes_rx_ + acks_matched_;
      }
      if (budget_->exhausted()) {
        budget_->NextAttempt();
      }
    }

    const uint32_t max_burst = std::min<uint32_t>(
        std::max<uint32_t>(8u, agreed_.burst_packets),
        std::max<uint32_t>(2u, current_aimd_pps_ / 40u));
    const size_t ip_count = std::max<size_t>(1u, peer_ips_.size());
    const auto peer_ip_at = [&](size_t idx) -> const std::string& {
      return peer_ips_.empty() ? peer_ip_ : peer_ips_[idx % peer_ips_.size()];
    };
    for (uint32_t i = 0; i < max_burst; ++i) {
      if (!acks_.empty()) {
        auto& ack = acks_.front();
        if (!Emit(ack.handle, ack.to, ack.bytes, now, true)) break;
        if (allow_new_remote_ || pool_) PromotePeer(ack.handle, ack.to);
        acks_.pop_front();
        continue;
      }
      if (draining_ || endpoints_.empty()) break;
      if (!fullcone_probe_active_ && now < probe_start_at_ms_) break;

      if (prewarm_remaining_ > 0 && now >= prewarm_deadline_ms_) {
        prewarm_remaining_ = 0;
        v2_cursor_ = 0;
        v2_dual_round_offset_ = 0;
      }
      if (!lease_ || !lease_->id() || !budget_ || now >= deadlines_.probe ||
          now >= deadlines_.finish || !budget_->CanSpend(now, false) ||
          !PunchProcessBudget::Shared().CanSpend(lease_->id(), false, now)) {
        break;
      }
      const bool in_prewarm =
          prewarm_remaining_ > 0 && now < prewarm_deadline_ms_;

      Endpoint* chosen_ep = nullptr;
      NiceAddress to{};
      if (local_role_ == "direct") {
        const int64_t interval = std::max<int64_t>(
            40, kDirectProbeIntervalMs / static_cast<int64_t>(ip_count));
        if (last_direct_probe_ms_ > 0 && now - last_direct_probe_ms_ < interval)
          break;
        chosen_ep = &endpoints_[0];
        to = Address(peer_ip_at(v2_cursor_),
                     nice_address_get_port(&peer_endpoint_));
        ++v2_cursor_;
        last_direct_probe_ms_ = now;
      } else if (local_role_ == "anchor") {
        if (ports_.empty()) break;
        chosen_ep = &endpoints_[0];
        const bool uniform_egress =
            (ip_count > 1 && anchor_waves_completed_ >= 2u &&
             probes_rx_ == 0 && acks_matched_ == 0 && promoted_ == 0);
        if (uniform_egress && !anchor_uniform_egress_logged_) {
          anchor_uniform_egress_logged_ = true;
          LOG_INFO(
              "ICE punch v2 session={:016x} event=egress-weight-decay "
              "mode=uniform peer_ips={} waves={}",
              log_id_, ip_count, anchor_waves_completed_);
        }
        const auto slot = SelectAnchorWeightedTarget(
            ip_count, ports_.size(), anchor_weighted_slot_,
            anchor_primary_port_cursor_, anchor_secondary_cursor_,
            uniform_egress);
        to = Address(peer_ip_at(slot.ip_index), ports_[slot.port_index]);
        ++v2_cursor_;
        if (slot.primary_wave_completed) {
          ++anchor_waves_completed_;
          if (!in_linear_phase_ && strategy_ == PunchStrategy::ConeRandom &&
              anchor_wave_completed_at_ms_ == 0) {
            anchor_wave_completed_at_ms_ = now;
          }
        }
      } else if (local_role_ == "pool") {
        if (fullcone_probe_active_) {
          const int64_t interval = std::max<int64_t>(
              30, 70 / static_cast<int64_t>(ip_count));
          if (last_fullcone_probe_ms_ > 0 &&
              now - last_fullcone_probe_ms_ < interval)
            break;
          chosen_ep = &endpoints_[0];
          to = Address(peer_ip_at(v2_cursor_), nice_address_get_port(&anchor_));
          ++v2_cursor_;
          last_fullcone_probe_ms_ = now;
        } else {
          const size_t ep_idx = v2_cursor_ % endpoints_.size();
          const size_t ip_idx = (v2_cursor_ / endpoints_.size()) % ip_count;
          chosen_ep = &endpoints_[ep_idx];
          to = Address(peer_ip_at(ip_idx), nice_address_get_port(&anchor_));
          ++v2_cursor_;
        }
      } else if (strategy_ == PunchStrategy::LinearLinear &&
                 local_role_ == "dual-linear") {
        // A2: Sliding-window cross-matrix for Linear <-> Linear:
        // Multiple sockets cross-probe +/- [0..3] offsets to absorb background
        // NAT port drift; on round 2+, rotate to FRESH sockets instead of
        // reusing already-mapped symmetric sockets.
        if (ports_.empty()) break;
        static constexpr int kCrossOffsets[] = {0, 1, -1, 2, -2, 3, -3};
        constexpr size_t kCrossWaves =
            sizeof(kCrossOffsets) / sizeof(kCrossOffsets[0]);
        const size_t ep_idx = v2_cursor_ % endpoints_.size();
        const size_t ip_idx = (v2_cursor_ / endpoints_.size()) % ip_count;
        const int off = kCrossOffsets[v2_linear_cross_wave_ % kCrossWaves];
        const int64_t n_ports = static_cast<int64_t>(ports_.size());
        int64_t raw_idx = static_cast<int64_t>(ep_idx) + off;
        raw_idx = ((raw_idx % n_ports) + n_ports) % n_ports;
        chosen_ep = &endpoints_[ep_idx];
        to = Address(peer_ip_at(ip_idx),
                     ports_[static_cast<size_t>(raw_idx)]);
        ++v2_cursor_;
        if (v2_cursor_ % (endpoints_.size() * ip_count) == 0) {
          ++v2_linear_cross_wave_;
          if (v2_linear_cross_wave_ >= kCrossWaves) {
            v2_linear_cross_wave_ = 0;
            ++v2_linear_round_;
            if (promoted_ == 0) {
              // Round 2+: allocate fresh symmetric sockets & advance linear window.
              RotateEphemeralPool(now);
              RefreshLinearLinearWindow(now, /*advance_cursor=*/true);
              break;
            }
          }
        }
      } else {
        // LinearRandom (asymmetric dual-linear / dual-random) or RandomRandom:
        // pair each socket with a target port and cycle across all peer ECMP IPs.
        if (ports_.empty()) break;
        const size_t active_ports =
            (local_role_ == "dual-random" &&
             strategy_ == PunchStrategy::RandomRandom &&
             v2_pba_core_ports_ > 0 && v2_pba_core_ports_ < ports_.size() &&
             now < epoch_started_ms_ + 10000)
                ? v2_pba_core_ports_
                : ports_.size();
        const size_t ep_idx = v2_cursor_ % endpoints_.size();
        const size_t ip_idx = (v2_cursor_ / endpoints_.size()) % ip_count;
        const size_t port_idx =
            (ep_idx + v2_dual_round_offset_) % active_ports;
        chosen_ep = &endpoints_[ep_idx];
        to = Address(peer_ip_at(ip_idx), ports_[port_idx]);
        ++v2_cursor_;
        if (v2_cursor_ % (endpoints_.size() * ip_count) == 0)
          ++v2_dual_round_offset_;
      }

      if (!chosen_ep || chosen_ep->promoted) continue;
      Probe probe;
      probe.socket = chosen_ep->id;
      if (RAND_bytes(probe.nonce.data(), static_cast<int>(probe.nonce.size())) !=
              1 ||
          !sequence_) {
        Stop("resources");
        break;
      }
      auto bytes = Encode(
          {Kind::Probe, generation_, round_, sequence_, ProbePayload(probe)},
          offer_ ? keys_.offer_probe : keys_.answer_probe);
      int send_ttl = 0;
      if (in_prewarm) {
        const size_t sent_so_far = (prewarm_total_ >= prewarm_remaining_)
                                       ? (prewarm_total_ - prewarm_remaining_)
                                       : 0;
        static constexpr int kDoubleNatStep[4] = {0, 1, 2, 3};
        const size_t tier = std::min<size_t>(
            3, (prewarm_total_ > 0) ? (sent_so_far * 4 / prewarm_total_) : 0);
        if (detected_nat_hops_ > 0) {
          // Calibrated by ICMP Time-Exceeded NAT depth probe: start at
          // (nat_hops + 1) so packets reliably traverse all local NAT layers
          // and expire immediately on the first WAN hop.
          const int calibrated_base =
              std::clamp<int>(static_cast<int>(detected_nat_hops_) + 1, 2, 10);
          send_ttl = std::min<int>(16, calibrated_base + kDoubleNatStep[tier]);
        } else {
          // A6: When ICMP Time-Exceeded is dropped (nat_hops == 0), sweep
          // stepped low-TTL tiers (TTL = 3, 5, 7 by default) so single, double,
          // and triple NAT layers all get pre-warmed cleanly.
          static constexpr int kSilentIcmpOffsets[3] = {0, 2, 4};
          const int base_ttl = std::max<int>(
              1, static_cast<int>(local_config_.low_ttl_hops) +
                     (double_nat_detected_ ? 1 : 0));
          send_ttl =
              std::min<int>(16, base_ttl + kSilentIcmpOffsets[sent_so_far % 3]);
        }
      }
      if (!EmitWithTtl(chosen_ep->id, to, bytes, now, false, send_ttl)) break;
      ++sequence_;
      if (in_prewarm) {
        if (--prewarm_remaining_ == 0) {
          v2_cursor_ = 0;
          v2_dual_round_offset_ = 0;
        }
      }
      RecordOutstanding(Nonce(probe), chosen_ep->id, to, now);
    }
    return !stopped_;
  }

  // Legacy v1 path preserved verbatim for backward compatibility.
  if (now >= deadlines_.finish) {
    if (stable_pair_ || !StartRetry(now)) {
      Stop("round-complete", /*notify=*/false, /*prune_checks=*/false);
      return false;
    }
  }
  if (!draining_ &&
      (now >= deadlines_.probe || budget_->exhausted() || schedule_->done())) {
    Drain();
  }
  for (uint32_t i = 0; i < agreed_.burst_packets; ++i) {
    if (!acks_.empty()) {
      auto& ack = acks_.front();
      if (!Emit(ack.handle, ack.to, ack.bytes, now, true)) break;
      if (pool_) Promote(ack.handle);
      acks_.pop_front();
      continue;
    }
    if (draining_) break;
    const auto next = schedule_->Peek(now);
    if (!next) break;
    auto& endpoint = endpoints_[pool_ ? *next : 0];
    if (endpoint.promoted) {
      schedule_->Commit(now);
      continue;
    }
    auto to = pool_ ? anchor_ : Address(peer_ip_, ports_[*next]);
    Probe probe;
    probe.socket = endpoint.id;
    if (RAND_bytes(probe.nonce.data(), static_cast<int>(probe.nonce.size())) !=
            1 ||
        !sequence_) {
      Stop("resources");
      break;
    }
    auto bytes = Encode(
        {Kind::Probe, generation_, round_, sequence_, ProbePayload(probe)},
        offer_ ? keys_.offer_probe : keys_.answer_probe);
    if (!Emit(endpoint.id, to, bytes, now, false)) break;
    ++sequence_;
    RecordOutstanding(Nonce(probe), endpoint.id, to, now);
    schedule_->Commit(now);
  }
  return !stopped_;
}

bool PunchRuntime::SupportsLowTtl() const {
#if defined(NICE_PUNCH_V2_ABI) && NICE_PUNCH_V2_ABI >= 5
  return nice_agent_punch_get_v2_abi() >= 5;
#else
  return false;
#endif
}

std::vector<uint16_t> PunchRuntime::ActivePeerObservedPorts() const {
  std::vector<uint16_t> out;
  if (!peer_observed_ports_by_ip_.empty()) {
    for (const auto& ip : peer_ips_) {
      const auto it = peer_observed_ports_by_ip_.find(ip);
      if (it == peer_observed_ports_by_ip_.end()) continue;
      for (uint16_t p : it->second) {
        if (p >= 1024) out.push_back(p);
      }
    }
    if (out.empty() && !peer_ip_.empty()) {
      const auto it = peer_observed_ports_by_ip_.find(peer_ip_);
      if (it != peer_observed_ports_by_ip_.end()) {
        for (uint16_t p : it->second) {
          if (p >= 1024) out.push_back(p);
        }
      }
    }
  }
  if (out.empty()) {
    out = peer_observed_ports_;
  }
  return out;
}

std::vector<uint16_t> PunchRuntime::SampleV2Ports(size_t count) {
  std::vector<uint16_t> out;
  std::set<uint16_t> exclude = known_remote_ports_;
  // A3: Seed 2-sample candidate step into initial probes even when NAT fell
  // back to RandomSymmetric so 2-sample linear NATs hit on the first burst.
  const uint16_t peer_base = nice_address_get_port(&peer_endpoint_);
  if (peer_port_step_ != 0 && peer_base >= 1024 && count > 0) {
    auto seeded = GenerateLinearPredictedPorts(
        peer_base, peer_port_step_, peer_port_jitter_,
        std::min<size_t>(count, size_t{16}), exclude);
    for (uint16_t p : seeded) {
      if (exclude.insert(p).second) out.push_back(p);
    }
  }
  const size_t need = (count > out.size()) ? (count - out.size()) : 0;
  if (need > 0) {
    PortAllocationBand band = PortAllocationBand::Unknown;
    const auto active_obs = ActivePeerObservedPorts();
    auto sampled = SamplePunchPortsStratified(need, active_obs,
                                              exclude, SecurePunchRandom,
                                              &band);
    if (band != PortAllocationBand::Unknown) {
      std::lock_guard<std::mutex> lock(diag_mutex_);
      diag_.port_band_hint = PortAllocationBandName(band);
    }
    out.insert(out.end(), sampled.begin(), sampled.end());
  }
  return out;
}

std::vector<uint16_t> PunchRuntime::BuildLinearRandomTargetPorts() {
  std::vector<uint16_t> out;
  std::set<uint16_t> seen = known_remote_ports_;
  const auto active_obs = ActivePeerObservedPorts();
  const uint16_t peer_base = nice_address_get_port(&peer_endpoint_);
  auto push_unique = [&](uint16_t p) {
    if (p >= 1024 && seen.insert(p).second) out.push_back(p);
  };
  // 1. Observed ports of Random peer first.
  if (peer_base >= 1024) {
    seen.erase(peer_base);
    push_unique(peer_base);
  }
  for (uint16_t op : active_obs) {
    push_unique(op);
  }
  // 2. Adjacent golden neighborhood around observed ports.
  std::vector<uint16_t> bases;
  if (peer_base >= 1024) bases.push_back(peer_base);
  for (uint16_t op : active_obs) {
    if (op >= 1024) bases.push_back(op);
  }
  auto neigh = BuildGoldenNeighborhoodPorts(bases, seen, 64);
  for (uint16_t p : neigh) push_unique(p);
  // 3. Stratified birthday / PBA band tail.
  const size_t target_total = std::max<size_t>(
      static_cast<size_t>(v2_target_port_count_), size_t{180});
  if (out.size() < target_total) {
    PortAllocationBand band = PortAllocationBand::Unknown;
    auto tail = SamplePunchPortsStratified(target_total - out.size(),
                                           active_obs, seen,
                                           SecurePunchRandom, &band);
    if (band != PortAllocationBand::Unknown) {
      std::lock_guard<std::mutex> lock(diag_mutex_);
      diag_.port_band_hint = PortAllocationBandName(band);
    }
    out.insert(out.end(), tail.begin(), tail.end());
  }
  return out;
}

void PunchRuntime::RefreshLinearLinearWindow(int64_t /*now_ms*/,
                                             bool advance_cursor) {
  uint16_t base_port = nice_address_get_port(&peer_endpoint_);
  bool refreshed = false;
  if (refresh_base_port_hook_) {
    if (const auto fresh = refresh_base_port_hook_(); fresh && *fresh) {
      base_port = *fresh;
      refreshed = true;
    }
  }
  if (!refreshed && advance_cursor && v2_linear_round_ > 0) {
    const int eff_step =
        (peer_port_step_ != 0 && std::abs(peer_port_step_) <= 1024)
            ? peer_port_step_
            : 1;
    const int64_t advance =
        static_cast<int64_t>(v2_desired_sockets_) *
        static_cast<int64_t>(v2_linear_round_) * eff_step;
    base_port =
        WrapPredictedPort(static_cast<int64_t>(base_port) + advance, 1024, 65535);
  }
  const size_t pred_cnt = std::max<size_t>(
      static_cast<size_t>(v2_linear_port_count_),
      static_cast<size_t>(v2_desired_sockets_) + 16u);
  auto refreshed_ports = GenerateLinearPredictedPorts(
      base_port, peer_port_step_, peer_port_jitter_, pred_cnt,
      known_remote_ports_);
  if (!refreshed_ports.empty()) {
    ports_ = std::move(refreshed_ports);
  }
}

void PunchRuntime::EvictExpiredOutstanding(int64_t now_ms) {
  const int64_t ttl_ms = std::max<int64_t>(
      2500, static_cast<int64_t>(control_rtt_ms()) * 4);
  while (!outstanding_order_.empty() &&
         now_ms - outstanding_order_.front().second > ttl_ms) {
    const auto it = outstanding_.find(outstanding_order_.front().first);
    if (it != outstanding_.end() &&
        it->second.sent_ms == outstanding_order_.front().second) {
      outstanding_.erase(it);
    }
    outstanding_order_.pop_front();
  }
}

void PunchRuntime::RecordOutstanding(const std::string& nonce, uint64_t handle,
                                     const NiceAddress& destination,
                                     int64_t now_ms) {
  constexpr size_t kMaxOutstanding = 8192;
  EvictExpiredOutstanding(now_ms);
  if (outstanding_.size() >= kMaxOutstanding) {
    // Bounded FIFO eviction of oldest 25% — NEVER nuke fresh in-flight nonces!
    size_t evict_target = kMaxOutstanding / 4;
    while (evict_target > 0 && !outstanding_order_.empty()) {
      const auto it = outstanding_.find(outstanding_order_.front().first);
      if (it != outstanding_.end() &&
          it->second.sent_ms == outstanding_order_.front().second) {
        outstanding_.erase(it);
        --evict_target;
      }
      outstanding_order_.pop_front();
    }
  }
  outstanding_[nonce] = Outstanding{handle, destination, now_ms};
  outstanding_order_.emplace_back(nonce, now_ms);
}

void PunchRuntime::UpdateAimdPacing(int64_t /*now_ms*/, bool send_ok) {
  if (!v2_plan_ || !budget_) return;
  if (!send_ok) {
    ++consecutive_send_errors_;
    if (consecutive_send_errors_ >= 3) {
      current_aimd_pps_ = std::max<uint32_t>(40u, current_aimd_pps_ / 2u);
      consecutive_send_errors_ = 0;
      budget_->SetRate(current_aimd_pps_);
    }
  } else {
    consecutive_send_errors_ = 0;
  }
}

std::vector<uint16_t> PunchRuntime::SampleV2AnchorPorts(bool is_reroll) {
  if (!is_reroll || anchor_reroll_excluded_.size() >= 4000u) {
    anchor_reroll_excluded_.clear();
  }
  const auto active_obs = ActivePeerObservedPorts();
  std::vector<uint16_t> base_ports;
  const uint16_t peer_base = nice_address_get_port(&peer_endpoint_);
  if (peer_base >= 1024) base_ports.push_back(peer_base);
  for (uint16_t kp : known_remote_ports_) {
    if (kp >= 1024) base_ports.push_back(kp);
  }
  for (uint16_t op : active_obs) {
    if (op >= 1024) base_ports.push_back(op);
  }
  std::vector<uint16_t> out;
  std::set<uint16_t> seeded_set = known_remote_ports_;
  if (!is_reroll) {
    // A3: Seed 2-sample candidate step into initial probes first when available.
    if (peer_port_step_ != 0 && peer_base >= 1024) {
      auto step_seed = GenerateLinearPredictedPorts(
          peer_base, peer_port_step_, peer_port_jitter_, 16, seeded_set);
      for (uint16_t p : step_seed) {
        if (seeded_set.insert(p).second) out.push_back(p);
      }
    }
    auto neigh = BuildGoldenNeighborhoodPorts(base_ports, seeded_set, 64);
    for (uint16_t p : neigh) {
      if (seeded_set.insert(p).second) out.push_back(p);
    }
  } else {
    // On reroll keep a compact golden core around peer_base in case the peer
    // just rotated its ephemeral socket pool back near base.
    auto core = BuildGoldenNeighborhoodPorts(base_ports, seeded_set, 16);
    for (uint16_t p : core) {
      if (seeded_set.insert(p).second) out.push_back(p);
    }
  }
  // Always probe peer's advertised base port first (1 packet, ~5ms): gives
  // instant sub-second P2P when a single-STUN or 0-STUN port-preserving NAT
  // conservatively fell back to RandomSymmetric, with zero cost to true
  // symmetric NATs.
  if (peer_base >= 1024 &&
      std::find(out.begin(), out.end(), peer_base) == out.end()) {
    out.insert(out.begin(), peer_base);
  }

  // Preserve full per-wave target port budget on the primary egress IP even
  // when multiple peer egress IPs exist: Anchor uses 3:1 weighted scheduling
  // (75% primary, 25% secondary), so shrinking the primary port pool to
  // 750/ip_cnt would unnecessarily halve birthday collision density.
  const size_t per_ip_budget = static_cast<size_t>(v2_target_port_count_);

  std::set<uint16_t> exclude = known_remote_ports_;
  exclude.insert(out.begin(), out.end());
  if (is_reroll) {
    exclude.insert(anchor_reroll_excluded_.begin(),
                   anchor_reroll_excluded_.end());
  }

  // CGNAT PBA aligned block priority: densely cover the 256-port and 512-port
  // power-of-two blocks containing peer_base (e.g., [16384..16639] for 16404)
  // first for <1s deterministic collision on ISP/VPN PBA NATs, with zero
  // penalty to uniform random NATs (all distinct ports carry equal hit odds).
  if (peer_base >= 1024 && out.size() < per_ip_budget) {
    const size_t rem_budget = per_ip_budget - out.size();
    const size_t pba256_want =
        std::min<size_t>(120u, (rem_budget * 35u + 50u) / 100u);
    const size_t pba512_want =
        std::min<size_t>(60u, (rem_budget * 18u + 50u) / 100u);
    auto pba_ports = SampleAlignedPbaBlockPorts(
        peer_base, pba256_want, pba512_want, exclude, SecurePunchRandom);
    for (uint16_t p : pba_ports) {
      if (exclude.insert(p).second) {
        out.push_back(p);
        if (anchor_reroll_excluded_.size() < 4000u) {
          anchor_reroll_excluded_.insert(p);
        }
      }
    }
  }

  const size_t random_need =
      (per_ip_budget > out.size()) ? (per_ip_budget - out.size()) : 64u;
  PortAllocationBand band = PortAllocationBand::Unknown;
  auto random_tail = SamplePunchPortsStratified(
      random_need, active_obs, exclude, SecurePunchRandom, &band);
  if (band != PortAllocationBand::Unknown) {
    std::lock_guard<std::mutex> lock(diag_mutex_);
    diag_.port_band_hint = PortAllocationBandName(band);
  }
  for (uint16_t p : random_tail) {
    out.push_back(p);
    if (anchor_reroll_excluded_.size() < 4000u) {
      anchor_reroll_excluded_.insert(p);
    }
  }
  return out;
}

bool PunchRuntime::Emit(uint64_t handle, const NiceAddress& to,
                        const Bytes& bytes, int64_t now, bool ack) {
  return EmitWithTtl(handle, to, bytes, now, ack, 0);
}

bool PunchRuntime::EmitWithTtl(uint64_t handle, const NiceAddress& to,
                               const Bytes& bytes, int64_t now, bool ack,
                               int ttl) {
  if (stopped_ || !lease_ || !lease_->id() || !budget_ || bytes.empty() ||
      now >= deadlines_.finish ||
      (!ack && (draining_ || now >= deadlines_.probe)))
    return false;
  if (!budget_->Ready(now, ack)) return false;
  if (!PunchProcessBudget::Shared().Take(lease_->id(), ack, now)) return false;
  if (!budget_->Take(now, ack)) return false;
  int sent = -1;
  bool used_low_ttl = false;
#if defined(NICE_PUNCH_V2_ABI) && NICE_PUNCH_V2_ABI >= 5
  if (ttl > 0 && nice_agent_punch_get_v2_abi() >= 5) {
    used_low_ttl = true;
    sent = nice_agent_punch_send_ttl(agent_, stream_, 1, epoch_, handle, &to,
                                     bytes.data(), bytes.size(),
                                     static_cast<gint>(ttl));
  } else {
    sent = nice_agent_punch_send(agent_, stream_, 1, epoch_, handle, &to,
                                 bytes.data(), bytes.size());
  }
#else
  (void)ttl;
  sent = nice_agent_punch_send(agent_, stream_, 1, epoch_, handle, &to,
                               bytes.data(), bytes.size());
#endif
  if (sent != static_cast<int>(bytes.size())) {
    ++send_errors_;
    UpdateAimdPacing(now, false);
  } else if (ack) {
    ++acks_tx_;
    UpdateAimdPacing(now, true);
  } else {
    ++probes_tx_;
    UpdateAimdPacing(now, true);
    if (used_low_ttl) {
      ++low_ttl_prewarm_packets_;
      std::lock_guard<std::mutex> lock(diag_mutex_);
      diag_.low_ttl_prewarm_packets = low_ttl_prewarm_packets_;
    }
  }
  return true;
}

bool PunchRuntime::Promote(uint64_t id) {
  return PromotePeer(id, anchor_);
}

bool PunchRuntime::PromotePeer(uint64_t id, const NiceAddress& remote) {
  if (stopped_) return false;
  if (!v2_plan_ && !pool_) return false;
  const uint32_t limit =
      v2_plan_ ? v2_promoted_limit_ : agreed_.promoted_endpoint_limit;
  auto it = std::find_if(endpoints_.begin(), endpoints_.end(),
                         [&](const Endpoint& e) { return e.id == id; });
  if (it == endpoints_.end() || promoted_ >= limit) return false;
  if (it->promoted && !allow_new_remote_) return false;

  const gboolean ok =
      v2_plan_
          ? nice_agent_punch_promote_peer(agent_, stream_, 1, epoch_, id,
                                          &remote,
                                          allow_new_remote_ ? TRUE : FALSE)
          : nice_agent_punch_promote(agent_, stream_, 1, epoch_, id, &remote);
  if (!ok) {
    if (++promotion_failures_ == 1)
      LOG_DEBUG(
          "ICE punch session={:016x} event=promotion-failed local_port={} "
          "remote={}:{}",
          log_id_, nice_address_get_port(&it->bound), Ip(remote),
          nice_address_get_port(&remote));
    return false;
  }
  it->promoted = true;
  ++promoted_;
  if (!first_promoted_ms_) first_promoted_ms_ = g_get_monotonic_time() / 1000;
  RefreshDiagnosticsStage("promoted");
  LOG_INFO(
      "ICE punch session={:016x} event=promoted local_port={} remote={}:{} "
      "v2={}",
      log_id_, nice_address_get_port(&it->bound), Ip(remote),
      nice_address_get_port(&remote), v2_plan_);
  return true;
}

void PunchRuntime::Control(const uint8_t* data, size_t size, int64_t now) {
  if (stopped_) return;
  ++control_rx_;
  negotiation_->Receive(data, size, now);
}

void PunchRuntime::Direct(uint64_t epoch, uint64_t handle,
                          const NiceCandidate* packet, const uint8_t* bytes,
                          size_t size, int64_t now) {
  if (stopped_ || !budget_ || now >= deadlines_.finish || epoch != epoch_ ||
      !packet)
    return;
  ++direct_rx_;
  auto it = std::find_if(endpoints_.begin(), endpoints_.end(),
                         [&](const Endpoint& e) { return e.id == handle; });
  if (it == endpoints_.end() ||
      !nice_address_equal(&it->bound, &packet->base_addr))
    return;
  if (nice_address_ip_version(&it->bound) !=
      nice_address_ip_version(&packet->addr))
    return;
  const std::string src_ip = Ip(packet->addr);
  const bool ip_allowed =
      peer_ips_.empty()
          ? (src_ip == peer_ip_)
          : (std::find(peer_ips_.begin(), peer_ips_.end(), src_ip) !=
             peer_ips_.end());
  if (!v2_plan_) {
    if (!ip_allowed) return;
    if (!allow_new_remote_ && pool_ &&
        !nice_address_equal(&packet->addr, &anchor_))
      return;
  }
  // Cryptographic-first authentication for v2: validate the session-derived
  // AEAD/MAC BEFORE rejecting an unseen enterprise NAT egress IP.
  auto p = Decode(bytes, size, offer_ ? keys_.answer_probe : keys_.offer_probe,
                  Domain::Probe, generation_);
  if (!p || p->round != round_) {
    return;
  }
  const auto replay =
      probe_replay_.Accept(p->sequence, Bytes(bytes, bytes + size));
  if (replay == ReplayWindow::Result::TooOld ||
      replay == ReplayWindow::Result::Conflict)
    return;
  if (v2_plan_ && !ip_allowed) {
    if (!allow_new_remote_ || peer_ips_.size() >= 16) return;
    const bool ip_eligible =
        IsPublicAddressForPunch(src_ip) || !IsPublicAddressForPunch(peer_ip_);
    if (!ip_eligible) return;
    if (nice_agent_punch_get_v2_abi() >= 3) {
      NiceAddress allow_addr = Address(src_ip, 0);
      // libnice rejects TURN server and relayed candidate IPs here.
      if (!nice_agent_punch_allow_peer_ip(agent_, stream_, 1, &allow_addr)) {
        return;
      }
    }
    peer_ips_.push_back(src_ip);
    ++dynamic_peer_ips_learned_;
    {
      std::lock_guard<std::mutex> lock(diag_mutex_);
      diag_.multi_egress_ip_count = static_cast<uint32_t>(peer_ips_.size());
    }
    LOG_INFO(
        "ICE punch v2 session={:016x} event=dynamic-peer-ip-learned ip={} "
        "total_ips={}",
        log_id_, src_ip, peer_ips_.size());
  }
  if (!allow_new_remote_ && pool_ &&
      !nice_address_equal(&packet->addr, &anchor_))
    return;
  if (p->kind == Kind::ObservedAddr) {
    const auto obs = ParseObservedAddr(p->payload);
    if (!obs) return;
    ++inband_addr_echo_rx_;
    const std::string ep_str = obs->ip + ":" + std::to_string(obs->port);
    {
      std::lock_guard<std::mutex> lock(diag_mutex_);
      diag_.inband_addr_echo_rx = inband_addr_echo_rx_;
      diag_.inband_observed_endpoint = ep_str;
    }
    LOG_INFO(
        "ICE punch v2 session={:016x} event=inband-observed-addr socket={} "
        "public={} via={}:{}",
        log_id_, obs->socket, ep_str, src_ip,
        nice_address_get_port(&packet->addr));
    if (on_inband_observed_addr_) {
      on_inband_observed_addr_(obs->socket, obs->ip, obs->port);
    }
    if (allow_new_remote_) {
      PromotePeer(handle, packet->addr);
    }
    return;
  }
  const auto probe_opt = ParseProbe(p->payload);
  if (!probe_opt) return;
  const auto& probe = *probe_opt;
  if (p->kind == Kind::Ack) {
    auto found = outstanding_.find(Nonce(probe));
    if (found != outstanding_.end()) {
      const bool exact_dest =
          nice_address_equal(&found->second.destination, &packet->addr);
      // C8: Accept HMAC-authenticated Ack (matching secret 96-bit nonce +
      // generation + round + handle) returning from ANY IP in the peer's known
      // ECMP egress IP set (per-packet ECMP NATs rewrite egress IP per packet).
      const bool ecmp_peer_ip =
          v2_plan_ && !exact_dest &&
          (std::find(peer_ips_.begin(), peer_ips_.end(), src_ip) !=
           peer_ips_.end()) &&
          (nice_address_get_port(&found->second.destination) ==
               nice_address_get_port(&packet->addr) ||
           allow_new_remote_);
      if (found->second.handle != handle || probe.socket != handle ||
          (!exact_dest && !ecmp_peer_ip))
        return;
      outstanding_.erase(found);
      ++acks_matched_;
      PromotePeer(handle, packet->addr);
      return;
    }
    if (v2_plan_) {
      if (const auto obs = ParseObservedAddrAck(p->payload)) {
        ++inband_addr_echo_rx_;
        const std::string ep_str = obs->ip + ":" + std::to_string(obs->port);
        {
          std::lock_guard<std::mutex> lock(diag_mutex_);
          diag_.inband_addr_echo_rx = inband_addr_echo_rx_;
          diag_.inband_observed_endpoint = ep_str;
        }
        LOG_INFO(
            "ICE punch v2 session={:016x} event=inband-observed-addr "
            "socket={} public={} via={}:{}",
            log_id_, obs->socket, ep_str, src_ip,
            nice_address_get_port(&packet->addr));
        if (on_inband_observed_addr_) {
          on_inband_observed_addr_(obs->socket, obs->ip, obs->port);
        }
        if (allow_new_remote_ || pool_) {
          PromotePeer(handle, packet->addr);
        }
      }
    }
    return;
  } else {
    if (++probes_rx_ == 1)
      LOG_INFO(
          "ICE punch session={:016x} event=first-valid-probe local_port={} "
          "peer={}:{}",
          log_id_, nice_address_get_port(&it->bound), Ip(packet->addr),
          nice_address_get_port(&packet->addr));
    if (allow_new_remote_) {
      PromotePeer(handle, packet->addr);
    }
    if (acks_.size() >= 24 || !sequence_) return;
    const auto cached = ack_cache_.find(p->sequence);
    if (cached != ack_cache_.end()) {
      acks_.push_back(cached->second);
      return;
    }
    auto ack = Encode({Kind::Ack, generation_, round_, sequence_++, p->payload},
                      offer_ ? keys_.offer_probe : keys_.answer_probe);
    Ack response{handle, packet->addr, std::move(ack)};
    if (ack_cache_.size() == 256) ack_cache_.erase(ack_cache_.begin());
    ack_cache_.emplace(p->sequence, response);
    acks_.push_back(response);

    // DPI-resistant in-band observed-address echo:
    // Carried inside an independent optional 80-byte Kind::Ack packet with an
    // OBS4 tagged 20-byte payload so it traverses libnice's strict probe_shape
    // filter without ABI changes while older peers silently ignore it.
    if (v2_plan_ && acks_.size() < 24 && sequence_ != 0 &&
        echoed_observed_endpoints_.size() < 16) {
      const uint16_t src_port = nice_address_get_port(&packet->addr);
      const std::string obs_key = src_ip + ":" + std::to_string(src_port);
      if (src_port != 0 && echoed_observed_endpoints_.insert(obs_key).second) {
        const auto obs_payload =
            ObservedAddrAckPayload(ObservedAddr{probe.socket, src_ip, src_port});
        if (!obs_payload.empty()) {
          auto obs_bytes =
              Encode({Kind::Ack, generation_, round_, sequence_++, obs_payload},
                     offer_ ? keys_.offer_probe : keys_.answer_probe);
          if (!obs_bytes.empty()) {
            acks_.push_back(Ack{handle, packet->addr, std::move(obs_bytes)});
          }
        }
      }
    }

    // Gap 5b (Rewritten source-port immediate targeted reply burst):
    // When peer's NAT rewrote its source port (or used an alternate CGNAT egress
    // IP), immediately queue a targeted burst back to the observed address so
    // the peer's port-restricted NAT opens symmetrically without waiting for
    // the regular scan cycle.
    if (v2_plan_ && !nice_address_equal(&packet->addr, &peer_endpoint_) &&
        acks_.size() + 2 <= 24 && sequence_ + 1 != 0) {
      ++rewrite_replies_sent_;
      // Redundant ACK to guard against first-packet drop.
      acks_.push_back(response);
      // Fresh targeted Probe directly back to the rewritten source endpoint.
      Probe reply_probe;
      reply_probe.socket = handle;
      if (RAND_bytes(reply_probe.nonce.data(),
                     static_cast<int>(reply_probe.nonce.size())) == 1) {
        auto reply_bytes =
            Encode({Kind::Probe, generation_, round_, sequence_++,
                    ProbePayload(reply_probe)},
                   offer_ ? keys_.offer_probe : keys_.answer_probe);
        RecordOutstanding(Nonce(reply_probe), handle, packet->addr, now);
        acks_.push_back(Ack{handle, packet->addr, std::move(reply_bytes)});
      }
      std::lock_guard<std::mutex> lock(diag_mutex_);
      diag_.rewrite_replies_sent = rewrite_replies_sent_;
    }
  }
}
}  // namespace minirtc
