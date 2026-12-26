#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <functional>
#include <future>
#include <iostream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include <glib.h>
#include "nice/agent.h"
#include "nice/punch.h"

// Keep test assertions active regardless of NDEBUG.
#undef NDEBUG
#include <cassert>

namespace {

uint16_t ReserveUnusedUdpLoopbackPort() {
#ifdef _WIN32
  SOCKET sock = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  assert(sock != INVALID_SOCKET);
#else
  int sock = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  assert(sock >= 0);
#endif
  sockaddr_in sa{};
  sa.sin_family = AF_INET;
  sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  sa.sin_port = 0;
  assert(::bind(sock, reinterpret_cast<const sockaddr*>(&sa), sizeof(sa)) == 0);
  socklen_t len = sizeof(sa);
  assert(::getsockname(sock, reinterpret_cast<sockaddr*>(&sa), &len) == 0);
  const uint16_t port = ntohs(sa.sin_port);
#ifdef _WIN32
  ::closesocket(sock);
#else
  ::close(sock);
#endif
  assert(port != 0);
  return port;
}

NiceAddress MakeAddress(const char* ip, uint16_t port) {
  NiceAddress addr;
  nice_address_init(&addr);
  assert(nice_address_set_from_string(&addr, ip));
  nice_address_set_port(&addr, port);
  return addr;
}

struct EmittedCandidate {
  NiceCandidateType type = NICE_CANDIDATE_TYPE_HOST;
  NiceCandidateTransport transport = NICE_CANDIDATE_TRANSPORT_UDP;
  NiceAddress addr{};
  NiceAddress base_addr{};
  std::string foundation;
  bool has_username = false;
  bool has_password = false;
};

struct MainContextPeer {
  GMainContext* ctx = nullptr;
  GMainLoop* loop = nullptr;
  std::thread thread;
  NiceAgent* agent = nullptr;
  guint stream_id = 0;

  std::mutex mu;
  std::condition_variable cv;
  NiceComponentState state = NICE_COMPONENT_STATE_DISCONNECTED;
  bool ever_failed = false;
  bool gathering_done = false;
  bool selected_pair_seen = false;
  size_t selected_pair_count = 0;
  NiceAddress selected_local_addr{};
  NiceAddress selected_remote_addr{};
  std::vector<EmittedCandidate> emitted_candidates;
  std::vector<std::vector<uint8_t>> received;

  explicit MainContextPeer(bool controlling,
                           guint relay_upgrade_timeout_ms = 15000) {
    nice_address_init(&selected_local_addr);
    nice_address_init(&selected_remote_addr);
    ctx = g_main_context_new();
    loop = g_main_loop_new(ctx, FALSE);
    thread = std::thread([this]() {
      g_main_context_push_thread_default(ctx);
      g_main_loop_run(loop);
      g_main_context_pop_thread_default(ctx);
    });
    Invoke([this, controlling, relay_upgrade_timeout_ms]() {
      agent = static_cast<NiceAgent*>(g_object_new(
          NICE_TYPE_AGENT,
          "main-context", ctx,
          "compatibility", NICE_COMPATIBILITY_RFC5245,
          "controlling-mode", controlling ? TRUE : FALSE,
          "nomination-mode", NICE_NOMINATION_MODE_REGULAR,
          "relay-upgrade-timeout", relay_upgrade_timeout_ms,
          "support-renomination", TRUE,
          "upnp", FALSE,
          nullptr));
      g_signal_connect(G_OBJECT(agent), "component-state-changed",
                       G_CALLBACK(&MainContextPeer::OnStateChanged), this);
      g_signal_connect(G_OBJECT(agent), "new-selected-pair-full",
                       G_CALLBACK(&MainContextPeer::OnNewSelectedPair), this);
      g_signal_connect(G_OBJECT(agent), "candidate-gathering-done",
                       G_CALLBACK(&MainContextPeer::OnGatheringDone), this);
      g_signal_connect(G_OBJECT(agent), "new-candidate-full",
                       G_CALLBACK(&MainContextPeer::OnNewCandidateFull), this);
      stream_id = nice_agent_add_stream(agent, 1);
      assert(stream_id > 0);
      assert(nice_agent_attach_recv(agent, stream_id, 1, ctx,
                                    &MainContextPeer::OnRecv, this));
    });
  }

  ~MainContextPeer() {
    Invoke([this]() {
      if (agent) {
        g_object_unref(agent);
        agent = nullptr;
      }
      g_main_loop_quit(loop);
    });
    if (thread.joinable()) thread.join();
    g_main_loop_unref(loop);
    g_main_context_unref(ctx);
  }

  void Invoke(std::function<void()> fn) {
    struct Payload {
      std::function<void()> fn;
      std::promise<void> done;
    };
    auto* p = new Payload{std::move(fn), {}};
    auto fut = p->done.get_future();
    g_main_context_invoke_full(
        ctx, G_PRIORITY_DEFAULT,
        [](gpointer data) -> gboolean {
          auto* pay = static_cast<Payload*>(data);
          pay->fn();
          pay->done.set_value();
          delete pay;
          return G_SOURCE_REMOVE;
        },
        p, nullptr);
    fut.get();
  }

  bool WaitReady(int timeout_ms) {
    std::unique_lock<std::mutex> lk(mu);
    return cv.wait_for(lk, std::chrono::milliseconds(timeout_ms), [&]() {
      return state == NICE_COMPONENT_STATE_READY && selected_pair_seen;
    });
  }

  bool WaitGatheringDone(int timeout_ms) {
    std::unique_lock<std::mutex> lk(mu);
    return cv.wait_for(lk, std::chrono::milliseconds(timeout_ms),
                       [&]() { return gathering_done; });
  }

  bool WaitSelectedPair(const NiceAddress& expected_local,
                        const NiceAddress& expected_remote,
                        int timeout_ms) {
    std::unique_lock<std::mutex> lk(mu);
    return cv.wait_for(lk, std::chrono::milliseconds(timeout_ms), [&]() {
      return selected_pair_seen &&
             nice_address_equal(&selected_local_addr, &expected_local) &&
             nice_address_equal(&selected_remote_addr, &expected_remote);
    });
  }

  bool WaitReceivedCount(size_t expected, int timeout_ms) {
    std::unique_lock<std::mutex> lk(mu);
    return cv.wait_for(lk, std::chrono::milliseconds(timeout_ms),
                       [&]() { return received.size() >= expected; });
  }

  static void OnStateChanged(NiceAgent*, guint, guint, guint st, gpointer data) {
    auto* self = static_cast<MainContextPeer*>(data);
    {
      std::lock_guard<std::mutex> lk(self->mu);
      self->state = static_cast<NiceComponentState>(st);
      if (self->state == NICE_COMPONENT_STATE_FAILED) {
        self->ever_failed = true;
      }
    }
    self->cv.notify_all();
  }

  static void OnNewSelectedPair(NiceAgent*, guint, guint,
                                NiceCandidate* lcand, NiceCandidate* rcand,
                                gpointer data) {
    auto* self = static_cast<MainContextPeer*>(data);
    {
      std::lock_guard<std::mutex> lk(self->mu);
      self->selected_pair_seen = true;
      ++self->selected_pair_count;
      self->selected_local_addr = lcand->addr;
      self->selected_remote_addr = rcand->addr;
    }
    self->cv.notify_all();
  }

  static void OnGatheringDone(NiceAgent*, guint, gpointer data) {
    auto* self = static_cast<MainContextPeer*>(data);
    {
      std::lock_guard<std::mutex> lk(self->mu);
      self->gathering_done = true;
    }
    self->cv.notify_all();
  }

  static void OnNewCandidateFull(NiceAgent*, NiceCandidate* cand, gpointer data) {
    auto* self = static_cast<MainContextPeer*>(data);
    {
      std::lock_guard<std::mutex> lk(self->mu);
      EmittedCandidate e;
      e.type = cand->type;
      e.transport = cand->transport;
      e.addr = cand->addr;
      e.base_addr = cand->base_addr;
      e.foundation = cand->foundation;
      e.has_username = (cand->username != nullptr && cand->username[0] != '\0');
      e.has_password = (cand->password != nullptr && cand->password[0] != '\0');
      self->emitted_candidates.push_back(std::move(e));
    }
    self->cv.notify_all();
  }

  static void OnRecv(NiceAgent*, guint, guint, guint len, gchar* buf,
                     gpointer data) {
    auto* self = static_cast<MainContextPeer*>(data);
    {
      std::lock_guard<std::mutex> lk(self->mu);
      self->received.emplace_back(
          reinterpret_cast<const uint8_t*>(buf),
          reinterpret_cast<const uint8_t*>(buf) + len);
    }
    self->cv.notify_all();
  }
};

void TestPunchV2AbiVersion() {
  assert(NICE_PUNCH_V2_ABI >= 4);
  assert(nice_agent_punch_get_v2_abi() == NICE_PUNCH_V2_ABI);
  assert(nice_agent_punch_get_v1_abi() == NICE_PUNCH_V1_ABI);
  std::cout << "[PASS] TestPunchV2AbiVersion (ABI=" << nice_agent_punch_get_v2_abi()
            << ")" << std::endl;
}

void TestAddPortmappedCandidate() {
  MainContextPeer peer(true);

  NiceAddress loopback = MakeAddress("127.0.0.1", 0);
  peer.Invoke([&]() {
    assert(nice_agent_add_local_address(peer.agent, &loopback));
    assert(nice_agent_set_relay_info(peer.agent, peer.stream_id, 1,
                                     "198.51.100.10", 3478, "turnuser",
                                     "turnpass", NICE_RELAY_TYPE_TURN_UDP));
    assert(nice_agent_set_remote_credentials(peer.agent, peer.stream_id,
                                             "remUfrag123", "remPwd1234567890123456"));
    assert(nice_agent_gather_candidates(peer.agent, peer.stream_id));
  });
  assert(peer.WaitGatheringDone(5000));

  NiceAddress base_host{};
  nice_address_init(&base_host);
  peer.Invoke([&]() {
    // Add a RELAYED remote candidate so we can verify RELAYED address rejection.
    NiceCandidate* relay = nice_candidate_new(NICE_CANDIDATE_TYPE_RELAYED);
    relay->stream_id = peer.stream_id;
    relay->component_id = 1;
    relay->transport = NICE_CANDIDATE_TRANSPORT_UDP;
    relay->addr = MakeAddress("198.51.100.20", 49152);
    relay->base_addr = relay->addr;
    relay->priority = 1000;
    g_strlcpy(relay->foundation, "relay1", NICE_CANDIDATE_MAX_FOUNDATION);
    relay->username = g_strdup("remUfrag123");
    relay->password = g_strdup("remPwd1234567890123456");
    GSList* list = g_slist_append(nullptr, relay);
    assert(nice_agent_set_remote_candidates(peer.agent, peer.stream_id, 1, list) == 1);
    g_slist_free_full(list, reinterpret_cast<GDestroyNotify>(nice_candidate_free));

    // Locate gathered local UDP HOST candidate on 127.0.0.1.
    GSList* locals = nice_agent_get_local_candidates(peer.agent, peer.stream_id, 1);
    bool found_host = false;
    for (GSList* i = locals; i; i = i->next) {
      auto* c = static_cast<NiceCandidate*>(i->data);
      if (c->type == NICE_CANDIDATE_TYPE_HOST &&
          c->transport == NICE_CANDIDATE_TRANSPORT_UDP) {
        base_host = c->addr;
        found_host = true;
        break;
      }
    }
    g_slist_free_full(locals, reinterpret_cast<GDestroyNotify>(nice_candidate_free));
    assert(found_host);
    assert(nice_address_get_port(&base_host) > 0);
  });

  size_t emitted_before = 0;
  {
    std::lock_guard<std::mutex> lk(peer.mu);
    emitted_before = peer.emitted_candidates.size();
  }

  // Negative validations: invalid args, zero mapped port, mismatched family,
  // unspecified/link-local mapped addr, unknown base, TURN server & RELAYED addr.
  peer.Invoke([&]() {
    NiceAddress valid_mapped = MakeAddress("203.0.113.42", 51820);
    NiceAddress zero_port_mapped = MakeAddress("203.0.113.42", 0);
    NiceAddress unspec_mapped = MakeAddress("0.0.0.0", 51820);
    NiceAddress linklocal_mapped = MakeAddress("169.254.10.20", 51820);
    NiceAddress v6_mapped = MakeAddress("2001:db8::42", 51820);
    NiceAddress wrong_base_ip = MakeAddress("10.255.254.1", 12345);
    NiceAddress wrong_base_port = MakeAddress("127.0.0.1",
        static_cast<uint16_t>(nice_address_get_port(&base_host) == 65535 ? 65534 :
                              nice_address_get_port(&base_host) + 1));
    NiceAddress turn_exact = MakeAddress("198.51.100.10", 3478);
    NiceAddress turn_other_port = MakeAddress("198.51.100.10", 50000);
    NiceAddress relayed_exact = MakeAddress("198.51.100.20", 49152);

    assert(!nice_agent_add_portmapped_candidate(peer.agent, peer.stream_id, 1,
                                                nullptr, &valid_mapped));
    assert(!nice_agent_add_portmapped_candidate(peer.agent, peer.stream_id, 1,
                                                &base_host, nullptr));
    assert(!nice_agent_add_portmapped_candidate(peer.agent, peer.stream_id, 1,
                                                &base_host, &zero_port_mapped));
    assert(!nice_agent_add_portmapped_candidate(peer.agent, peer.stream_id, 1,
                                                &base_host, &unspec_mapped));
    assert(!nice_agent_add_portmapped_candidate(peer.agent, peer.stream_id, 1,
                                                &base_host, &linklocal_mapped));
    assert(!nice_agent_add_portmapped_candidate(peer.agent, peer.stream_id, 1,
                                                &base_host, &v6_mapped));
    assert(!nice_agent_add_portmapped_candidate(peer.agent, peer.stream_id, 1,
                                                &wrong_base_ip, &valid_mapped));
    assert(!nice_agent_add_portmapped_candidate(peer.agent, peer.stream_id, 1,
                                                &wrong_base_port, &valid_mapped));
    assert(!nice_agent_add_portmapped_candidate(peer.agent, peer.stream_id, 1,
                                                &base_host, &turn_exact));
    assert(!nice_agent_add_portmapped_candidate(peer.agent, peer.stream_id, 1,
                                                &base_host, &turn_other_port));
    assert(!nice_agent_add_portmapped_candidate(peer.agent, peer.stream_id, 1,
                                                &base_host, &relayed_exact));
    assert(!nice_agent_add_portmapped_candidate(peer.agent, 999, 1,
                                                &base_host, &valid_mapped));
  });

  {
    std::lock_guard<std::mutex> lk(peer.mu);
    assert(peer.emitted_candidates.size() == emitted_before);
  }

  // Positive injection with exact base_addr + port.
  NiceAddress mapped1 = MakeAddress("203.0.113.42", 51820);
  peer.Invoke([&]() {
    assert(nice_agent_add_portmapped_candidate(peer.agent, peer.stream_id, 1,
                                               &base_host, &mapped1));
  });

  {
    std::lock_guard<std::mutex> lk(peer.mu);
    assert(peer.emitted_candidates.size() == emitted_before + 1);
    const auto& emitted = peer.emitted_candidates.back();
    assert(emitted.type == NICE_CANDIDATE_TYPE_SERVER_REFLEXIVE);
    assert(emitted.transport == NICE_CANDIDATE_TRANSPORT_UDP);
    assert(emitted.foundation == "pmap-51820");
    assert(nice_address_equal(&emitted.addr, &mapped1));
    assert(nice_address_equal(&emitted.base_addr, &base_host));
    assert(!emitted.has_username && !emitted.has_password);
  }

  // Idempotency: duplicate call must succeed without re-emitting or duplicating.
  peer.Invoke([&]() {
    assert(nice_agent_add_portmapped_candidate(peer.agent, peer.stream_id, 1,
                                               &base_host, &mapped1));
    GSList* locals = nice_agent_get_local_candidates(peer.agent, peer.stream_id, 1);
    int pmap_count = 0;
    for (GSList* i = locals; i; i = i->next) {
      auto* c = static_cast<NiceCandidate*>(i->data);
      if (c->type == NICE_CANDIDATE_TYPE_SERVER_REFLEXIVE &&
          nice_address_equal(&c->addr, &mapped1)) {
        ++pmap_count;
      }
    }
    g_slist_free_full(locals, reinterpret_cast<GDestroyNotify>(nice_candidate_free));
    assert(pmap_count == 1);
  });

  {
    std::lock_guard<std::mutex> lk(peer.mu);
    assert(peer.emitted_candidates.size() == emitted_before + 1);
  }

  // Wildcard base_addr (port == 0) injection with a second mapped port.
  NiceAddress base_wildcard = MakeAddress("127.0.0.1", 0);
  NiceAddress mapped2 = MakeAddress("203.0.113.42", 51821);
  peer.Invoke([&]() {
    assert(nice_agent_add_portmapped_candidate(peer.agent, peer.stream_id, 1,
                                               &base_wildcard, &mapped2));
  });

  {
    std::lock_guard<std::mutex> lk(peer.mu);
    assert(peer.emitted_candidates.size() == emitted_before + 2);
    const auto& emitted = peer.emitted_candidates.back();
    assert(emitted.type == NICE_CANDIDATE_TYPE_SERVER_REFLEXIVE);
    assert(emitted.foundation == "pmap-51821");
    assert(nice_address_equal(&emitted.addr, &mapped2));
    assert(nice_address_equal(&emitted.base_addr, &base_host));
  }

  std::cout << "[PASS] TestAddPortmappedCandidate" << std::endl;
}

void TestPunchExtendDeadline() {
  MainContextPeer peer(true);

  NiceAddress loopback = MakeAddress("127.0.0.1", 0);
  peer.Invoke([&]() {
    assert(nice_agent_add_local_address(peer.agent, &loopback));
    assert(nice_agent_gather_candidates(peer.agent, peer.stream_id));
  });
  assert(peer.WaitGatheringDone(5000));

  peer.Invoke([&]() {
    const gint64 now = g_get_monotonic_time();
    const gint64 initial_deadline = now + 5 * G_USEC_PER_SEC;
    assert(nice_agent_punch_set_standalone(peer.agent, peer.stream_id, 1, TRUE,
                                           initial_deadline));
    assert(nice_agent_punch_get_deadline(peer.agent, peer.stream_id, 1) ==
           initial_deadline);

    // Past or zero deadline and invalid stream must fail cleanly.
    assert(!nice_agent_punch_extend_deadline(peer.agent, peer.stream_id, 1,
                                             now - G_USEC_PER_SEC));
    assert(!nice_agent_punch_extend_deadline(peer.agent, peer.stream_id, 1, 0));
    assert(!nice_agent_punch_extend_deadline(peer.agent, 999, 1,
                                             now + 20 * G_USEC_PER_SEC));
    assert(nice_agent_punch_get_deadline(peer.agent, peer.stream_id, 1) ==
           initial_deadline);

    // Extending forward increases nice_agent_punch_get_deadline.
    const gint64 extended_deadline = now + 25 * G_USEC_PER_SEC;
    assert(nice_agent_punch_extend_deadline(peer.agent, peer.stream_id, 1,
                                            extended_deadline));
    assert(nice_agent_punch_get_deadline(peer.agent, peer.stream_id, 1) ==
           extended_deadline);

    // Monotonicity: a shorter future deadline must never shrink the deadline.
    const gint64 shorter_deadline = now + 10 * G_USEC_PER_SEC;
    assert(nice_agent_punch_extend_deadline(peer.agent, peer.stream_id, 1,
                                            shorter_deadline));
    assert(nice_agent_punch_get_deadline(peer.agent, peer.stream_id, 1) ==
           extended_deadline);

    // Safety clamp: extending far beyond 300s is clamped to at most now + 300s.
    const gint64 before_clamp = g_get_monotonic_time();
    assert(nice_agent_punch_extend_deadline(peer.agent, peer.stream_id, 1,
                                            before_clamp + 900 * G_USEC_PER_SEC));
    const gint64 after_clamp = g_get_monotonic_time();
    const gint64 clamped = nice_agent_punch_get_deadline(peer.agent, peer.stream_id, 1);
    assert(clamped > extended_deadline);
    assert(clamped >= before_clamp + 299 * G_USEC_PER_SEC);
    assert(clamped <= after_clamp + 300 * G_USEC_PER_SEC);

    // Forced relay fallback mode rejects deadline extension until returned to Auto.
    (void)nice_agent_set_relay_fallback(peer.agent, peer.stream_id, 1, 1);
    assert(!nice_agent_punch_extend_deadline(peer.agent, peer.stream_id, 1,
                                             after_clamp + 60 * G_USEC_PER_SEC));
    assert(nice_agent_set_relay_fallback(peer.agent, peer.stream_id, 1, 0));
    assert(nice_agent_punch_extend_deadline(peer.agent, peer.stream_id, 1,
                                            after_clamp + 60 * G_USEC_PER_SEC));
  });

  std::cout << "[PASS] TestPunchExtendDeadline" << std::endl;
}

void SendAndVerifyBidirectional(MainContextPeer& offer, MainContextPeer& answer,
                                const std::string& tag) {
  size_t offer_before = 0;
  size_t answer_before = 0;
  {
    std::lock_guard<std::mutex> lk(offer.mu);
    offer_before = offer.received.size();
  }
  {
    std::lock_guard<std::mutex> lk(answer.mu);
    answer_before = answer.received.size();
  }

  const std::string o2a = "O2A_" + tag;
  const std::string a2o = "A2O_" + tag;
  assert(nice_agent_send(offer.agent, offer.stream_id, 1,
                         static_cast<guint>(o2a.size()), o2a.c_str()) ==
         static_cast<gint>(o2a.size()));
  assert(nice_agent_send(answer.agent, answer.stream_id, 1,
                         static_cast<guint>(a2o.size()), a2o.c_str()) ==
         static_cast<gint>(a2o.size()));

  assert(answer.WaitReceivedCount(answer_before + 1, 5000));
  assert(offer.WaitReceivedCount(offer_before + 1, 5000));

  {
    std::lock_guard<std::mutex> lk(answer.mu);
    std::string got(answer.received.back().begin(), answer.received.back().end());
    assert(got == o2a);
  }
  {
    std::lock_guard<std::mutex> lk(offer.mu);
    std::string got(offer.received.back().begin(), offer.received.back().end());
    assert(got == a2o);
  }
}

void TestSelectBetterDirectPairEndToEnd() {
  MainContextPeer offer(true);
  MainContextPeer answer(false);

  // Register 127.0.0.1 twice on each peer so each gathers two distinct UDP HOST sockets.
  NiceAddress lo1 = MakeAddress("127.0.0.1", 0);
  NiceAddress lo2 = MakeAddress("127.0.0.1", 0);
  offer.Invoke([&]() {
    assert(nice_agent_add_local_address(offer.agent, &lo1));
    assert(nice_agent_add_local_address(offer.agent, &lo2));
    assert(nice_agent_gather_candidates(offer.agent, offer.stream_id));
  });
  answer.Invoke([&]() {
    assert(nice_agent_add_local_address(answer.agent, &lo1));
    assert(nice_agent_add_local_address(answer.agent, &lo2));
    assert(nice_agent_gather_candidates(answer.agent, answer.stream_id));
  });
  assert(offer.WaitGatheringDone(5000));
  assert(answer.WaitGatheringDone(5000));

  // Exchange credentials.
  std::string offer_ufrag, offer_pwd, answer_ufrag, answer_pwd;
  offer.Invoke([&]() {
    gchar* u = nullptr;
    gchar* p = nullptr;
    assert(nice_agent_get_local_credentials(offer.agent, offer.stream_id, &u, &p));
    offer_ufrag = u;
    offer_pwd = p;
    g_free(u);
    g_free(p);
  });
  answer.Invoke([&]() {
    gchar* u = nullptr;
    gchar* p = nullptr;
    assert(nice_agent_get_local_credentials(answer.agent, answer.stream_id, &u, &p));
    answer_ufrag = u;
    answer_pwd = p;
    g_free(u);
    g_free(p);
  });
  offer.Invoke([&]() {
    assert(nice_agent_set_remote_credentials(offer.agent, offer.stream_id,
                                             answer_ufrag.c_str(), answer_pwd.c_str()));
  });
  answer.Invoke([&]() {
    assert(nice_agent_set_remote_credentials(answer.agent, answer.stream_id,
                                             offer_ufrag.c_str(), offer_pwd.c_str()));
  });

  // Collect the two distinct UDP HOST candidates from each peer.
  std::vector<NiceCandidate*> offer_hosts;
  std::vector<NiceCandidate*> answer_hosts;
  offer.Invoke([&]() {
    GSList* locals = nice_agent_get_local_candidates(offer.agent, offer.stream_id, 1);
    for (GSList* i = locals; i; i = i->next) {
      auto* c = static_cast<NiceCandidate*>(i->data);
      if (c->type == NICE_CANDIDATE_TYPE_HOST &&
          c->transport == NICE_CANDIDATE_TRANSPORT_UDP) {
        offer_hosts.push_back(nice_candidate_copy(c));
      }
    }
    g_slist_free_full(locals, reinterpret_cast<GDestroyNotify>(nice_candidate_free));
  });
  answer.Invoke([&]() {
    GSList* locals = nice_agent_get_local_candidates(answer.agent, answer.stream_id, 1);
    for (GSList* i = locals; i; i = i->next) {
      auto* c = static_cast<NiceCandidate*>(i->data);
      if (c->type == NICE_CANDIDATE_TYPE_HOST &&
          c->transport == NICE_CANDIDATE_TRANSPORT_UDP) {
        answer_hosts.push_back(nice_candidate_copy(c));
      }
    }
    g_slist_free_full(locals, reinterpret_cast<GDestroyNotify>(nice_candidate_free));
  });
  assert(offer_hosts.size() >= 2);
  assert(answer_hosts.size() >= 2);
  assert(!nice_address_equal(&offer_hosts[0]->addr, &offer_hosts[1]->addr));
  assert(!nice_address_equal(&answer_hosts[0]->addr, &answer_hosts[1]->addr));

  // Phase 1: Exchange ONLY candidate 0 so both peers connect and settle on pair 1.
  offer.Invoke([&]() {
    NiceCandidate* rc = nice_candidate_copy(answer_hosts[0]);
    rc->username = g_strdup(answer_ufrag.c_str());
    rc->password = g_strdup(answer_pwd.c_str());
    GSList* list = g_slist_append(nullptr, rc);
    assert(nice_agent_set_remote_candidates(offer.agent, offer.stream_id, 1, list) == 1);
    g_slist_free_full(list, reinterpret_cast<GDestroyNotify>(nice_candidate_free));
  });
  answer.Invoke([&]() {
    NiceCandidate* rc = nice_candidate_copy(offer_hosts[0]);
    rc->username = g_strdup(offer_ufrag.c_str());
    rc->password = g_strdup(offer_pwd.c_str());
    GSList* list = g_slist_append(nullptr, rc);
    assert(nice_agent_set_remote_candidates(answer.agent, answer.stream_id, 1, list) == 1);
    g_slist_free_full(list, reinterpret_cast<GDestroyNotify>(nice_candidate_free));
  });

  assert(offer.WaitReady(5000));
  assert(answer.WaitReady(5000));

  // Identify which of the two local sockets on offer was selected in Phase 1,
  // and designate the unused socket pair as Pair 2.
  NiceAddress pair1_offer{};
  NiceAddress pair1_answer{};
  nice_address_init(&pair1_offer);
  nice_address_init(&pair1_answer);
  offer.Invoke([&]() {
    NiceCandidate* sel_l = nullptr;
    NiceCandidate* sel_r = nullptr;
    assert(nice_agent_get_selected_pair(offer.agent, offer.stream_id, 1,
                                        &sel_l, &sel_r));
    assert(sel_l && sel_r);
    pair1_offer = sel_l->addr;
    pair1_answer = sel_r->addr;
  });
  const bool offer_picked_first = nice_address_equal(&pair1_offer, &offer_hosts[0]->addr);
  assert(offer_picked_first || nice_address_equal(&pair1_offer, &offer_hosts[1]->addr));
  const bool answer_picked_first = nice_address_equal(&pair1_answer, &answer_hosts[0]->addr);
  assert(answer_picked_first || nice_address_equal(&pair1_answer, &answer_hosts[1]->addr));
  const NiceAddress offer_addr1 = pair1_offer;
  const NiceAddress offer_addr2 = offer_picked_first ? offer_hosts[1]->addr : offer_hosts[0]->addr;
  const NiceAddress answer_addr1 = pair1_answer;
  const NiceAddress answer_addr2 = answer_picked_first ? answer_hosts[1]->addr : answer_hosts[0]->addr;
  assert(answer.WaitSelectedPair(answer_addr1, offer_addr1, 5000));

  SendAndVerifyBidirectional(offer, answer, "PAIR1_INITIAL");

  // Validation checks before introducing pair 2.
  offer.Invoke([&]() {
    NiceAddress zero_port = MakeAddress("127.0.0.1", 0);
    NiceAddress unknown = MakeAddress("127.0.0.1", 1);
    assert(!nice_agent_select_better_direct_pair(offer.agent, offer.stream_id, 1,
                                                 nullptr, &answer_addr1));
    assert(!nice_agent_select_better_direct_pair(offer.agent, offer.stream_id, 1,
                                                 &zero_port, &answer_addr1));
    assert(!nice_agent_select_better_direct_pair(offer.agent, offer.stream_id, 1,
                                                 &offer_addr1, &unknown));
    // Already-selected pair must succeed idempotently.
    assert(nice_agent_select_better_direct_pair(offer.agent, offer.stream_id, 1,
                                                &offer_addr1, &answer_addr1));
  });

  // Phase 2: Ensure both peers know candidate 2 and switch to pair 2.
  offer.Invoke([&]() {
    NiceCandidate* rc = nice_candidate_copy(answer_picked_first ? answer_hosts[1] : answer_hosts[0]);
    rc->username = g_strdup(answer_ufrag.c_str());
    rc->password = g_strdup(answer_pwd.c_str());
    GSList* list = g_slist_append(nullptr, rc);
    assert(nice_agent_set_remote_candidates(offer.agent, offer.stream_id, 1, list) >= 0);
    g_slist_free_full(list, reinterpret_cast<GDestroyNotify>(nice_candidate_free));
  });
  answer.Invoke([&]() {
    NiceCandidate* rc = nice_candidate_copy(offer_picked_first ? offer_hosts[1] : offer_hosts[0]);
    rc->username = g_strdup(offer_ufrag.c_str());
    rc->password = g_strdup(offer_pwd.c_str());
    GSList* list = g_slist_append(nullptr, rc);
    assert(nice_agent_set_remote_candidates(answer.agent, answer.stream_id, 1, list) >= 0);
    g_slist_free_full(list, reinterpret_cast<GDestroyNotify>(nice_candidate_free));
  });

  // Trigger authenticated re-nomination from controlling side onto (offer_addr2 <-> answer_addr2).
  offer.Invoke([&]() {
    assert(nice_agent_select_better_direct_pair(offer.agent, offer.stream_id, 1,
                                                &offer_addr2, &answer_addr2));
  });

  // Both controlling and controlled peers must verify via STUN and switch to pair 2.
  assert(offer.WaitSelectedPair(offer_addr2, answer_addr2, 5000));
  assert(answer.WaitSelectedPair(answer_addr2, offer_addr2, 5000));
  SendAndVerifyBidirectional(offer, answer, "PAIR2_SWITCHED");

  // Phase 2b: Single-sided endpoint change (offer_addr1 <-> answer_addr2, same remote on offer /
  // same local on answer) must also re-nominate both peers cleanly.
  offer.Invoke([&]() {
    assert(nice_agent_select_better_direct_pair(offer.agent, offer.stream_id, 1,
                                                &offer_addr1, &answer_addr2));
  });
  assert(offer.WaitSelectedPair(offer_addr1, answer_addr2, 5000));
  assert(answer.WaitSelectedPair(answer_addr2, offer_addr1, 5000));
  SendAndVerifyBidirectional(offer, answer, "PAIR2B_SINGLE_SIDE_SWITCH");

  // Controlled side triggering check on pair 1 keeps media flowing without unilaterally switching.
  answer.Invoke([&]() {
    assert(nice_agent_select_better_direct_pair(answer.agent, answer.stream_id, 1,
                                                &answer_addr1, &offer_addr1));
  });
  SendAndVerifyBidirectional(offer, answer, "CONTROLLED_PROBE");

  // Phase 3: Switch back to pair 1 (already SUCCEEDED in conncheck_list) and verify continuous media.
  offer.Invoke([&]() {
    assert(nice_agent_select_better_direct_pair(offer.agent, offer.stream_id, 1,
                                                &offer_addr1, &answer_addr1));
  });
  assert(offer.WaitSelectedPair(offer_addr1, answer_addr1, 5000));
  assert(answer.WaitSelectedPair(answer_addr1, offer_addr1, 5000));
  SendAndVerifyBidirectional(offer, answer, "PAIR1_REVERTED");

  // Phase 4: Unreachable pair must NEVER cause a blind switch; media stays alive.
  const uint16_t dead_port = ReserveUnusedUdpLoopbackPort();
  NiceAddress dead_remote = MakeAddress("127.0.0.1", dead_port);
  offer.Invoke([&]() {
    NiceCandidate* rc = nice_candidate_new(NICE_CANDIDATE_TYPE_HOST);
    rc->stream_id = offer.stream_id;
    rc->component_id = 1;
    rc->transport = NICE_CANDIDATE_TRANSPORT_UDP;
    rc->addr = dead_remote;
    rc->base_addr = dead_remote;
    rc->priority = answer_hosts[0]->priority;
    g_strlcpy(rc->foundation, "dead1", NICE_CANDIDATE_MAX_FOUNDATION);
    rc->username = g_strdup(answer_ufrag.c_str());
    rc->password = g_strdup(answer_pwd.c_str());
    GSList* list = g_slist_append(nullptr, rc);
    assert(nice_agent_set_remote_candidates(offer.agent, offer.stream_id, 1, list) == 1);
    g_slist_free_full(list, reinterpret_cast<GDestroyNotify>(nice_candidate_free));

    assert(nice_agent_select_better_direct_pair(offer.agent, offer.stream_id, 1,
                                                &offer_addr2, &dead_remote));
  });

  std::this_thread::sleep_for(std::chrono::milliseconds(250));
  offer.Invoke([&]() {
    NiceCandidate* sel_l = nullptr;
    NiceCandidate* sel_r = nullptr;
    assert(nice_agent_get_selected_pair(offer.agent, offer.stream_id, 1,
                                        &sel_l, &sel_r));
    assert(sel_l && sel_r);
    assert(nice_address_equal(&sel_l->addr, &offer_addr1));
    assert(nice_address_equal(&sel_r->addr, &answer_addr1));
  });
  SendAndVerifyBidirectional(offer, answer, "AFTER_UNREACHABLE_PROBE");

  {
    std::lock_guard<std::mutex> lk(offer.mu);
    assert(!offer.ever_failed);
    assert(offer.state == NICE_COMPONENT_STATE_READY);
  }
  {
    std::lock_guard<std::mutex> lk(answer.mu);
    assert(!answer.ever_failed);
    assert(answer.state == NICE_COMPONENT_STATE_READY);
  }

  for (auto* c : offer_hosts) nice_candidate_free(c);
  for (auto* c : answer_hosts) nice_candidate_free(c);

  std::cout << "[PASS] TestSelectBetterDirectPairEndToEnd (pair1 -> pair2 -> pair1 + no blind switch)"
            << std::endl;
}

void TestEcmp16IpWhitelist() {
  MainContextPeer peer(true);

  NiceAddress loopback = MakeAddress("127.0.0.1", 0);
  peer.Invoke([&]() {
    assert(nice_agent_add_local_address(peer.agent, &loopback));
    assert(nice_agent_set_relay_info(peer.agent, peer.stream_id, 1,
                                     "198.51.100.10", 3478, "turnuser",
                                     "turnpass", NICE_RELAY_TYPE_TURN_UDP));
    assert(nice_agent_set_remote_credentials(peer.agent, peer.stream_id,
                                             "remUfragEcmp", "remPwd1234567890123456"));
    assert(nice_agent_gather_candidates(peer.agent, peer.stream_id));
  });
  assert(peer.WaitGatheringDone(5000));

  peer.Invoke([&]() {
    // Register a RELAYED remote candidate to confirm relay IPs remain blocked.
    NiceCandidate* relay = nice_candidate_new(NICE_CANDIDATE_TYPE_RELAYED);
    relay->stream_id = peer.stream_id;
    relay->component_id = 1;
    relay->transport = NICE_CANDIDATE_TRANSPORT_UDP;
    relay->addr = MakeAddress("198.51.100.20", 49152);
    relay->base_addr = relay->addr;
    relay->priority = 1000;
    g_strlcpy(relay->foundation, "relay-ecmp", NICE_CANDIDATE_MAX_FOUNDATION);
    relay->username = g_strdup("remUfragEcmp");
    relay->password = g_strdup("remPwd1234567890123456");
    GSList* list = g_slist_append(nullptr, relay);
    assert(nice_agent_set_remote_candidates(peer.agent, peer.stream_id, 1, list) == 1);
    g_slist_free_full(list, reinterpret_cast<GDestroyNotify>(nice_candidate_free));

    // TURN server and RELAYED peer IPs must always be rejected.
    NiceAddress turn_ip = MakeAddress("198.51.100.10", 0);
    NiceAddress relay_ip = MakeAddress("198.51.100.20", 0);
    assert(!nice_agent_punch_allow_peer_ip(peer.agent, peer.stream_id, 1, &turn_ip));
    assert(!nice_agent_punch_allow_peer_ip(peer.agent, peer.stream_id, 1, &relay_ip));

    // Exactly 16 distinct peer egress IPs must be accepted (enterprise ECMP pool).
    for (int i = 1; i <= 16; ++i) {
      std::string ip = "203.0.113." + std::to_string(i);
      NiceAddress addr = MakeAddress(ip.c_str(), 0);
      assert(nice_agent_punch_allow_peer_ip(peer.agent, peer.stream_id, 1, &addr));
    }

    // Re-adding existing whitelisted IPs must be idempotent.
    NiceAddress first_ip = MakeAddress("203.0.113.1", 5555);
    NiceAddress sixteenth_ip = MakeAddress("203.0.113.16", 6666);
    assert(nice_agent_punch_allow_peer_ip(peer.agent, peer.stream_id, 1, &first_ip));
    assert(nice_agent_punch_allow_peer_ip(peer.agent, peer.stream_id, 1, &sixteenth_ip));

    // 17th distinct IP must be rejected at the 16-IP capacity ceiling.
    NiceAddress seventeenth_ip = MakeAddress("203.0.113.17", 0);
    assert(!nice_agent_punch_allow_peer_ip(peer.agent, peer.stream_id, 1, &seventeenth_ip));

    // Promote a punch endpoint toward the 16th whitelisted IP; reject the 17th.
    gint64 deadline = g_get_monotonic_time() + 10 * G_USEC_PER_SEC;
    assert(nice_agent_punch_set_standalone(peer.agent, peer.stream_id, 1, TRUE, deadline));
    GSList* locals = nice_agent_get_local_candidates(peer.agent, peer.stream_id, 1);
    assert(locals != nullptr);
    NiceAddress base = static_cast<NiceCandidate*>(locals->data)->addr;
    g_slist_free_full(locals, reinterpret_cast<GDestroyNotify>(nice_candidate_free));

    NiceAddress bound{};
    nice_address_init(&bound);
    guint64 h = nice_agent_punch_open_v1(peer.agent, peer.stream_id, 1, 1, &base, TRUE, &bound);
    assert(h != 0);

    NiceAddress peer17 = MakeAddress("203.0.113.17", 45017);
    NiceAddress peer16 = MakeAddress("203.0.113.16", 45016);
    assert(!nice_agent_punch_promote_peer(peer.agent, peer.stream_id, 1, 1, h, &peer17, TRUE));
    assert(nice_agent_punch_promote_peer(peer.agent, peer.stream_id, 1, 1, h, &peer16, TRUE));
    nice_agent_punch_stop(peer.agent, peer.stream_id, 1, 1, TRUE);
  });

  std::cout << "[PASS] TestEcmp16IpWhitelist (16 accepted, 17th rejected, promote #16 OK)"
            << std::endl;
}

// Minimal two-port loopback UDP relay forwarder (no external daemon needed).
// Endpoint A sends to port_a() -> forwarded out of port_b() to peer B, and vice versa.
class LoopbackUdpRelay {
 public:
  LoopbackUdpRelay(uint16_t peer_a_port, uint16_t peer_b_port)
      : peer_a_port_(peer_a_port), peer_b_port_(peer_b_port) {
    fd_a_ = BindLoopback(port_a_);
    fd_b_ = BindLoopback(port_b_);
    running_.store(true);
    worker_ = std::thread([this]() { Run(); });
  }

  ~LoopbackUdpRelay() {
    running_.store(false);
    if (worker_.joinable()) worker_.join();
#ifdef _WIN32
    ::closesocket(fd_a_);
    ::closesocket(fd_b_);
#else
    ::close(fd_a_);
    ::close(fd_b_);
#endif
  }

  uint16_t port_for_a() const { return port_a_; }
  uint16_t port_for_b() const { return port_b_; }

  void SetDropAtoB(bool drop) { drop_a_to_b_.store(drop, std::memory_order_release); }

  void SetCaptureAtoB(bool enable) {
    capture_a_to_b_.store(enable, std::memory_order_release);
  }

  void ClearCapturedAtoB() {
    std::lock_guard<std::mutex> lk(cap_mu_);
    captured_a_to_b_.clear();
  }

  std::vector<std::vector<uint8_t>> SnapshotCapturedAtoB() {
    std::lock_guard<std::mutex> lk(cap_mu_);
    return captured_a_to_b_;
  }

  void ReplayToB(const std::vector<uint8_t>& pkt) {
    if (pkt.empty()) return;
    sockaddr_in dst_b{};
    dst_b.sin_family = AF_INET;
    dst_b.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    dst_b.sin_port = htons(peer_b_port_);
    (void)::sendto(fd_b_, reinterpret_cast<const char*>(pkt.data()),
                   static_cast<int>(pkt.size()), 0,
                   reinterpret_cast<const sockaddr*>(&dst_b), sizeof(dst_b));
  }

 private:
#ifdef _WIN32
  using Sock = SOCKET;
#else
  using Sock = int;
#endif

  static Sock BindLoopback(uint16_t& out_port) {
    Sock s = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
#ifdef _WIN32
    assert(s != INVALID_SOCKET);
#else
    assert(s >= 0);
#endif
    sockaddr_in sa{};
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    sa.sin_port = 0;
    assert(::bind(s, reinterpret_cast<const sockaddr*>(&sa), sizeof(sa)) == 0);
    socklen_t len = sizeof(sa);
    assert(::getsockname(s, reinterpret_cast<sockaddr*>(&sa), &len) == 0);
    out_port = ntohs(sa.sin_port);
    return s;
  }

  void Run() {
    sockaddr_in dst_a{};
    dst_a.sin_family = AF_INET;
    dst_a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    dst_a.sin_port = htons(peer_a_port_);

    sockaddr_in dst_b{};
    dst_b.sin_family = AF_INET;
    dst_b.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    dst_b.sin_port = htons(peer_b_port_);

    char buf[2048];
    while (running_.load()) {
      fd_set rfds;
      FD_ZERO(&rfds);
      FD_SET(fd_a_, &rfds);
      FD_SET(fd_b_, &rfds);
      timeval tv{};
      tv.tv_usec = 20000;
#ifdef _WIN32
      int nfds = 0;
#else
      int nfds = (fd_a_ > fd_b_ ? fd_a_ : fd_b_) + 1;
#endif
      int rc = ::select(nfds, &rfds, nullptr, nullptr, &tv);
      if (rc <= 0) continue;
      if (FD_ISSET(fd_a_, &rfds)) {
        sockaddr_in from{};
        socklen_t flen = sizeof(from);
        auto n = ::recvfrom(fd_a_, buf, sizeof(buf), 0,
                            reinterpret_cast<sockaddr*>(&from), &flen);
        if (n > 0) {
          if (capture_a_to_b_.load(std::memory_order_acquire)) {
            std::lock_guard<std::mutex> lk(cap_mu_);
            if (captured_a_to_b_.size() < 64) {
              captured_a_to_b_.emplace_back(
                  reinterpret_cast<const uint8_t*>(buf),
                  reinterpret_cast<const uint8_t*>(buf) + n);
            }
          }
          if (!drop_a_to_b_.load(std::memory_order_acquire)) {
            (void)::sendto(fd_b_, buf, static_cast<size_t>(n), 0,
                           reinterpret_cast<const sockaddr*>(&dst_b),
                           sizeof(dst_b));
          }
        }
      }
      if (FD_ISSET(fd_b_, &rfds)) {
        sockaddr_in from{};
        socklen_t flen = sizeof(from);
        auto n = ::recvfrom(fd_b_, buf, sizeof(buf), 0,
                            reinterpret_cast<sockaddr*>(&from), &flen);
        if (n > 0) {
          (void)::sendto(fd_a_, buf, static_cast<size_t>(n), 0,
                         reinterpret_cast<const sockaddr*>(&dst_a), sizeof(dst_a));
        }
      }
    }
  }

  uint16_t peer_a_port_ = 0;
  uint16_t peer_b_port_ = 0;
  uint16_t port_a_ = 0;
  uint16_t port_b_ = 0;
  Sock fd_a_{};
  Sock fd_b_{};
  std::atomic<bool> running_{false};
  std::atomic<bool> drop_a_to_b_{false};
  std::atomic<bool> capture_a_to_b_{false};
  std::mutex cap_mu_;
  std::vector<std::vector<uint8_t>> captured_a_to_b_;
  std::thread worker_;
};

void TestFastBoundedRelayNominationAndUpgrade() {
  MainContextPeer offer(true, 15000);
  MainContextPeer answer(false, 15000);

  NiceAddress lo = MakeAddress("127.0.0.1", 0);
  offer.Invoke([&]() {
    assert(nice_agent_add_local_address(offer.agent, &lo));
    assert(nice_agent_gather_candidates(offer.agent, offer.stream_id));
  });
  answer.Invoke([&]() {
    assert(nice_agent_add_local_address(answer.agent, &lo));
    assert(nice_agent_gather_candidates(answer.agent, answer.stream_id));
  });
  assert(offer.WaitGatheringDone(5000));
  assert(answer.WaitGatheringDone(5000));

  std::string offer_ufrag, offer_pwd, answer_ufrag, answer_pwd;
  NiceCandidate* offer_host = nullptr;
  NiceCandidate* answer_host = nullptr;
  offer.Invoke([&]() {
    gchar *u = nullptr, *p = nullptr;
    assert(nice_agent_get_local_credentials(offer.agent, offer.stream_id, &u, &p));
    offer_ufrag = u; offer_pwd = p; g_free(u); g_free(p);
    GSList* locals = nice_agent_get_local_candidates(offer.agent, offer.stream_id, 1);
    assert(locals != nullptr);
    offer_host = nice_candidate_copy(static_cast<NiceCandidate*>(locals->data));
    g_slist_free_full(locals, reinterpret_cast<GDestroyNotify>(nice_candidate_free));
  });
  answer.Invoke([&]() {
    gchar *u = nullptr, *p = nullptr;
    assert(nice_agent_get_local_credentials(answer.agent, answer.stream_id, &u, &p));
    answer_ufrag = u; answer_pwd = p; g_free(u); g_free(p);
    GSList* locals = nice_agent_get_local_candidates(answer.agent, answer.stream_id, 1);
    assert(locals != nullptr);
    answer_host = nice_candidate_copy(static_cast<NiceCandidate*>(locals->data));
    g_slist_free_full(locals, reinterpret_cast<GDestroyNotify>(nice_candidate_free));
  });

  LoopbackUdpRelay relay(static_cast<uint16_t>(nice_address_get_port(&offer_host->addr)),
                         static_cast<uint16_t>(nice_address_get_port(&answer_host->addr)));
  const NiceAddress relay_for_offer = MakeAddress("127.0.0.1", relay.port_for_a());
  const NiceAddress relay_for_answer = MakeAddress("127.0.0.1", relay.port_for_b());
  const uint16_t dead_port = ReserveUnusedUdpLoopbackPort();
  const auto t0 = std::chrono::steady_clock::now();

  // Phase 1: Offer gets 1 unreachable direct HOST (keeps direct_possible=TRUE for 5-10s!)
  //          + 1 reachable RELAYED candidate (via LoopbackUdpRelay -> exact p_valid == 1!).
  offer.Invoke([&]() {
    assert(nice_agent_set_remote_credentials(offer.agent, offer.stream_id,
                                             answer_ufrag.c_str(), answer_pwd.c_str()));
    NiceCandidate* dead_direct = nice_candidate_new(NICE_CANDIDATE_TYPE_HOST);
    dead_direct->stream_id = offer.stream_id;
    dead_direct->component_id = 1;
    dead_direct->transport = NICE_CANDIDATE_TRANSPORT_UDP;
    dead_direct->addr = dead_direct->base_addr = MakeAddress("127.0.0.1", dead_port);
    dead_direct->priority = 2130706431u;
    g_strlcpy(dead_direct->foundation, "dead-dir", NICE_CANDIDATE_MAX_FOUNDATION);
    dead_direct->username = g_strdup(answer_ufrag.c_str());
    dead_direct->password = g_strdup(answer_pwd.c_str());

    NiceCandidate* rel = nice_candidate_new(NICE_CANDIDATE_TYPE_RELAYED);
    rel->stream_id = offer.stream_id;
    rel->component_id = 1;
    rel->transport = NICE_CANDIDATE_TRANSPORT_UDP;
    rel->addr = rel->base_addr = relay_for_offer;
    rel->priority = 16777215u;
    g_strlcpy(rel->foundation, "rel-fast", NICE_CANDIDATE_MAX_FOUNDATION);
    rel->username = g_strdup(answer_ufrag.c_str());
    rel->password = g_strdup(answer_pwd.c_str());

    GSList* list = g_slist_append(g_slist_append(nullptr, dead_direct), rel);
    assert(nice_agent_set_remote_candidates(offer.agent, offer.stream_id, 1, list) == 2);
    g_slist_free_full(list, reinterpret_cast<GDestroyNotify>(nice_candidate_free));
  });
  answer.Invoke([&]() {
    assert(nice_agent_set_remote_credentials(answer.agent, answer.stream_id,
                                             offer_ufrag.c_str(), offer_pwd.c_str()));
    NiceCandidate* rel = nice_candidate_new(NICE_CANDIDATE_TYPE_RELAYED);
    rel->stream_id = answer.stream_id;
    rel->component_id = 1;
    rel->transport = NICE_CANDIDATE_TRANSPORT_UDP;
    rel->addr = rel->base_addr = relay_for_answer;
    rel->priority = 16777215u;
    g_strlcpy(rel->foundation, "rel-offer", NICE_CANDIDATE_MAX_FOUNDATION);
    rel->username = g_strdup(offer_ufrag.c_str());
    rel->password = g_strdup(offer_pwd.c_str());
    GSList* list = g_slist_append(nullptr, rel);
    assert(nice_agent_set_remote_candidates(answer.agent, answer.stream_id, 1, list) == 1);
    g_slist_free_full(list, reinterpret_cast<GDestroyNotify>(nice_candidate_free));
  });

  // Must nominate relay within bounded ~1500ms direct grace window (well under 3.0s),
  // NOT wait 5-10s for unreachable direct check to time out!
  assert(offer.WaitReady(3200));
  assert(answer.WaitReady(3200));
  const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::steady_clock::now() - t0).count();
  assert(elapsed_ms >= 1300 && elapsed_ms <= 3000);

  offer.Invoke([&]() {
    NiceCandidate *sel_l = nullptr, *sel_r = nullptr;
    assert(nice_agent_get_selected_pair(offer.agent, offer.stream_id, 1, &sel_l, &sel_r));
    assert(sel_l && sel_r);
    assert(sel_r->type == NICE_CANDIDATE_TYPE_RELAYED);
    assert(nice_address_equal(&sel_r->addr, &relay_for_offer));
  });
  SendAndVerifyBidirectional(offer, answer, "FAST_RELAY_INITIAL");

  // Phase 2 (CRITICAL INVARIANT): Introduce the real direct P2P HOST pair.
  // Background direct checks & relay_upgrade MUST seamlessly upgrade Relay -> Direct P2P!
  offer.Invoke([&]() {
    NiceCandidate* direct = nice_candidate_copy(answer_host);
    direct->username = g_strdup(answer_ufrag.c_str());
    direct->password = g_strdup(answer_pwd.c_str());
    GSList* list = g_slist_append(nullptr, direct);
    assert(nice_agent_set_remote_candidates(offer.agent, offer.stream_id, 1, list) == 1);
    g_slist_free_full(list, reinterpret_cast<GDestroyNotify>(nice_candidate_free));
  });
  answer.Invoke([&]() {
    NiceCandidate* direct = nice_candidate_copy(offer_host);
    direct->username = g_strdup(offer_ufrag.c_str());
    direct->password = g_strdup(offer_pwd.c_str());
    GSList* list = g_slist_append(nullptr, direct);
    assert(nice_agent_set_remote_candidates(answer.agent, answer.stream_id, 1, list) == 1);
    g_slist_free_full(list, reinterpret_cast<GDestroyNotify>(nice_candidate_free));
  });

  assert(offer.WaitSelectedPair(offer_host->addr, answer_host->addr, 5000));
  assert(answer.WaitSelectedPair(answer_host->addr, offer_host->addr, 5000));
  SendAndVerifyBidirectional(offer, answer, "SEAMLESS_DIRECT_UPGRADE");

  {
    std::lock_guard<std::mutex> lk(offer.mu);
    assert(!offer.ever_failed);
  }
  {
    std::lock_guard<std::mutex> lk(answer.mu);
    assert(!answer.ever_failed);
  }
  nice_candidate_free(offer_host);
  nice_candidate_free(answer_host);

  std::cout << "[PASS] TestFastBoundedRelayNominationAndUpgrade (grace=" << elapsed_ms
            << "ms, relay -> direct P2P upgrade OK)" << std::endl;
}

void TestMultiRelayFailoverEndToEnd() {
  MainContextPeer offer(true, 15000);
  MainContextPeer answer(false, 15000);

  // Opt in both peers to multi-relay failover before nomination.
  offer.Invoke([&]() {
    nice_agent_set_relay_retry(offer.agent, offer.stream_id, 1, TRUE);
    NiceAddress lo = MakeAddress("127.0.0.1", 0);
    assert(nice_agent_add_local_address(offer.agent, &lo));
    assert(nice_agent_gather_candidates(offer.agent, offer.stream_id));
  });
  answer.Invoke([&]() {
    nice_agent_set_relay_retry(answer.agent, answer.stream_id, 1, TRUE);
    NiceAddress lo = MakeAddress("127.0.0.1", 0);
    assert(nice_agent_add_local_address(answer.agent, &lo));
    assert(nice_agent_gather_candidates(answer.agent, answer.stream_id));
  });
  assert(offer.WaitGatheringDone(5000));
  assert(answer.WaitGatheringDone(5000));

  std::string offer_ufrag, offer_pwd, answer_ufrag, answer_pwd;
  NiceAddress offer_addr{}, answer_addr{};
  offer.Invoke([&]() {
    gchar *u = nullptr, *p = nullptr;
    assert(nice_agent_get_local_credentials(offer.agent, offer.stream_id, &u, &p));
    offer_ufrag = u; offer_pwd = p; g_free(u); g_free(p);
    GSList* l = nice_agent_get_local_candidates(offer.agent, offer.stream_id, 1);
    assert(l != nullptr);
    offer_addr = static_cast<NiceCandidate*>(l->data)->addr;
    g_slist_free_full(l, reinterpret_cast<GDestroyNotify>(nice_candidate_free));
  });
  answer.Invoke([&]() {
    gchar *u = nullptr, *p = nullptr;
    assert(nice_agent_get_local_credentials(answer.agent, answer.stream_id, &u, &p));
    answer_ufrag = u; answer_pwd = p; g_free(u); g_free(p);
    GSList* l = nice_agent_get_local_candidates(answer.agent, answer.stream_id, 1);
    assert(l != nullptr);
    answer_addr = static_cast<NiceCandidate*>(l->data)->addr;
    g_slist_free_full(l, reinterpret_cast<GDestroyNotify>(nice_candidate_free));
  });

  // 3 completely independent relay legs (modeling UDP / TCP / TLS TURN relays).
  const uint16_t oa_port = static_cast<uint16_t>(nice_address_get_port(&offer_addr));
  const uint16_t aa_port = static_cast<uint16_t>(nice_address_get_port(&answer_addr));
  LoopbackUdpRelay r1(oa_port, aa_port);
  LoopbackUdpRelay r2(oa_port, aa_port);
  LoopbackUdpRelay r3(oa_port, aa_port);
  const NiceAddress offer_relays[3] = {
      MakeAddress("127.0.0.1", r1.port_for_a()),
      MakeAddress("127.0.0.1", r2.port_for_a()),
      MakeAddress("127.0.0.1", r3.port_for_a()),
  };
  const NiceAddress answer_relays[3] = {
      MakeAddress("127.0.0.1", r1.port_for_b()),
      MakeAddress("127.0.0.1", r2.port_for_b()),
      MakeAddress("127.0.0.1", r3.port_for_b()),
  };

  offer.Invoke([&]() {
    assert(nice_agent_set_remote_credentials(offer.agent, offer.stream_id,
                                             answer_ufrag.c_str(), answer_pwd.c_str()));
    GSList* list = nullptr;
    for (size_t idx = 0; idx < 3; ++idx) {
      NiceCandidate* rel = nice_candidate_new(NICE_CANDIDATE_TYPE_RELAYED);
      rel->stream_id = offer.stream_id;
      rel->component_id = 1;
      rel->transport = NICE_CANDIDATE_TRANSPORT_UDP;
      rel->addr = rel->base_addr = offer_relays[idx];
      rel->priority = static_cast<guint32>(30000 - idx * 5000);
      g_snprintf(rel->foundation, NICE_CANDIDATE_MAX_FOUNDATION, "rel-o-%zu", idx);
      rel->username = g_strdup(answer_ufrag.c_str());
      rel->password = g_strdup(answer_pwd.c_str());
      list = g_slist_append(list, rel);
    }
    assert(nice_agent_set_remote_candidates(offer.agent, offer.stream_id, 1, list) == 3);
    g_slist_free_full(list, reinterpret_cast<GDestroyNotify>(nice_candidate_free));
  });
  answer.Invoke([&]() {
    assert(nice_agent_set_remote_credentials(answer.agent, answer.stream_id,
                                             offer_ufrag.c_str(), offer_pwd.c_str()));
    GSList* list = nullptr;
    for (size_t idx = 0; idx < 3; ++idx) {
      NiceCandidate* rel = nice_candidate_new(NICE_CANDIDATE_TYPE_RELAYED);
      rel->stream_id = answer.stream_id;
      rel->component_id = 1;
      rel->transport = NICE_CANDIDATE_TRANSPORT_UDP;
      rel->addr = rel->base_addr = answer_relays[idx];
      rel->priority = static_cast<guint32>(30000 - idx * 5000);
      g_snprintf(rel->foundation, NICE_CANDIDATE_MAX_FOUNDATION, "rel-a-%zu", idx);
      rel->username = g_strdup(offer_ufrag.c_str());
      rel->password = g_strdup(offer_pwd.c_str());
      list = g_slist_append(list, rel);
    }
    assert(nice_agent_set_remote_candidates(answer.agent, answer.stream_id, 1, list) == 3);
    g_slist_free_full(list, reinterpret_cast<GDestroyNotify>(nice_candidate_free));
  });

  assert(offer.WaitReady(5000));
  assert(answer.WaitReady(5000));
  // Let background checks on all 3 distinct relays complete validation.
  std::this_thread::sleep_for(std::chrono::milliseconds(300));

  NiceAddress hop1{};
  offer.Invoke([&]() {
    NiceCandidate *sl = nullptr, *sr = nullptr;
    assert(nice_agent_get_selected_pair(offer.agent, offer.stream_id, 1, &sl, &sr));
    assert(sl && sr);
    hop1 = sr->addr;
  });
  SendAndVerifyBidirectional(offer, answer, "RELAY_HOP1");

  // Retry #1: must switch both peers from hop1 -> hop2.
  size_t offer_sel_before = 0;
  size_t answer_sel_before = 0;
  {
    std::lock_guard<std::mutex> lk(offer.mu);
    offer_sel_before = offer.selected_pair_count;
  }
  {
    std::lock_guard<std::mutex> lk(answer.mu);
    answer_sel_before = answer.selected_pair_count;
  }
  offer.Invoke([&]() {
    assert(nice_agent_retry_relay(offer.agent, offer.stream_id, 1));
  });
  {
    std::unique_lock<std::mutex> lk(offer.mu);
    assert(offer.cv.wait_for(lk, std::chrono::milliseconds(5000),
                             [&]() { return offer.selected_pair_count > offer_sel_before; }));
  }
  {
    std::unique_lock<std::mutex> lk(answer.mu);
    assert(answer.cv.wait_for(lk, std::chrono::milliseconds(5000),
                              [&]() { return answer.selected_pair_count > answer_sel_before; }));
  }
  NiceAddress hop2{};
  offer.Invoke([&]() {
    NiceCandidate *sl = nullptr, *sr = nullptr;
    assert(nice_agent_get_selected_pair(offer.agent, offer.stream_id, 1, &sl, &sr));
    assert(sl && sr);
    hop2 = sr->addr;
  });
  assert(!nice_address_equal(&hop2, &hop1));
  SendAndVerifyBidirectional(offer, answer, "RELAY_HOP2");

  // Retry #2: must cycle to hop3 (proving multi-relay > 1 retry works!).
  {
    std::lock_guard<std::mutex> lk(offer.mu);
    offer_sel_before = offer.selected_pair_count;
  }
  {
    std::lock_guard<std::mutex> lk(answer.mu);
    answer_sel_before = answer.selected_pair_count;
  }
  offer.Invoke([&]() {
    assert(nice_agent_retry_relay(offer.agent, offer.stream_id, 1));
  });
  {
    std::unique_lock<std::mutex> lk(offer.mu);
    assert(offer.cv.wait_for(lk, std::chrono::milliseconds(5000),
                             [&]() { return offer.selected_pair_count > offer_sel_before; }));
  }
  {
    std::unique_lock<std::mutex> lk(answer.mu);
    assert(answer.cv.wait_for(lk, std::chrono::milliseconds(5000),
                              [&]() { return answer.selected_pair_count > answer_sel_before; }));
  }
  NiceAddress hop3{};
  offer.Invoke([&]() {
    NiceCandidate *sl = nullptr, *sr = nullptr;
    assert(nice_agent_get_selected_pair(offer.agent, offer.stream_id, 1, &sl, &sr));
    assert(sl && sr);
    hop3 = sr->addr;
  });
  assert(!nice_address_equal(&hop3, &hop1));
  assert(!nice_address_equal(&hop3, &hop2));
  SendAndVerifyBidirectional(offer, answer, "RELAY_HOP3");

  // Retry #3: all 3 distinct relays exhausted -> must return FALSE (never loops back).
  offer.Invoke([&]() {
    assert(!nice_agent_retry_relay(offer.agent, offer.stream_id, 1));
  });
  SendAndVerifyBidirectional(offer, answer, "RELAY_HOP3_STABLE");

  {
    std::lock_guard<std::mutex> lk(offer.mu);
    assert(!offer.ever_failed);
  }
  {
    std::lock_guard<std::mutex> lk(answer.mu);
    assert(!answer.ever_failed);
  }
  std::cout << "[PASS] TestMultiRelayFailoverEndToEnd (hop1 -> hop2 -> hop3 -> bounded exhaustion)"
            << std::endl;
}

void TestResetDirectRecheck() {
#ifndef NICE_AGENT_HAS_RESET_DIRECT_RECHECK
#error "NICE_AGENT_HAS_RESET_DIRECT_RECHECK must be defined"
#endif
  static_assert(NICE_AGENT_HAS_RESET_DIRECT_RECHECK == 1,
                "NICE_AGENT_HAS_RESET_DIRECT_RECHECK must equal 1");

  // Short 250ms relay-upgrade window so direct_recheck becomes active quickly.
  MainContextPeer offer(true, 250);
  MainContextPeer answer(false, 250);

  NiceAddress lo = MakeAddress("127.0.0.1", 0);
  offer.Invoke([&]() {
    assert(nice_agent_add_local_address(offer.agent, &lo));
    assert(nice_agent_gather_candidates(offer.agent, offer.stream_id));
  });
  answer.Invoke([&]() {
    assert(nice_agent_add_local_address(answer.agent, &lo));
    assert(nice_agent_gather_candidates(answer.agent, answer.stream_id));
  });
  assert(offer.WaitGatheringDone(5000));
  assert(answer.WaitGatheringDone(5000));

  std::string ou, op, au, ap;
  NiceAddress oaddr{}, aaddr{};
  offer.Invoke([&]() {
    gchar *u = nullptr, *p = nullptr;
    assert(nice_agent_get_local_credentials(offer.agent, offer.stream_id, &u, &p));
    ou = u; op = p; g_free(u); g_free(p);
    GSList* l = nice_agent_get_local_candidates(offer.agent, offer.stream_id, 1);
    oaddr = static_cast<NiceCandidate*>(l->data)->addr;
    g_slist_free_full(l, reinterpret_cast<GDestroyNotify>(nice_candidate_free));
  });
  answer.Invoke([&]() {
    gchar *u = nullptr, *p = nullptr;
    assert(nice_agent_get_local_credentials(answer.agent, answer.stream_id, &u, &p));
    au = u; ap = p; g_free(u); g_free(p);
    GSList* l = nice_agent_get_local_candidates(answer.agent, answer.stream_id, 1);
    aaddr = static_cast<NiceCandidate*>(l->data)->addr;
    g_slist_free_full(l, reinterpret_cast<GDestroyNotify>(nice_candidate_free));
  });

  const uint16_t dead_port = ReserveUnusedUdpLoopbackPort();
  offer.Invoke([&]() {
    assert(nice_agent_set_remote_credentials(offer.agent, offer.stream_id, au.c_str(), ap.c_str()));
    NiceCandidate* dead = nice_candidate_new(NICE_CANDIDATE_TYPE_HOST);
    dead->stream_id = offer.stream_id; dead->component_id = 1;
    dead->transport = NICE_CANDIDATE_TRANSPORT_UDP;
    dead->addr = dead->base_addr = MakeAddress("127.0.0.1", dead_port);
    dead->priority = 2130706431u;
    g_strlcpy(dead->foundation, "dead-rechk", NICE_CANDIDATE_MAX_FOUNDATION);
    dead->username = g_strdup(au.c_str()); dead->password = g_strdup(ap.c_str());

    NiceCandidate* rel = nice_candidate_new(NICE_CANDIDATE_TYPE_RELAYED);
    rel->stream_id = offer.stream_id; rel->component_id = 1;
    rel->transport = NICE_CANDIDATE_TRANSPORT_UDP;
    rel->addr = rel->base_addr = aaddr;
    rel->priority = 16777215u;
    g_strlcpy(rel->foundation, "rel-rechk", NICE_CANDIDATE_MAX_FOUNDATION);
    rel->username = g_strdup(au.c_str()); rel->password = g_strdup(ap.c_str());

    GSList* list = g_slist_append(g_slist_append(nullptr, dead), rel);
    assert(nice_agent_set_remote_candidates(offer.agent, offer.stream_id, 1, list) == 2);
    g_slist_free_full(list, reinterpret_cast<GDestroyNotify>(nice_candidate_free));
  });
  answer.Invoke([&]() {
    assert(nice_agent_set_remote_credentials(answer.agent, answer.stream_id, ou.c_str(), op.c_str()));
    NiceCandidate* rel = nice_candidate_new(NICE_CANDIDATE_TYPE_RELAYED);
    rel->stream_id = answer.stream_id; rel->component_id = 1;
    rel->transport = NICE_CANDIDATE_TRANSPORT_UDP;
    rel->addr = rel->base_addr = oaddr;
    rel->priority = 16777215u;
    g_strlcpy(rel->foundation, "rel-o-rechk", NICE_CANDIDATE_MAX_FOUNDATION);
    rel->username = g_strdup(ou.c_str()); rel->password = g_strdup(op.c_str());
    GSList* list = g_slist_append(nullptr, rel);
    assert(nice_agent_set_remote_candidates(answer.agent, answer.stream_id, 1, list) == 1);
    g_slist_free_full(list, reinterpret_cast<GDestroyNotify>(nice_candidate_free));
  });

  assert(offer.WaitReady(3500));
  assert(answer.WaitReady(3500));

  // Wait for initial 250ms relay_upgrade_deadline to expire and for the dead direct
  // pair to settle into FAILED so direct_recheck can schedule it.
  // First call nice_agent_reset_direct_recheck with an invalid stream ID (safe no-op).
  nice_agent_reset_direct_recheck(offer.agent, 9999);

  // Wait until the initial dead direct pair finishes failing or recheck admits it.
  bool first_recheck_ok = false;
  for (int attempt = 0; attempt < 40 && !first_recheck_ok; ++attempt) {
    std::this_thread::sleep_for(std::chrono::milliseconds(250));
    offer.Invoke([&]() {
      if (nice_agent_recheck_direct(offer.agent, offer.stream_id, 1, FALSE) >= 1)
        first_recheck_ok = true;
    });
  }
  assert(first_recheck_ok);

  // Immediate back-to-back recheck must be blocked by active window/cooldown.
  offer.Invoke([&]() {
    assert(nice_agent_recheck_direct(offer.agent, offer.stream_id, 1, FALSE) == 0);
  });

  // Reset + recheck 3 more times (4 total attempts > old lifetime cap of 2!).
  for (int cycle = 0; cycle < 3; ++cycle) {
    nice_agent_reset_direct_recheck(offer.agent, offer.stream_id);
    guint scheduled = 0;
    offer.Invoke([&]() {
      scheduled = nice_agent_recheck_direct(offer.agent, offer.stream_id, 1, FALSE);
    });
    assert(scheduled >= 1);
  }

  std::cout << "[PASS] TestResetDirectRecheck (4 reset+recheck cycles > prior 2-attempt cap)"
            << std::endl;
}

void TestStandalonePromoteReplacesDirectAndRemoteRelayFallback() {
  MainContextPeer offer(true, 15000);
  MainContextPeer answer(false, 15000);

  // Answer gathers two local UDP HOST sockets: [0] initial direct, [1] post-rebind direct.
  NiceAddress lo = MakeAddress("127.0.0.1", 0);
  offer.Invoke([&]() {
    assert(nice_agent_add_local_address(offer.agent, &lo));
    assert(nice_agent_gather_candidates(offer.agent, offer.stream_id));
  });
  answer.Invoke([&]() {
    assert(nice_agent_add_local_address(answer.agent, &lo));
    assert(nice_agent_add_local_address(answer.agent, &lo));
    assert(nice_agent_gather_candidates(answer.agent, answer.stream_id));
  });
  assert(offer.WaitGatheringDone(5000));
  assert(answer.WaitGatheringDone(5000));

  std::string ou, op, au, ap;
  NiceCandidate* offer_host = nullptr;
  std::vector<NiceCandidate*> answer_hosts;
  offer.Invoke([&]() {
    gchar *u = nullptr, *p = nullptr;
    assert(nice_agent_get_local_credentials(offer.agent, offer.stream_id, &u, &p));
    ou = u; op = p; g_free(u); g_free(p);
    GSList* l = nice_agent_get_local_candidates(offer.agent, offer.stream_id, 1);
    offer_host = nice_candidate_copy(static_cast<NiceCandidate*>(l->data));
    g_slist_free_full(l, reinterpret_cast<GDestroyNotify>(nice_candidate_free));
  });
  answer.Invoke([&]() {
    gchar *u = nullptr, *p = nullptr;
    assert(nice_agent_get_local_credentials(answer.agent, answer.stream_id, &u, &p));
    au = u; ap = p; g_free(u); g_free(p);
    GSList* l = nice_agent_get_local_candidates(answer.agent, answer.stream_id, 1);
    for (GSList* i = l; i; i = i->next) {
      auto* c = static_cast<NiceCandidate*>(i->data);
      if (c->type == NICE_CANDIDATE_TYPE_HOST && c->transport == NICE_CANDIDATE_TRANSPORT_UDP)
        answer_hosts.push_back(nice_candidate_copy(c));
    }
    g_slist_free_full(l, reinterpret_cast<GDestroyNotify>(nice_candidate_free));
  });
  assert(answer_hosts.size() >= 2);

  // Set up an alive peer-side relay via LoopbackUdpRelay (offer has NO local TURN!).
  LoopbackUdpRelay peer_turn(
      static_cast<uint16_t>(nice_address_get_port(&offer_host->addr)),
      static_cast<uint16_t>(nice_address_get_port(&answer_hosts[0]->addr)));
  const NiceAddress peer_relay_for_offer = MakeAddress("127.0.0.1", peer_turn.port_for_a());
  const NiceAddress peer_relay_for_answer = MakeAddress("127.0.0.1", peer_turn.port_for_b());

  // Phase 1: Establish direct P2P on (offer_host <-> answer_hosts[0]) with peer relay present.
  offer.Invoke([&]() {
    assert(nice_agent_set_remote_credentials(offer.agent, offer.stream_id, au.c_str(), ap.c_str()));
    NiceCandidate* dir = nice_candidate_copy(answer_hosts[0]);
    dir->username = g_strdup(au.c_str()); dir->password = g_strdup(ap.c_str());
    NiceCandidate* rel = nice_candidate_new(NICE_CANDIDATE_TYPE_RELAYED);
    rel->stream_id = offer.stream_id; rel->component_id = 1;
    rel->transport = NICE_CANDIDATE_TRANSPORT_UDP;
    rel->addr = rel->base_addr = peer_relay_for_offer;
    rel->priority = 16777215u;
    g_strlcpy(rel->foundation, "peer-turn", NICE_CANDIDATE_MAX_FOUNDATION);
    rel->username = g_strdup(au.c_str()); rel->password = g_strdup(ap.c_str());
    GSList* list = g_slist_append(g_slist_append(nullptr, dir), rel);
    assert(nice_agent_set_remote_candidates(offer.agent, offer.stream_id, 1, list) == 2);
    g_slist_free_full(list, reinterpret_cast<GDestroyNotify>(nice_candidate_free));
  });
  answer.Invoke([&]() {
    assert(nice_agent_set_remote_credentials(answer.agent, answer.stream_id, ou.c_str(), op.c_str()));
    NiceCandidate* dir = nice_candidate_copy(offer_host);
    dir->username = g_strdup(ou.c_str()); dir->password = g_strdup(op.c_str());
    NiceCandidate* rel = nice_candidate_new(NICE_CANDIDATE_TYPE_RELAYED);
    rel->stream_id = answer.stream_id; rel->component_id = 1;
    rel->transport = NICE_CANDIDATE_TRANSPORT_UDP;
    rel->addr = rel->base_addr = peer_relay_for_answer;
    rel->priority = 16777215u;
    g_strlcpy(rel->foundation, "peer-turn-a", NICE_CANDIDATE_MAX_FOUNDATION);
    rel->username = g_strdup(ou.c_str()); rel->password = g_strdup(op.c_str());
    GSList* list = g_slist_append(g_slist_append(nullptr, dir), rel);
    assert(nice_agent_set_remote_candidates(answer.agent, answer.stream_id, 1, list) == 2);
    g_slist_free_full(list, reinterpret_cast<GDestroyNotify>(nice_candidate_free));
  });
  assert(offer.WaitReady(5000));
  assert(answer.WaitReady(5000));
  NiceAddress initial_answer_addr{};
  nice_address_init(&initial_answer_addr);
  offer.Invoke([&]() {
    NiceCandidate *sl = nullptr, *sr = nullptr;
    assert(nice_agent_get_selected_pair(offer.agent, offer.stream_id, 1, &sl, &sr));
    assert(sl && sr);
    assert(sl->type == NICE_CANDIDATE_TYPE_HOST && sr->type != NICE_CANDIDATE_TYPE_RELAYED);
    assert(nice_address_equal(&sl->addr, &offer_host->addr));
    initial_answer_addr = sr->addr;
  });
  const NiceAddress replacement_answer_addr =
      nice_address_equal(&initial_answer_addr, &answer_hosts[0]->addr)
          ? answer_hosts[1]->addr
          : answer_hosts[0]->addr;
  SendAndVerifyBidirectional(offer, answer, "BEFORE_CONTRACK_WIPE");

  // Phase 2 (Hook 1): Trigger PreferUdpRelay fallback with NO local TURN on offer.
  // Must activate (local=HOST, remote=RELAYED), switch BOTH offer AND answer
  // (even though controlled answer still has relay_fallback_mode == 0!), and
  // preserve answer's low relay priority so Phase 3 upgrades cleanly back to P2P!
  offer.Invoke([&]() {
    assert(nice_agent_set_relay_fallback(offer.agent, offer.stream_id, 1, 1));
  });
  assert(offer.WaitSelectedPair(peer_relay_for_answer, peer_relay_for_offer, 5000));
  {
    std::unique_lock<std::mutex> lk(answer.mu);
    assert(answer.cv.wait_for(lk, std::chrono::milliseconds(5000), [&]() {
      return nice_address_equal(&answer.selected_remote_addr, &peer_relay_for_answer);
    }));
  }
  offer.Invoke([&]() {
    NiceCandidate *sl = nullptr, *sr = nullptr;
    assert(nice_agent_get_selected_pair(offer.agent, offer.stream_id, 1, &sl, &sr));
    assert(sl && sr);
    assert(sr->type == NICE_CANDIDATE_TYPE_RELAYED);
    assert(nice_address_equal(&sl->base_addr, &offer_host->addr));
    assert(nice_address_equal(&sr->addr, &peer_relay_for_offer));
  });
  SendAndVerifyBidirectional(offer, answer, "REMOTE_RELAY_FALLBACK_ALIVE");

  // Phase 3 (Hook 2): Return to Auto (mode=0) so a direct pair is selected again,
  // then simulate mid-session standalone re-punch replacing the existing direct pair
  // with a brand-new extra punch socket -> replacement_answer_addr!
  offer.Invoke([&]() {
    assert(nice_agent_set_relay_fallback(offer.agent, offer.stream_id, 1, 0));
  });
  {
    std::unique_lock<std::mutex> lk(offer.mu);
    assert(offer.cv.wait_for(lk, std::chrono::milliseconds(5000), [&]() {
      return !nice_address_equal(&offer.selected_remote_addr, &peer_relay_for_offer);
    }));
  }
  NiceAddress direct_before_replace{};
  nice_address_init(&direct_before_replace);
  offer.Invoke([&]() {
    NiceCandidate *sl = nullptr, *sr = nullptr;
    assert(nice_agent_get_selected_pair(offer.agent, offer.stream_id, 1, &sl, &sr));
    assert(sl && sr);
    assert(sr->type != NICE_CANDIDATE_TYPE_RELAYED);
    direct_before_replace = sr->addr;
  });
  const NiceAddress target_answer_addr =
      nice_address_equal(&direct_before_replace, &answer_hosts[0]->addr)
          ? answer_hosts[1]->addr
          : answer_hosts[0]->addr;
  (void)replacement_answer_addr;

  NiceAddress promoted_local{};
  nice_address_init(&promoted_local);
  offer.Invoke([&]() {
    gint64 deadline = g_get_monotonic_time() + 10 * G_USEC_PER_SEC;
    assert(nice_agent_punch_set_standalone(offer.agent, offer.stream_id, 1, TRUE, deadline));
    guint64 h = nice_agent_punch_open_v1(offer.agent, offer.stream_id, 1, 7,
                                         &offer_host->addr, TRUE, &promoted_local);
    assert(h != 0);
    assert(nice_agent_punch_promote_peer(offer.agent, offer.stream_id, 1, 7, h,
                                         &target_answer_addr, TRUE));
  });
  assert(offer.WaitSelectedPair(promoted_local, target_answer_addr, 5000));
  assert(answer.WaitSelectedPair(target_answer_addr, promoted_local, 5000));
  SendAndVerifyBidirectional(offer, answer, "STANDALONE_DIRECT_REPLACED");

  offer.Invoke([&]() {
    nice_agent_punch_stop(offer.agent, offer.stream_id, 1, 7, TRUE);
  });
  nice_candidate_free(offer_host);
  for (auto* c : answer_hosts) nice_candidate_free(c);

  std::cout << "[PASS] TestStandalonePromoteReplacesDirectAndRemoteRelayFallback "
               "(remote-relay fallback + standalone direct-to-direct replacement OK)"
            << std::endl;
}

void TestRelayNominationCleanupAndControlledRenominationReset() {
  MainContextPeer offer(true, 15000);
  MainContextPeer answer(false, 15000);

  NiceAddress lo = MakeAddress("127.0.0.1", 0);
  offer.Invoke([&]() {
    assert(nice_agent_add_local_address(offer.agent, &lo));
    assert(nice_agent_gather_candidates(offer.agent, offer.stream_id));
  });
  answer.Invoke([&]() {
    assert(nice_agent_add_local_address(answer.agent, &lo));
    assert(nice_agent_gather_candidates(answer.agent, answer.stream_id));
  });
  assert(offer.WaitGatheringDone(5000));
  assert(answer.WaitGatheringDone(5000));

  std::string ou, op, au, ap;
  NiceCandidate* offer_host = nullptr;
  NiceCandidate* answer_host = nullptr;
  offer.Invoke([&]() {
    gchar *u = nullptr, *p = nullptr;
    assert(nice_agent_get_local_credentials(offer.agent, offer.stream_id, &u, &p));
    ou = u; op = p; g_free(u); g_free(p);
    GSList* l = nice_agent_get_local_candidates(offer.agent, offer.stream_id, 1);
    offer_host = nice_candidate_copy(static_cast<NiceCandidate*>(l->data));
    g_slist_free_full(l, reinterpret_cast<GDestroyNotify>(nice_candidate_free));
  });
  answer.Invoke([&]() {
    gchar *u = nullptr, *p = nullptr;
    assert(nice_agent_get_local_credentials(answer.agent, answer.stream_id, &u, &p));
    au = u; ap = p; g_free(u); g_free(p);
    GSList* l = nice_agent_get_local_candidates(answer.agent, answer.stream_id, 1);
    answer_host = nice_candidate_copy(static_cast<NiceCandidate*>(l->data));
    g_slist_free_full(l, reinterpret_cast<GDestroyNotify>(nice_candidate_free));
  });

  LoopbackUdpRelay peer_turn(
      static_cast<uint16_t>(nice_address_get_port(&offer_host->addr)),
      static_cast<uint16_t>(nice_address_get_port(&answer_host->addr)));
  const NiceAddress peer_relay_for_offer = MakeAddress("127.0.0.1", peer_turn.port_for_a());
  const NiceAddress peer_relay_for_answer = MakeAddress("127.0.0.1", peer_turn.port_for_b());

  offer.Invoke([&]() {
    assert(nice_agent_set_remote_credentials(offer.agent, offer.stream_id, au.c_str(), ap.c_str()));
    NiceCandidate* dir = nice_candidate_copy(answer_host);
    dir->username = g_strdup(au.c_str()); dir->password = g_strdup(ap.c_str());
    NiceCandidate* rel = nice_candidate_new(NICE_CANDIDATE_TYPE_RELAYED);
    rel->stream_id = offer.stream_id; rel->component_id = 1;
    rel->transport = NICE_CANDIDATE_TRANSPORT_UDP;
    rel->addr = rel->base_addr = peer_relay_for_offer;
    rel->priority = 16777215u;
    g_strlcpy(rel->foundation, "clean-turn-o", NICE_CANDIDATE_MAX_FOUNDATION);
    rel->username = g_strdup(au.c_str()); rel->password = g_strdup(ap.c_str());
    GSList* list = g_slist_append(g_slist_append(nullptr, dir), rel);
    assert(nice_agent_set_remote_candidates(offer.agent, offer.stream_id, 1, list) == 2);
    g_slist_free_full(list, reinterpret_cast<GDestroyNotify>(nice_candidate_free));
  });
  answer.Invoke([&]() {
    assert(nice_agent_set_remote_credentials(answer.agent, answer.stream_id, ou.c_str(), op.c_str()));
    NiceCandidate* dir = nice_candidate_copy(offer_host);
    dir->username = g_strdup(ou.c_str()); dir->password = g_strdup(op.c_str());
    NiceCandidate* rel = nice_candidate_new(NICE_CANDIDATE_TYPE_RELAYED);
    rel->stream_id = answer.stream_id; rel->component_id = 1;
    rel->transport = NICE_CANDIDATE_TRANSPORT_UDP;
    rel->addr = rel->base_addr = peer_relay_for_answer;
    rel->priority = 16777215u;
    g_strlcpy(rel->foundation, "clean-turn-a", NICE_CANDIDATE_MAX_FOUNDATION);
    rel->username = g_strdup(ou.c_str()); rel->password = g_strdup(op.c_str());
    GSList* list = g_slist_append(g_slist_append(nullptr, dir), rel);
    assert(nice_agent_set_remote_candidates(answer.agent, answer.stream_id, 1, list) == 2);
    g_slist_free_full(list, reinterpret_cast<GDestroyNotify>(nice_candidate_free));
  });

  assert(offer.WaitReady(5000));
  assert(answer.WaitReady(5000));
  auto assert_selected_direct = [](MainContextPeer& p) {
    p.Invoke([&]() {
      NiceCandidate *sl = nullptr, *sr = nullptr;
      assert(nice_agent_get_selected_pair(p.agent, p.stream_id, 1, &sl, &sr));
      assert(sl && sr);
      assert(sl->type != NICE_CANDIDATE_TYPE_RELAYED &&
             sr->type != NICE_CANDIDATE_TYPE_RELAYED);
    });
  };
  assert_selected_direct(offer);
  assert_selected_direct(answer);
  SendAndVerifyBidirectional(offer, answer, "BEFORE_CLEANUP_TEST");

  // Fix A: Start a relay fallback while the relay path is dropping packets
  // (leaving a pending/in-flight relay nomination), then cancel immediately
  // with mode=0 before re-enabling relay forwarding. Neither peer may be
  // pulled back to Relay by a leftover relay nomination!
  peer_turn.SetDropAtoB(true);
  offer.Invoke([&]() {
    assert(nice_agent_set_relay_fallback(offer.agent, offer.stream_id, 1, 1));
  });
  std::this_thread::sleep_for(std::chrono::milliseconds(120));
  offer.Invoke([&]() {
    assert(nice_agent_set_relay_fallback(offer.agent, offer.stream_id, 1, 0));
  });
  peer_turn.SetDropAtoB(false);
  std::this_thread::sleep_for(std::chrono::milliseconds(450));
#ifdef NICE_AGENT_HAS_RELAY_NOMINATION_CLEANUP
  assert_selected_direct(offer);
  assert_selected_direct(answer);
  SendAndVerifyBidirectional(offer, answer, "FIX_A_STAYS_DIRECT");
#else
  std::cout << "[INFO] Skipping Fix A/B strict assertions on legacy cached libnice"
            << std::endl;
#endif

  // Fix B: Switch cleanly to Relay (capturing Controlling's STUN Binding
  // Requests carrying USE-CANDIDATE + NOMINATION), upgrade back to direct P2P
  // on both peers, then replay the stale relay STUN USE-CANDIDATE/NOMINATION
  // packets toward Controlled. Controlled must NOT be dragged back to Relay!
  peer_turn.ClearCapturedAtoB();
  peer_turn.SetCaptureAtoB(true);
  offer.Invoke([&]() {
    assert(nice_agent_set_relay_fallback(offer.agent, offer.stream_id, 1, 1));
  });
  assert(offer.WaitSelectedPair(peer_relay_for_answer, peer_relay_for_offer, 5000));
  {
    std::unique_lock<std::mutex> lk(answer.mu);
    assert(answer.cv.wait_for(lk, std::chrono::milliseconds(5000), [&]() {
      return nice_address_equal(&answer.selected_remote_addr, &peer_relay_for_answer);
    }));
  }
  SendAndVerifyBidirectional(offer, answer, "FIX_B_ON_RELAY");
  peer_turn.SetCaptureAtoB(false);
  const auto captured = peer_turn.SnapshotCapturedAtoB();
  std::vector<std::vector<uint8_t>> stun_requests;
  for (const auto& pkt : captured) {
    // STUN Binding Request: type 0x0001 and RFC 5389 magic cookie 0x2112a442.
    if (pkt.size() >= 20 && pkt[0] == 0x00 && pkt[1] == 0x01 &&
        pkt[4] == 0x21 && pkt[5] == 0x12 && pkt[6] == 0xa4 && pkt[7] == 0x42) {
      stun_requests.push_back(pkt);
    }
  }
  assert(!stun_requests.empty());

  // Upgrade back to direct P2P on both peers.
  offer.Invoke([&]() {
    assert(nice_agent_set_relay_fallback(offer.agent, offer.stream_id, 1, 0));
  });
  {
    std::unique_lock<std::mutex> lk(offer.mu);
    assert(offer.cv.wait_for(lk, std::chrono::milliseconds(5000), [&]() {
      return !nice_address_equal(&offer.selected_remote_addr, &peer_relay_for_offer);
    }));
  }
  {
    std::unique_lock<std::mutex> lk(answer.mu);
    assert(answer.cv.wait_for(lk, std::chrono::milliseconds(5000), [&]() {
      return !nice_address_equal(&answer.selected_remote_addr, &peer_relay_for_answer);
    }));
  }
  assert_selected_direct(offer);
  assert_selected_direct(answer);
  SendAndVerifyBidirectional(offer, answer, "FIX_B_UPGRADED_DIRECT");

#ifdef NICE_AGENT_HAS_RELAY_NOMINATION_CLEANUP
  // Replay stale relay STUN Binding Requests (carrying USE-CANDIDATE / old
  // NOMINATION) directly to Controlled's relay peer port. Controlled's
  // cleared relay renomination_id + last_renomination_id guard must keep
  // Controlled firmly on direct P2P!
  for (const auto& pkt : stun_requests) {
    peer_turn.ReplayToB(pkt);
  }
  std::this_thread::sleep_for(std::chrono::milliseconds(350));
  assert_selected_direct(offer);
  assert_selected_direct(answer);
  SendAndVerifyBidirectional(offer, answer, "FIX_B_IMMUNE_TO_STALE_REPLAY");

  // Verify a brand-new higher-epoch relay fallback still works and upgrades
  // cleanly afterward (no permanent relay lockout).
  offer.Invoke([&]() {
    assert(nice_agent_set_relay_fallback(offer.agent, offer.stream_id, 1, 1));
  });
  assert(offer.WaitSelectedPair(peer_relay_for_answer, peer_relay_for_offer, 5000));
  {
    std::unique_lock<std::mutex> lk(answer.mu);
    assert(answer.cv.wait_for(lk, std::chrono::milliseconds(5000), [&]() {
      return nice_address_equal(&answer.selected_remote_addr, &peer_relay_for_answer);
    }));
  }
  SendAndVerifyBidirectional(offer, answer, "FIX_B_NEXT_EPOCH_RELAY");
  offer.Invoke([&]() {
    assert(nice_agent_set_relay_fallback(offer.agent, offer.stream_id, 1, 0));
  });
  {
    std::unique_lock<std::mutex> lk(offer.mu);
    assert(offer.cv.wait_for(lk, std::chrono::milliseconds(5000), [&]() {
      return !nice_address_equal(&offer.selected_remote_addr, &peer_relay_for_offer);
    }));
  }
  {
    std::unique_lock<std::mutex> lk(answer.mu);
    assert(answer.cv.wait_for(lk, std::chrono::milliseconds(5000), [&]() {
      return !nice_address_equal(&answer.selected_remote_addr, &peer_relay_for_answer);
    }));
  }
  assert_selected_direct(offer);
  assert_selected_direct(answer);
  SendAndVerifyBidirectional(offer, answer, "FIX_B_NEXT_EPOCH_DIRECT");
#endif

  nice_candidate_free(offer_host);
  nice_candidate_free(answer_host);
  std::cout << "[PASS] TestRelayNominationCleanupAndControlledRenominationReset "
               "(Fix A mode=0 cancel + Fix B stale USE-CANDIDATE/NOMINATION immunity OK)"
            << std::endl;
}

}  // namespace

int main() {
  TestPunchV2AbiVersion();
  TestAddPortmappedCandidate();
  TestPunchExtendDeadline();
  TestSelectBetterDirectPairEndToEnd();
  TestEcmp16IpWhitelist();
  TestFastBoundedRelayNominationAndUpgrade();
  TestMultiRelayFailoverEndToEnd();
  TestResetDirectRecheck();
  TestStandalonePromoteReplacesDirectAndRemoteRelayFallback();
  TestRelayNominationCleanupAndControlledRenominationReset();
  std::cout << "ALL LIBNICE RESILIENCE TESTS PASSED!" << std::endl;
  return 0;
}
