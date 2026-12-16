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

  explicit MainContextPeer(bool controlling) {
    nice_address_init(&selected_local_addr);
    nice_address_init(&selected_remote_addr);
    ctx = g_main_context_new();
    loop = g_main_loop_new(ctx, FALSE);
    thread = std::thread([this]() {
      g_main_context_push_thread_default(ctx);
      g_main_loop_run(loop);
      g_main_context_pop_thread_default(ctx);
    });
    Invoke([this, controlling]() {
      agent = static_cast<NiceAgent*>(g_object_new(
          NICE_TYPE_AGENT,
          "main-context", ctx,
          "compatibility", NICE_COMPATIBILITY_RFC5245,
          "controlling-mode", controlling ? TRUE : FALSE,
          "nomination-mode", NICE_NOMINATION_MODE_REGULAR,
          "relay-upgrade-timeout", 15000,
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

}  // namespace

int main() {
  TestPunchV2AbiVersion();
  TestAddPortmappedCandidate();
  TestPunchExtendDeadline();
  TestSelectBetterDirectPairEndToEnd();
  std::cout << "ALL LIBNICE RESILIENCE TESTS PASSED!" << std::endl;
  return 0;
}
