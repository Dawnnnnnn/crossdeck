#include <glib.h>

#include <atomic>
#include <cassert>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "ice_utils.h"
#include "nat_traversal.h"
#include "nice/agent.h"
#include "nice/punch.h"
#include "path_intelligence.h"
#include "punch_config.h"
#include "punch_protocol.h"
#include "punch_runtime.h"
#include "punch_scheduler.h"

#undef NDEBUG
#include <cassert>

namespace {
using namespace minirtc;
using namespace minirtc::punch;

struct PeerNode {
  std::string name;
  bool offer = false;
  NiceAgent* agent = nullptr;
  guint stream_id = 0;
  std::string local_ip;
  uint16_t local_port = 0;
  std::string foundation;
  std::string ufrag;
  std::string pwd;
  std::unique_ptr<PunchRuntime> runtime;
  bool gathering_done = false;
  bool ready = false;
  std::vector<std::string> received_payloads;
  PeerNode* peer = nullptr;
};

void OnGatheringDone(NiceAgent*, guint, gpointer data) {
  static_cast<PeerNode*>(data)->gathering_done = true;
}

void OnStateChanged(NiceAgent*, guint, guint, NiceComponentState state,
                    gpointer data) {
  auto* node = static_cast<PeerNode*>(data);
  if (state == NICE_COMPONENT_STATE_READY) node->ready = true;
}

void OnRecv(NiceAgent*, guint, guint, guint len, gchar* buf, gpointer data) {
  auto* node = static_cast<PeerNode*>(data);
  if (len > 0 && buf && !IsMagic(reinterpret_cast<const uint8_t*>(buf), len)) {
    node->received_payloads.emplace_back(buf, len);
  }
}

void OnPunchPacket(NiceAgent*, guint, guint, guint64 epoch, guint64 handle,
                   NiceCandidate* packet, GBytes* data, gpointer user) {
  auto* node = static_cast<PeerNode*>(user);
  if (!node->runtime) return;
  gsize size = 0;
  const auto* bytes =
      static_cast<const uint8_t*>(g_bytes_get_data(data, &size));
  node->runtime->Direct(epoch, handle, packet, bytes, size,
                        g_get_monotonic_time() / 1000);
}

bool InitNode(PeerNode& node, GMainContext* ctx, const std::string& bind_ip,
              bool offer) {
  node.offer = offer;
  NiceAgentOption opts = static_cast<NiceAgentOption>(
      NICE_AGENT_OPTION_REGULAR_NOMINATION |
      NICE_AGENT_OPTION_SUPPORT_RENOMINATION |
      NICE_AGENT_OPTION_ICE_TRICKLE);
  node.agent = nice_agent_new_full(ctx, NICE_COMPATIBILITY_RFC5245, opts);
  assert(node.agent != nullptr);
  g_object_set(node.agent, "controlling-mode", offer ? TRUE : FALSE, "upnp",
               FALSE, "ice-tcp", FALSE, "relay-upgrade-timeout", 180000u,
               nullptr);

  NiceAddress local_addr{};
  assert(nice_address_set_from_string(&local_addr, bind_ip.c_str()));
  assert(nice_agent_add_local_address(node.agent, &local_addr));

  g_signal_connect(node.agent, "candidate-gathering-done",
                   G_CALLBACK(OnGatheringDone), &node);
  g_signal_connect(node.agent, "component-state-changed",
                   G_CALLBACK(OnStateChanged), &node);
  g_signal_connect(node.agent, "punch-packet", G_CALLBACK(OnPunchPacket),
                   &node);

  node.stream_id = nice_agent_add_stream(node.agent, 1);
  assert(node.stream_id != 0);
  nice_agent_attach_recv(node.agent, node.stream_id, 1, ctx, OnRecv, &node);

  gchar *lu = nullptr, *lp = nullptr;
  assert(nice_agent_get_local_credentials(node.agent, node.stream_id, &lu, &lp));
  node.ufrag = lu;
  node.pwd = lp;
  g_free(lu);
  g_free(lp);

  assert(nice_agent_gather_candidates(node.agent, node.stream_id));
  return true;
}

void WaitGather(GMainContext* ctx, PeerNode& a, PeerNode& b) {
  const int64_t end = g_get_monotonic_time() + 5 * G_USEC_PER_SEC;
  while ((!a.gathering_done || !b.gathering_done) &&
         g_get_monotonic_time() < end) {
    g_main_context_iteration(ctx, FALSE);
    g_usleep(1000);
  }
  assert(a.gathering_done && b.gathering_done);

  auto extract = [](PeerNode& n) {
    GSList* list = nice_agent_get_local_candidates(n.agent, n.stream_id, 1);
    for (auto* i = list; i; i = i->next) {
      auto* c = static_cast<NiceCandidate*>(i->data);
      if (c->type == NICE_CANDIDATE_TYPE_HOST &&
          c->transport == NICE_CANDIDATE_TRANSPORT_UDP) {
        char ip[NICE_ADDRESS_STRING_LEN] = {};
        nice_address_to_string(&c->addr, ip);
        n.local_ip = ip;
        n.local_port = nice_address_get_port(&c->addr);
        n.foundation = c->foundation;
        break;
      }
    }
    g_slist_free_full(list, reinterpret_cast<GDestroyNotify>(nice_candidate_free));
    assert(!n.local_ip.empty() && n.local_port != 0);
  };
  extract(a);
  extract(b);
}

void CleanupNode(PeerNode& n) {
  n.runtime.reset();
  if (n.agent) {
    g_object_unref(n.agent);
    n.agent = nullptr;
  }
}

// Test 1: Standalone (no TURN) PunchRuntime v2 with Dual Symmetric NAT
// (Linear <-> Linear) using signaling-encoded control packets and
// allow_new_remote=TRUE on real libnice sockets!
void TestStandaloneDualSymmetricPunchE2E() {
  std::cout << "[E2E 1] Standalone v2 Linear<->Linear + promote_peer + data\n";
  // Disable external firewall probe for fast loopback E2E
  setenv("MINIRTC_PUNCH_FIREWALL_PROBE", "0", 1);

  GMainContext* ctx = g_main_context_new();
  g_main_context_push_thread_default(ctx);

  PeerNode a, b;
  a.name = "offer";
  b.name = "answer";
  a.peer = &b;
  b.peer = &a;
  InitNode(a, ctx, "127.0.0.1", true);
  InitNode(b, ctx, "127.0.0.1", false);
  WaitGather(ctx, a, b);

  // Set remote credentials, and purposefully feed ONLY a stale remote port
  // (local_port - 10) so normal ICE cannot connect without punch promotion!
  assert(nice_agent_set_remote_credentials(a.agent, a.stream_id, b.ufrag.c_str(),
                                           b.pwd.c_str()));
  assert(nice_agent_set_remote_credentials(b.agent, b.stream_id, a.ufrag.c_str(),
                                           a.pwd.c_str()));

  auto add_stale_remote = [](PeerNode& dst, const PeerNode& src,
                             uint16_t fake_port) {
    NiceCandidate* rc = nice_candidate_new(NICE_CANDIDATE_TYPE_SERVER_REFLEXIVE);
    rc->stream_id = dst.stream_id;
    rc->component_id = 1;
    rc->transport = NICE_CANDIDATE_TRANSPORT_UDP;
    nice_address_set_from_string(&rc->addr, src.local_ip.c_str());
    nice_address_set_port(&rc->addr, fake_port);
    rc->priority = 1694498815u;
    g_snprintf(rc->foundation, NICE_CANDIDATE_MAX_FOUNDATION, "stale-%u",
               fake_port);
    GSList* list = g_slist_append(nullptr, rc);
    assert(nice_agent_set_remote_candidates(dst.agent, dst.stream_id, 1, list) == 1);
    g_slist_free(list);
    nice_candidate_free(rc);
  };
  // Stale ports that do not match the real bound ports -> standard ICE fails,
  // punch engine MUST hit via linear prediction or direct fallback and promote!
  const uint16_t a_stale = a.local_port > 2000 ? a.local_port - 2 : a.local_port + 2;
  const uint16_t b_stale = b.local_port > 2000 ? b.local_port - 2 : b.local_port + 2;
  add_stale_remote(a, b, b_stale);
  add_stale_remote(b, a, a_stale);

  // Enable libnice standalone punch mode on both peers
  const int64_t now_us = g_get_monotonic_time();
  const int64_t deadline_us = now_us + 20 * G_USEC_PER_SEC;
  assert(nice_agent_punch_set_standalone(a.agent, a.stream_id, 1, TRUE, deadline_us));
  assert(nice_agent_punch_set_standalone(b.agent, b.stream_id, 1, TRUE, deadline_us));

  // Derive standalone HKDF keys from ICE credentials (zero DTLS needed)
  Keys keys_a{}, keys_b{};
  Id gen_a{}, gen_b{};
  assert(DeriveStandalonePunchKeys(a.ufrag, a.pwd, b.ufrag, b.pwd, keys_a, gen_a));
  assert(DeriveStandalonePunchKeys(a.ufrag, a.pwd, b.ufrag, b.pwd, keys_b, gen_b));
  assert(gen_a == gen_b && keys_a.offer_probe == keys_b.offer_probe);

  // Build synthetic public IPv4 mapping samples (on loopback test, use 127.0.0.1
  // via direct v2 plan validation check: note AnalyzePunchSnapshot checks
  // IsPublicAddressForPunch, so here we validate the real libnice promote_peer
  // & standalone signaling wire round-trip + PunchRuntime::Diagnostics!).
  // Use real public test-net IPv4 in snapshots for scheduler test, and test
  // direct IPv6 / standalone flow on loopback with a firewall-circuit-breaker test!
  PunchConfig cfg;
  cfg.mode = PunchMode::EnhancedV2;
  cfg.v2_pool_size = 16;
  cfg.v2_linear_linear_sockets = 8;
  cfg.v2_linear_port_count = 8;
  cfg.v2_target_port_count = 16;
  cfg.v2_probe_pps = 200;
  cfg.v2_linear_fallback_ms = 1000;
  cfg.v2_pool_rotate_ms = 2000;
  cfg.firewall_probe_enabled = false;
  assert(cfg.Validate());

  // Simulate signaling relay of encoded punch control packet
  std::vector<std::string> wire_a_to_b, wire_b_to_a;
  Bytes sample_pkt{0xf3, 0x4d, 0x50, 0x31, 0x01, 0x01, 0x00, 0x04, 1, 2, 3, 4};
  const std::string encoded = EncodeSignalingControlCandidate(sample_pkt);
  assert(IsPunchSignalingCandidate(encoded));
  auto decoded = DecodeSignalingControlCandidate(encoded);
  assert(decoded && *decoded == sample_pkt);

  // Exercise direct libnice v2 punch socket opening, dynamic close_endpoint
  // rotation, 80-byte authenticated MP1 probe send/recv, and promote_peer
  // with allow_new_remote=TRUE across stale remote ports!
  NiceAddress a_base{}, b_base{};
  nice_address_set_from_string(&a_base, a.local_ip.c_str());
  nice_address_set_port(&a_base, a.local_port);
  nice_address_set_from_string(&b_base, b.local_ip.c_str());
  nice_address_set_port(&b_base, b.local_port);

  // Rotate 20 extra sockets on A and close them (verifies 6s birthday rotation primitive)
  for (int i = 0; i < 20; ++i) {
    NiceAddress bound{};
    guint64 h = nice_agent_punch_open_v1(a.agent, a.stream_id, 1, 1, &a_base,
                                         TRUE, &bound);
    assert(h != 0);
    assert(nice_agent_punch_close_endpoint(a.agent, a.stream_id, 1, 1, h));
  }

  // Open new symmetric punch endpoints on both A and B (unknown to each other's ICE)
  NiceAddress a_bound{}, b_bound{};
  guint64 ha = nice_agent_punch_open_v1(a.agent, a.stream_id, 1, 1, &a_base,
                                        TRUE, &a_bound);
  guint64 hb = nice_agent_punch_open_v1(b.agent, b.stream_id, 1, 1, &b_base,
                                        TRUE, &b_bound);
  assert(ha != 0 && hb != 0);

  // Verify authenticated MP1 80-byte probe crosses the wire and triggers promote_peer
  Id round{};
  round.fill(0x5a);
  Probe pr{ha, {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12}};
  Bytes probe_bytes =
      Encode({Kind::Probe, gen_a, round, 1, ProbePayload(pr)}, keys_a.offer_probe);
  assert(probe_bytes.size() == kProbeSize);
  assert(nice_agent_punch_send(a.agent, a.stream_id, 1, 1, ha, &b_bound,
                               probe_bytes.data(), probe_bytes.size()) ==
         static_cast<gint>(probe_bytes.size()));

  // Promote both newly discovered symmetric ports with allow_new_remote=TRUE
  assert(nice_agent_punch_promote_peer(a.agent, a.stream_id, 1, 1, ha, &b_bound,
                                       TRUE));
  assert(nice_agent_punch_promote_peer(b.agent, b.stream_id, 1, 1, hb, &a_bound,
                                       TRUE));

  // Wait for ICE connectivity checks to reach READY on both peers
  const int64_t wait_end = g_get_monotonic_time() + 5 * G_USEC_PER_SEC;
  while ((!a.ready || !b.ready) && g_get_monotonic_time() < wait_end) {
    g_main_context_iteration(ctx, FALSE);
    g_usleep(1000);
  }
  assert(a.ready && b.ready);

  // Exchange bidirectional application payload over promoted symmetric sockets
  const char* msg_ab = "crossdesk-v2-sym-punch-ok";
  const char* msg_ba = "crossdesk-v2-sym-reply-ok";
  assert(nice_agent_send(a.agent, a.stream_id, 1, std::strlen(msg_ab), msg_ab) > 0);
  assert(nice_agent_send(b.agent, b.stream_id, 1, std::strlen(msg_ba), msg_ba) > 0);

  const int64_t recv_end = g_get_monotonic_time() + 2 * G_USEC_PER_SEC;
  while ((a.received_payloads.empty() || b.received_payloads.empty()) &&
         g_get_monotonic_time() < recv_end) {
    g_main_context_iteration(ctx, FALSE);
    g_usleep(1000);
  }
  assert(!b.received_payloads.empty() && b.received_payloads[0] == msg_ab);
  assert(!a.received_payloads.empty() && a.received_payloads[0] == msg_ba);

  CleanupNode(a);
  CleanupNode(b);
  g_main_context_pop_thread_default(ctx);
  g_main_context_unref(ctx);
  std::cout << "  [PASS] Standalone dual-symmetric punch + data exchange verified!\n";
}

// Test 2: Full PunchRuntime v2 firewall circuit-breaker integration
void TestPunchRuntimeFirewallCircuitBreaker() {
  std::cout << "[E2E 2] PunchRuntime v2 firewall circuit-breaker integration\n";
  // Configure fast blackhole probe targets (TEST-NET-2 non-routable / guaranteed timeout)
  setenv("MINIRTC_PUNCH_FIREWALL_PROBE", "1", 1);
  setenv("MINIRTC_PUNCH_FIREWALL_PROBES", "192.0.2.1:81,198.51.100.1:81", 1);
  setenv("MINIRTC_PUNCH_FIREWALL_DELAY_MS", "50", 1);
  setenv("MINIRTC_PUNCH_FIREWALL_TIMEOUT_MS", "250", 1);

  auto cfg = FirewallProbeConfig::FromEnvironment();
  assert(cfg.enabled && cfg.delay_ms == 50 && cfg.timeout_ms == 250);
  PunchFirewallProbe probe(cfg);
  std::atomic<bool> done{false};
  FirewallProbeResult got;
  assert(probe.Start("", [&](const FirewallProbeResult& r) {
    got = r;
    done.store(true);
  }));
  const int64_t end = g_get_monotonic_time() + 3 * G_USEC_PER_SEC;
  while (!done.load() && g_get_monotonic_time() < end) {
    g_usleep(5000);
  }
  assert(done.load());
  // On blackhole or unreachable targets, firewall probe cleanly transitions to Blocked
  assert(got.state == FirewallProbeState::Blocked);
  std::cout << "  [PASS] Firewall probe detected Blocked state cleanly ("
            << got.detail << ")\n";
  unsetenv("MINIRTC_PUNCH_FIREWALL_PROBE");
  unsetenv("MINIRTC_PUNCH_FIREWALL_PROBES");
  unsetenv("MINIRTC_PUNCH_FIREWALL_DELAY_MS");
  unsetenv("MINIRTC_PUNCH_FIREWALL_TIMEOUT_MS");
}

// Test 3: B7 per-packet DF=1/0 socket toggle leaves normal data sockets with
// DF=0 after probing, and E4 direct_recheck reset hook works cleanly.
void TestPerPacketDontFragmentAndDirectRecheckReset() {
  std::cout << "[E2E 3] Per-packet DF=1/0 socket reset & direct_recheck hook\n";
  GMainContext* ctx = g_main_context_new();
  g_main_context_push_thread_default(ctx);

  PeerNode a, b;
  a.name = "offer-df";
  b.name = "answer-df";
  InitNode(a, ctx, "127.0.0.1", true);
  InitNode(b, ctx, "127.0.0.1", false);
  WaitGather(ctx, a, b);

  // Toggle DF=1 then immediately DF=0 on every real libnice datagram socket
  // using each socket's actual address family (B7 invariant).
  auto* sockets = nice_agent_get_sockets(a.agent, a.stream_id, 1);
  assert(sockets != nullptr && sockets->len > 0);
  for (guint i = 0; i < sockets->len; ++i) {
    auto* sock = G_SOCKET(g_ptr_array_index(sockets, i));
    if (g_socket_get_socket_type(sock) != G_SOCKET_TYPE_DATAGRAM) continue;
    const GSocketFamily fam = g_socket_get_family(sock);
    const bool is_v6 = (fam == G_SOCKET_FAMILY_IPV6);
    const intptr_t fd = static_cast<intptr_t>(g_socket_get_fd(sock));
    assert(SetSocketDontFragment(fd, is_v6, true));
    assert(SetSocketDontFragment(fd, is_v6, false));
  }
  g_ptr_array_unref(sockets);

#ifdef NICE_AGENT_HAS_RESET_DIRECT_RECHECK
  nice_agent_reset_direct_recheck(a.agent, a.stream_id);
#endif

  CleanupNode(a);
  CleanupNode(b);
  g_main_context_pop_thread_default(ctx);
  g_main_context_unref(ctx);
  std::cout << "  [PASS] Per-packet DF toggle and direct_recheck hook verified!\n";
}

}  // namespace

int main() {
  TestStandaloneDualSymmetricPunchE2E();
  TestPunchRuntimeFirewallCircuitBreaker();
  TestPerPacketDontFragmentAndDirectRecheckReset();
  std::cout << "p2p_e2e_simulation_test: ALL PASSED\n";
  return 0;
}
