#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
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

#include "punch_protocol.h"
#include "tcp_punch.h"

// Keep test assertions active regardless of NDEBUG.
#undef NDEBUG
#include <cassert>

namespace {

using namespace minirtc;

void FillKeys(punch::Keys& keys, punch::Id& gen,
              const std::string& offer_ufrag = "offerUfrag1234",
              const std::string& offer_pwd = "offerPassword1234567890abcd",
              const std::string& answer_ufrag = "answerUfrag567",
              const std::string& answer_pwd = "answerPassword0987654321zyxw") {
  const bool ok = punch::DeriveStandalonePunchKeys(
      offer_ufrag, offer_pwd, answer_ufrag, answer_pwd, keys, gen);
  assert(ok);
}

void CopyProbeKeys(const punch::Keys& src, punch::Keys& dst) {
  dst.offer_control = src.offer_control;
  dst.answer_control = src.answer_control;
  dst.offer_probe = src.offer_probe;
  dst.answer_probe = src.answer_probe;
}

uint16_t ReserveLoopbackPort() {
  int sock = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  assert(sock >= 0);
  int one = 1;
  setsockopt(sock, SOL_SOCKET, SO_REUSEADDR,
             reinterpret_cast<const char*>(&one), sizeof(one));
#if !defined(_WIN32) && defined(SO_REUSEPORT)
  setsockopt(sock, SOL_SOCKET, SO_REUSEPORT, &one, sizeof(one));
#endif
  sockaddr_in sa{};
  sa.sin_family = AF_INET;
  sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  sa.sin_port = 0;
  assert(::bind(sock, reinterpret_cast<const sockaddr*>(&sa), sizeof(sa)) == 0);
  socklen_t len = sizeof(sa);
  assert(::getsockname(sock, reinterpret_cast<sockaddr*>(&sa), &len) == 0);
  const uint16_t port = ntohs(sa.sin_port);
  CloseTcpPunchFd(sock);
  assert(port != 0);
  return port;
}

bool SendAll(int fd, const uint8_t* data, size_t len) {
  size_t off = 0;
  while (off < len) {
#ifdef _WIN32
    int n = ::send(static_cast<SOCKET>(fd),
                   reinterpret_cast<const char*>(data + off),
                   static_cast<int>(len - off), 0);
#else
    ssize_t n = ::send(fd, data + off, len - off, 0);
#endif
    if (n <= 0) return false;
    off += static_cast<size_t>(n);
  }
  return true;
}

bool RecvExact(int fd, uint8_t* data, size_t len) {
  size_t off = 0;
  while (off < len) {
#ifdef _WIN32
    int n = ::recv(static_cast<SOCKET>(fd),
                   reinterpret_cast<char*>(data + off),
                   static_cast<int>(len - off), 0);
#else
    ssize_t n = ::recv(fd, data + off, len - off, 0);
#endif
    if (n <= 0) return false;
    off += static_cast<size_t>(n);
  }
  return true;
}

void TestHandshakeAuth() {
  punch::Keys keys;
  punch::Id gen{};
  FillKeys(keys, gen);

  auto offer_hs = BuildTcpPunchHandshake(true, keys, gen);
  auto answer_hs = BuildTcpPunchHandshake(false, keys, gen);
  assert(offer_hs.size() == kTcpPunchHandshakeSize);
  assert(answer_hs.size() == kTcpPunchHandshakeSize);

  // Valid checks.
  assert(VerifyTcpPunchHandshake(offer_hs.data(), offer_hs.size(), true, keys, gen));
  assert(VerifyTcpPunchHandshake(answer_hs.data(), answer_hs.size(), false, keys, gen));

  // Wrong role must fail.
  assert(!VerifyTcpPunchHandshake(offer_hs.data(), offer_hs.size(), false, keys, gen));
  assert(!VerifyTcpPunchHandshake(answer_hs.data(), answer_hs.size(), true, keys, gen));

  // Wrong length / null pointer must fail.
  assert(!VerifyTcpPunchHandshake(nullptr, kTcpPunchHandshakeSize, true, keys, gen));
  assert(!VerifyTcpPunchHandshake(offer_hs.data(), offer_hs.size() - 1, true, keys, gen));
  assert(!VerifyTcpPunchHandshake(offer_hs.data(), offer_hs.size() + 1, true, keys, gen));

  // Wrong generation must fail.
  punch::Id bad_gen = gen;
  bad_gen[0] ^= 0x01;
  assert(!VerifyTcpPunchHandshake(offer_hs.data(), offer_hs.size(), true, keys, bad_gen));

  // Wrong keys must fail.
  punch::Keys bad_keys;
  punch::Id other_gen{};
  FillKeys(bad_keys, other_gen, "otherOffer1234", "otherOfferPwd1234567890",
           "otherAnswer567", "otherAnswerPwd0987654321");
  assert(!VerifyTcpPunchHandshake(offer_hs.data(), offer_hs.size(), true, bad_keys, gen));

  // Tampering any single byte (header or tag) must fail.
  for (size_t i = 0; i < offer_hs.size(); ++i) {
    auto tampered = offer_hs;
    tampered[i] ^= 0x5a;
    assert(!VerifyTcpPunchHandshake(tampered.data(), tampered.size(), true, keys, gen));
  }

  // Zero generation or zero keys must fail to build.
  punch::Id zero_gen{};
  punch::Keys zero_keys;
  assert(BuildTcpPunchHandshake(true, keys, zero_gen).empty());
  assert(BuildTcpPunchHandshake(true, zero_keys, gen).empty());

  std::cout << "[PASS] TestHandshakeAuth" << std::endl;
}

void TestLoopbackPeerToPeer() {
  punch::Keys keys;
  punch::Id gen{};
  FillKeys(keys, gen);

  const uint16_t port_a = ReserveLoopbackPort();
  const uint16_t port_b = ReserveLoopbackPort();

  TcpPunchConfig cfg_a;
  cfg_a.offer = true;
  cfg_a.local_ip = "127.0.0.1";
  cfg_a.local_port = port_a;
  cfg_a.peer_endpoints = {{"127.0.0.1", port_b}};
  CopyProbeKeys(keys, cfg_a.keys);
  cfg_a.generation = gen;
  cfg_a.timeout_ms = 4000;
  cfg_a.retry_interval_ms = 30;

  TcpPunchConfig cfg_b;
  cfg_b.offer = false;
  cfg_b.local_ip = "127.0.0.1";
  cfg_b.local_port = port_b;
  cfg_b.peer_endpoints = {{"127.0.0.1", port_a}};
  CopyProbeKeys(keys, cfg_b.keys);
  cfg_b.generation = gen;
  cfg_b.timeout_ms = 4000;
  cfg_b.retry_interval_ms = 30;

  TcpPunchEngine engine_a;
  TcpPunchEngine engine_b;

  std::promise<TcpPunchResult> prom_a;
  auto fut_a = prom_a.get_future();
  assert(engine_a.Start(cfg_a, [&](TcpPunchResult r) { prom_a.set_value(std::move(r)); }));

  TcpPunchResult res_b = engine_b.Run(cfg_b);
  TcpPunchResult res_a = fut_a.get();

  assert(res_a.connected && res_a.fd >= 0);
  assert(res_b.connected && res_b.fd >= 0);
  assert(res_a.local_ip == "127.0.0.1" && res_a.local_port == port_a);
  assert(res_b.local_ip == "127.0.0.1" && res_b.local_port == port_b);
  assert(res_a.remote_ip == "127.0.0.1" && res_a.remote_port == port_b);
  assert(res_b.remote_ip == "127.0.0.1" && res_b.remote_port == port_a);

  // Verify exact byte-stream alignment at offset 0 with zero trailing handshake bytes.
  const std::string msg_a2b = "HELLO_FROM_OFFER_OFFSET_0_EXACT";
  const std::string msg_b2a = "WORLD_FROM_ANSWER_OFFSET_0_EXACT";
  assert(SendAll(res_a.fd, reinterpret_cast<const uint8_t*>(msg_a2b.data()), msg_a2b.size()));
  assert(SendAll(res_b.fd, reinterpret_cast<const uint8_t*>(msg_b2a.data()), msg_b2a.size()));

  std::vector<uint8_t> buf_b(msg_a2b.size(), 0);
  std::vector<uint8_t> buf_a(msg_b2a.size(), 0);
  assert(RecvExact(res_b.fd, buf_b.data(), buf_b.size()));
  assert(RecvExact(res_a.fd, buf_a.data(), buf_a.size()));
  assert(std::string(buf_b.begin(), buf_b.end()) == msg_a2b);
  assert(std::string(buf_a.begin(), buf_a.end()) == msg_b2a);

  CloseTcpPunchFd(res_a.fd);
  CloseTcpPunchFd(res_b.fd);
  assert(res_a.fd == -1 && res_b.fd == -1);

  std::cout << "[PASS] TestLoopbackPeerToPeer" << std::endl;
}

void TestRogueScannerRejection() {
  punch::Keys keys;
  punch::Id gen{};
  FillKeys(keys, gen);

  const uint16_t port_offer = ReserveLoopbackPort();
  const uint16_t port_answer = ReserveLoopbackPort();

  TcpPunchConfig cfg_answer;
  cfg_answer.offer = false;
  cfg_answer.local_ip = "127.0.0.1";
  cfg_answer.local_port = port_answer;
  cfg_answer.peer_endpoints = {{"127.0.0.1", port_offer}};
  CopyProbeKeys(keys, cfg_answer.keys);
  cfg_answer.generation = gen;
  cfg_answer.timeout_ms = 5000;
  cfg_answer.retry_interval_ms = 40;
  cfg_answer.handshake_timeout_ms = 500;

  TcpPunchEngine answer_engine;
  std::promise<TcpPunchResult> answer_prom;
  auto answer_fut = answer_prom.get_future();
  assert(answer_engine.Start(cfg_answer, [&](TcpPunchResult r) {
    answer_prom.set_value(std::move(r));
  }));

  // Give listener a brief moment to bind and listen.
  std::this_thread::sleep_for(std::chrono::milliseconds(60));

  // Rogue scanner 1: sends random HTTP garbage.
  int rogue1 = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  assert(rogue1 >= 0);
  sockaddr_in dst{};
  dst.sin_family = AF_INET;
  dst.sin_port = htons(port_answer);
  inet_pton(AF_INET, "127.0.0.1", &dst.sin_addr);
  assert(::connect(rogue1, reinterpret_cast<const sockaddr*>(&dst), sizeof(dst)) == 0);
  const char garbage[] = "GET / HTTP/1.1\r\nHost: evil\r\n\r\n";
  SendAll(rogue1, reinterpret_cast<const uint8_t*>(garbage), sizeof(garbage) - 1);

  // Rogue scanner 2: sends valid-looking 60-byte packet with tampered HMAC.
  int rogue2 = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  assert(rogue2 >= 0);
  assert(::connect(rogue2, reinterpret_cast<const sockaddr*>(&dst), sizeof(dst)) == 0);
  auto fake_hs = BuildTcpPunchHandshake(true, keys, gen);
  fake_hs[59] ^= 0xff;
  SendAll(rogue2, fake_hs.data(), fake_hs.size());

  // Wait briefly, verify answer_engine is still running and rejected rogues.
  std::this_thread::sleep_for(std::chrono::milliseconds(80));
  assert(answer_engine.running());

  // Now launch the real authenticated offer peer.
  TcpPunchConfig cfg_offer;
  cfg_offer.offer = true;
  cfg_offer.local_ip = "127.0.0.1";
  cfg_offer.local_port = port_offer;
  cfg_offer.peer_endpoints = {{"127.0.0.1", port_answer}};
  CopyProbeKeys(keys, cfg_offer.keys);
  cfg_offer.generation = gen;
  cfg_offer.timeout_ms = 4000;
  cfg_offer.retry_interval_ms = 30;

  TcpPunchEngine offer_engine;
  TcpPunchResult res_offer = offer_engine.Run(cfg_offer);
  TcpPunchResult res_answer = answer_fut.get();

  assert(res_offer.connected && res_offer.fd >= 0);
  assert(res_answer.connected && res_answer.fd >= 0);
  assert(res_answer.remote_port == port_offer);

  const uint8_t ping[8] = {1, 2, 3, 4, 5, 6, 7, 8};
  uint8_t pong[8] = {};
  assert(SendAll(res_offer.fd, ping, sizeof(ping)));
  assert(RecvExact(res_answer.fd, pong, sizeof(pong)));
  assert(std::memcmp(ping, pong, sizeof(ping)) == 0);

  CloseTcpPunchFd(rogue1);
  CloseTcpPunchFd(rogue2);
  CloseTcpPunchFd(res_offer.fd);
  CloseTcpPunchFd(res_answer.fd);

  std::cout << "[PASS] TestRogueScannerRejection" << std::endl;
}

void TestCancellationLatency() {
  punch::Keys keys;
  punch::Id gen{};
  FillKeys(keys, gen);

  const uint16_t unused_port = ReserveLoopbackPort();
  const uint16_t local_port = ReserveLoopbackPort();

  TcpPunchConfig cfg;
  cfg.offer = true;
  cfg.local_ip = "127.0.0.1";
  cfg.local_port = local_port;
  // Unreachable blackhole / closed port on TEST-NET-2 (RFC 5737) + closed loopback.
  cfg.peer_endpoints = {{"198.51.100.200", 44444}, {"127.0.0.1", unused_port}};
  CopyProbeKeys(keys, cfg.keys);
  cfg.generation = gen;
  cfg.timeout_ms = 8000;
  cfg.retry_interval_ms = 100;

  TcpPunchEngine engine;
  std::promise<TcpPunchResult> prom;
  auto fut = prom.get_future();
  assert(engine.Start(cfg, [&](TcpPunchResult r) { prom.set_value(std::move(r)); }));

  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  assert(engine.running());

  const auto t0 = std::chrono::steady_clock::now();
  engine.Stop();
  TcpPunchResult res = fut.get();
  const auto elapsed_ms =
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::steady_clock::now() - t0)
          .count();

  assert(!res.connected);
  assert(res.fd == -1);
  assert(!engine.running());
  assert(elapsed_ms < 150);

  std::cout << "[PASS] TestCancellationLatency (" << elapsed_ms << " ms)"
            << std::endl;
}

void TestListenerPortInUseFallback() {
  punch::Keys keys;
  punch::Id gen{};
  FillKeys(keys, gen);

  const uint16_t port_offer = ReserveLoopbackPort();
  const uint16_t port_answer = ReserveLoopbackPort();

  // Occupy port_offer with an exclusive socket (no SO_REUSEPORT) so offer's
  // listener fails with EADDRINUSE and must fall back cleanly to outbound connect().
  int blocker = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  assert(blocker >= 0);
  sockaddr_in sa{};
  sa.sin_family = AF_INET;
  sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  sa.sin_port = htons(port_offer);
  assert(::bind(blocker, reinterpret_cast<const sockaddr*>(&sa), sizeof(sa)) == 0);
  assert(::listen(blocker, 4) == 0);

  TcpPunchConfig cfg_answer;
  cfg_answer.offer = false;
  cfg_answer.local_ip = "127.0.0.1";
  cfg_answer.local_port = port_answer;
  cfg_answer.peer_endpoints = {{"127.0.0.1", port_offer}};
  CopyProbeKeys(keys, cfg_answer.keys);
  cfg_answer.generation = gen;
  cfg_answer.timeout_ms = 4000;
  cfg_answer.retry_interval_ms = 30;

  TcpPunchConfig cfg_offer;
  cfg_offer.offer = true;
  cfg_offer.local_ip = "127.0.0.1";
  cfg_offer.local_port = 0;  // Outbound ephemeral fallback after listener disabled/failed
  cfg_offer.enable_listener = true;
  cfg_offer.peer_endpoints = {{"127.0.0.1", port_answer}};
  CopyProbeKeys(keys, cfg_offer.keys);
  cfg_offer.generation = gen;
  cfg_offer.timeout_ms = 4000;
  cfg_offer.retry_interval_ms = 30;

  TcpPunchEngine answer_engine;
  std::promise<TcpPunchResult> answer_prom;
  auto answer_fut = answer_prom.get_future();
  assert(answer_engine.Start(cfg_answer, [&](TcpPunchResult r) {
    answer_prom.set_value(std::move(r));
  }));

  std::this_thread::sleep_for(std::chrono::milliseconds(40));

  TcpPunchEngine offer_engine;
  TcpPunchResult res_offer = offer_engine.Run(cfg_offer);
  TcpPunchResult res_answer = answer_fut.get();

  assert(res_offer.connected && res_offer.fd >= 0);
  assert(res_answer.connected && res_answer.fd >= 0);
  assert(res_answer.via_accept);

  CloseTcpPunchFd(res_offer.fd);
  CloseTcpPunchFd(res_answer.fd);
  CloseTcpPunchFd(blocker);

  std::cout << "[PASS] TestListenerPortInUseFallback" << std::endl;
}

// Helper for running callbacks synchronously on a GMainContext.
struct MainContextPeer {
  GMainContext* ctx = nullptr;
  GMainLoop* loop = nullptr;
  std::thread thread;
  NiceAgent* agent = nullptr;
  guint stream_id = 0;

  std::mutex mu;
  std::condition_variable cv;
  NiceComponentState state = NICE_COMPONENT_STATE_DISCONNECTED;
  bool selected_pair_seen = false;
  NiceCandidateTransport selected_local_transport = NICE_CANDIDATE_TRANSPORT_UDP;
  NiceCandidateTransport selected_remote_transport = NICE_CANDIDATE_TRANSPORT_UDP;
  bool gathering_done = false;
  std::vector<std::vector<uint8_t>> received;

  explicit MainContextPeer(bool controlling) {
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
      self->selected_local_transport = lcand->transport;
      self->selected_remote_transport = rcand->transport;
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

void TestLibniceTcpPunchEndToEnd() {
  assert(nice_agent_punch_get_v2_abi() == NICE_PUNCH_V2_ABI);
  assert(NICE_PUNCH_V2_ABI >= 3);

  MainContextPeer offer_peer(true);
  MainContextPeer answer_peer(false);

  // Exchange ICE credentials ONLY (simulating UDP completely blocked: 0 UDP candidates exchanged).
  std::string offer_ufrag, offer_pwd, answer_ufrag, answer_pwd;
  offer_peer.Invoke([&]() {
    gchar* u = nullptr;
    gchar* p = nullptr;
    assert(nice_agent_get_local_credentials(offer_peer.agent, offer_peer.stream_id, &u, &p));
    offer_ufrag = u;
    offer_pwd = p;
    g_free(u);
    g_free(p);
  });
  answer_peer.Invoke([&]() {
    gchar* u = nullptr;
    gchar* p = nullptr;
    assert(nice_agent_get_local_credentials(answer_peer.agent, answer_peer.stream_id, &u, &p));
    answer_ufrag = u;
    answer_pwd = p;
    g_free(u);
    g_free(p);
  });
  offer_peer.Invoke([&]() {
    assert(nice_agent_set_remote_credentials(offer_peer.agent, offer_peer.stream_id,
                                             answer_ufrag.c_str(), answer_pwd.c_str()));
  });
  answer_peer.Invoke([&]() {
    assert(nice_agent_set_remote_credentials(answer_peer.agent, answer_peer.stream_id,
                                             offer_ufrag.c_str(), offer_pwd.c_str()));
  });

  // Verify ownership contract on failure: unconnected fd must be rejected AND NOT closed.
  int unconnected_fd = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  assert(unconnected_fd >= 0);
  sockaddr_in bind_sa{};
  bind_sa.sin_family = AF_INET;
  bind_sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  bind_sa.sin_port = 0;
  assert(::bind(unconnected_fd, reinterpret_cast<const sockaddr*>(&bind_sa),
                sizeof(bind_sa)) == 0);
  offer_peer.Invoke([&]() {
    assert(!nice_agent_punch_promote_tcp_fd(offer_peer.agent, offer_peer.stream_id,
                                            1, unconnected_fd, nullptr));
  });
  socklen_t check_len = sizeof(bind_sa);
  // fd MUST still be valid and owned by caller after FALSE return.
  assert(::getsockname(unconnected_fd, reinterpret_cast<sockaddr*>(&bind_sa),
                       &check_len) == 0);
  CloseTcpPunchFd(unconnected_fd);

  // Connected UDP socket must also be rejected without closing caller's fd.
  int udp_fd = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  assert(udp_fd >= 0);
  sockaddr_in udp_peer{};
  udp_peer.sin_family = AF_INET;
  udp_peer.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  udp_peer.sin_port = htons(9);
  assert(::connect(udp_fd, reinterpret_cast<const sockaddr*>(&udp_peer),
                   sizeof(udp_peer)) == 0);
  offer_peer.Invoke([&]() {
    assert(!nice_agent_punch_promote_tcp_fd(offer_peer.agent, offer_peer.stream_id,
                                            1, udp_fd, nullptr));
  });
  check_len = sizeof(udp_peer);
  assert(::getsockname(udp_fd, reinterpret_cast<sockaddr*>(&udp_peer),
                       &check_len) == 0);
  CloseTcpPunchFd(udp_fd);

  // Derive standalone punch keys from ICE credentials and run TcpPunchEngine.
  punch::Keys keys;
  punch::Id gen{};
  assert(punch::DeriveStandalonePunchKeys(offer_ufrag, offer_pwd, answer_ufrag,
                                          answer_pwd, keys, gen));

  const uint16_t port_offer = ReserveLoopbackPort();
  const uint16_t port_answer = ReserveLoopbackPort();

  TcpPunchConfig cfg_offer;
  cfg_offer.offer = true;
  cfg_offer.local_ip = "127.0.0.1";
  cfg_offer.local_port = port_offer;
  cfg_offer.peer_endpoints = {{"127.0.0.1", port_answer}};
  CopyProbeKeys(keys, cfg_offer.keys);
  cfg_offer.generation = gen;
  cfg_offer.timeout_ms = 5000;
  cfg_offer.retry_interval_ms = 30;

  TcpPunchConfig cfg_answer;
  cfg_answer.offer = false;
  cfg_answer.local_ip = "127.0.0.1";
  cfg_answer.local_port = port_answer;
  cfg_answer.peer_endpoints = {{"127.0.0.1", port_offer}};
  CopyProbeKeys(keys, cfg_answer.keys);
  cfg_answer.generation = gen;
  cfg_answer.timeout_ms = 5000;
  cfg_answer.retry_interval_ms = 30;

  TcpPunchEngine offer_punch;
  TcpPunchEngine answer_punch;
  std::promise<TcpPunchResult> offer_prom;
  auto offer_fut = offer_prom.get_future();
  assert(offer_punch.Start(cfg_offer, [&](TcpPunchResult r) {
    offer_prom.set_value(std::move(r));
  }));

  TcpPunchResult answer_res = answer_punch.Run(cfg_answer);
  TcpPunchResult offer_res = offer_fut.get();
  assert(offer_res.connected && offer_res.fd >= 0);
  assert(answer_res.connected && answer_res.fd >= 0);

  // Inject both punched TCP fds into libnice on their respective GMainContexts.
  offer_peer.Invoke([&]() {
    NiceAddress remote;
    nice_address_init(&remote);
    assert(nice_address_set_from_string(&remote, offer_res.remote_ip.c_str()));
    nice_address_set_port(&remote, offer_res.remote_port);
    assert(nice_agent_punch_promote_tcp_fd(offer_peer.agent, offer_peer.stream_id,
                                           1, offer_res.fd, &remote));
    offer_res.fd = -1;  // Ownership transferred to libnice.
  });
  answer_peer.Invoke([&]() {
    NiceAddress remote;
    nice_address_init(&remote);
    assert(nice_address_set_from_string(&remote, answer_res.remote_ip.c_str()));
    nice_address_set_port(&remote, answer_res.remote_port);
    assert(nice_agent_punch_promote_tcp_fd(answer_peer.agent, answer_peer.stream_id,
                                           1, answer_res.fd, &remote));
    answer_res.fd = -1;  // Ownership transferred to libnice.
  });

  // Both peers must complete ICE connectivity checks, nominate, and select TCP_SO.
  assert(offer_peer.WaitReady(5000));
  assert(answer_peer.WaitReady(5000));

  {
    std::lock_guard<std::mutex> lk(offer_peer.mu);
    assert(offer_peer.selected_local_transport == NICE_CANDIDATE_TRANSPORT_TCP_SO);
    assert(offer_peer.selected_remote_transport == NICE_CANDIDATE_TRANSPORT_TCP_SO);
  }
  {
    std::lock_guard<std::mutex> lk(answer_peer.mu);
    assert(answer_peer.selected_local_transport == NICE_CANDIDATE_TRANSPORT_TCP_SO);
    assert(answer_peer.selected_remote_transport == NICE_CANDIDATE_TRANSPORT_TCP_SO);
  }

  // Verify TCP_SO candidate priority is strictly below UDP srflx (100) and above TURN relay (30).
  offer_peer.Invoke([&]() {
    NiceCandidate* sel_local = nullptr;
    NiceCandidate* sel_remote = nullptr;
    assert(nice_agent_get_selected_pair(offer_peer.agent, offer_peer.stream_id, 1,
                                        &sel_local, &sel_remote));
    assert(sel_local && sel_remote);
    assert(sel_local->transport == NICE_CANDIDATE_TRANSPORT_TCP_SO);
    assert(sel_local->priority > (30u << 24));
    assert(sel_local->priority < (100u << 24));
    assert(nice_agent_set_relay_fallback(offer_peer.agent, offer_peer.stream_id, 1, 0));
  });

  // Send multiple 1KB..16KB datagrams bidirectionally over RFC 4571 TCP P2P.
  const std::vector<size_t> sizes = {1024, 2048, 4096, 8192, 16384};
  std::vector<std::vector<uint8_t>> sent_o2a;
  std::vector<std::vector<uint8_t>> sent_a2o;

  for (size_t idx = 0; idx < sizes.size(); ++idx) {
    std::vector<uint8_t> pkt_o(sizes[idx]);
    std::vector<uint8_t> pkt_a(sizes[idx]);
    for (size_t i = 0; i < sizes[idx]; ++i) {
      pkt_o[i] = static_cast<uint8_t>((i * 31 + idx * 17 + 0x11) & 0xffu);
      pkt_a[i] = static_cast<uint8_t>((i * 19 + idx * 29 + 0xa5) & 0xffu);
    }
    sent_o2a.push_back(pkt_o);
    sent_a2o.push_back(pkt_a);

    gint ret_o = nice_agent_send(offer_peer.agent, offer_peer.stream_id, 1,
                                 static_cast<guint>(pkt_o.size()),
                                 reinterpret_cast<const gchar*>(pkt_o.data()));
    assert(ret_o == static_cast<gint>(pkt_o.size()));

    gint ret_a = nice_agent_send(answer_peer.agent, answer_peer.stream_id, 1,
                                 static_cast<guint>(pkt_a.size()),
                                 reinterpret_cast<const gchar*>(pkt_a.data()));
    assert(ret_a == static_cast<gint>(pkt_a.size()));
  }

  assert(answer_peer.WaitReceivedCount(sizes.size(), 5000));
  assert(offer_peer.WaitReceivedCount(sizes.size(), 5000));

  {
    std::lock_guard<std::mutex> lk(answer_peer.mu);
    assert(answer_peer.received.size() == sent_o2a.size());
    for (size_t i = 0; i < sent_o2a.size(); ++i) {
      assert(answer_peer.received[i] == sent_o2a[i]);
    }
  }
  {
    std::lock_guard<std::mutex> lk(offer_peer.mu);
    assert(offer_peer.received.size() == sent_a2o.size());
    for (size_t i = 0; i < sent_a2o.size(); ++i) {
      assert(offer_peer.received[i] == sent_a2o[i]);
    }
  }

  std::cout << "[PASS] TestLibniceTcpPunchEndToEnd (5x 1KB-16KB bidirectional TCP_SO RFC4571)"
            << std::endl;
}

void TestAllowPeerIpWhitelistAndPromotePeer() {
  MainContextPeer peer(true);

  NiceAddress local_loopback;
  nice_address_init(&local_loopback);
  assert(nice_address_set_from_string(&local_loopback, "127.0.0.1"));

  peer.Invoke([&]() {
    assert(nice_agent_add_local_address(peer.agent, &local_loopback));
    assert(nice_agent_set_remote_credentials(peer.agent, peer.stream_id,
                                             "remUfrag123", "remPwd1234567890123456"));
    assert(nice_agent_gather_candidates(peer.agent, peer.stream_id));
  });
  assert(peer.WaitGatheringDone(5000));

  peer.Invoke([&]() {
    // Add a RELAYED remote candidate to verify whitelist rejects relay IPs.
    NiceCandidate* relay = nice_candidate_new(NICE_CANDIDATE_TYPE_RELAYED);
    relay->stream_id = peer.stream_id;
    relay->component_id = 1;
    relay->transport = NICE_CANDIDATE_TRANSPORT_UDP;
    assert(nice_address_set_from_string(&relay->addr, "198.51.100.10"));
    nice_address_set_port(&relay->addr, 3478);
    relay->base_addr = relay->addr;
    relay->priority = 1000;
    g_strlcpy(relay->foundation, "relay1", NICE_CANDIDATE_MAX_FOUNDATION);
    relay->username = g_strdup("remUfrag123");
    relay->password = g_strdup("remPwd1234567890123456");
    GSList* list = g_slist_append(nullptr, relay);
    assert(nice_agent_set_remote_candidates(peer.agent, peer.stream_id, 1, list) == 1);
    g_slist_free_full(list, reinterpret_cast<GDestroyNotify>(nice_candidate_free));

    // Find gathered host candidate on 127.0.0.1.
    GSList* locals = nice_agent_get_local_candidates(peer.agent, peer.stream_id, 1);
    NiceAddress base_host;
    nice_address_init(&base_host);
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

    // Enable standalone punch and open base punch endpoint.
    const gint64 deadline = g_get_monotonic_time() + 10 * G_USEC_PER_SEC;
    assert(nice_agent_punch_set_standalone(peer.agent, peer.stream_id, 1, TRUE, deadline));
    NiceAddress bound;
    nice_address_init(&bound);
    const guint64 handle = nice_agent_punch_open_v1(
        peer.agent, peer.stream_id, 1, 42, &base_host, FALSE, &bound);
    assert(handle != 0);

    // Unwhitelisted extra IP must be rejected by promote_peer.
    NiceAddress extra_peer;
    nice_address_init(&extra_peer);
    assert(nice_address_set_from_string(&extra_peer, "203.0.113.55"));
    nice_address_set_port(&extra_peer, 45000);
    assert(!nice_agent_punch_promote_peer(peer.agent, peer.stream_id, 1, 42,
                                          handle, &extra_peer, TRUE));

    // Whitelist must reject RELAYED remote candidate IP.
    NiceAddress relay_ip;
    nice_address_init(&relay_ip);
    assert(nice_address_set_from_string(&relay_ip, "198.51.100.10"));
    assert(!nice_agent_punch_allow_peer_ip(peer.agent, peer.stream_id, 1, &relay_ip));

    // Whitelist extra egress IP (port ignored) and verify idempotency.
    NiceAddress allow_ip;
    nice_address_init(&allow_ip);
    assert(nice_address_set_from_string(&allow_ip, "203.0.113.55"));
    nice_address_set_port(&allow_ip, 9999);
    assert(nice_agent_punch_allow_peer_ip(peer.agent, peer.stream_id, 1, &allow_ip));
    assert(nice_agent_punch_allow_peer_ip(peer.agent, peer.stream_id, 1, &allow_ip));

    // Now promote_peer with allow_new_remote=TRUE MUST succeed for 203.0.113.55:45000!
    assert(nice_agent_punch_promote_peer(peer.agent, peer.stream_id, 1, 42,
                                         handle, &extra_peer, TRUE));

    // Different unwhitelisted IP must still be rejected.
    NiceAddress other_peer;
    nice_address_init(&other_peer);
    assert(nice_address_set_from_string(&other_peer, "203.0.113.99"));
    nice_address_set_port(&other_peer, 45001);
    assert(!nice_agent_punch_promote_peer(peer.agent, peer.stream_id, 1, 42,
                                          handle, &other_peer, TRUE));

    // Verify 16-entry ECMP whitelist cap (1 already added -> add 15 more -> 17th rejected).
    for (int k = 1; k <= 15; ++k) {
      NiceAddress a;
      nice_address_init(&a);
      std::string ip = "203.0.113." + std::to_string(100 + k);
      assert(nice_address_set_from_string(&a, ip.c_str()));
      assert(nice_agent_punch_allow_peer_ip(peer.agent, peer.stream_id, 1, &a));
    }
    NiceAddress seventeenth;
    nice_address_init(&seventeenth);
    assert(nice_address_set_from_string(&seventeenth, "203.0.113.200"));
    assert(!nice_agent_punch_allow_peer_ip(peer.agent, peer.stream_id, 1,
                                            &seventeenth));

    nice_agent_punch_stop(peer.agent, peer.stream_id, 1, 42, TRUE);
  });

  std::cout << "[PASS] TestAllowPeerIpWhitelistAndPromotePeer" << std::endl;
}

void TestStartDelayTimingAndCancellation() {
  punch::Keys keys;
  punch::Id gen{};
  FillKeys(keys, gen);

  // 1. Verify start_delay_ms delays outbound SYN launch by ~140ms while still
  //    connecting cleanly afterwards.
  {
    const uint16_t port_offer = ReserveLoopbackPort();
    const uint16_t port_answer = ReserveLoopbackPort();

    TcpPunchConfig cfg_answer;
    cfg_answer.offer = false;
    cfg_answer.local_ip = "127.0.0.1";
    cfg_answer.local_port = port_answer;
    cfg_answer.enable_listener = true;
    CopyProbeKeys(keys, cfg_answer.keys);
    cfg_answer.generation = gen;
    cfg_answer.timeout_ms = 4000;

    TcpPunchConfig cfg_offer;
    cfg_offer.offer = true;
    cfg_offer.local_ip = "127.0.0.1";
    cfg_offer.local_port = port_offer;
    cfg_offer.enable_listener = false;
    cfg_offer.peer_endpoints = {{"127.0.0.1", port_answer}};
    CopyProbeKeys(keys, cfg_offer.keys);
    cfg_offer.generation = gen;
    cfg_offer.timeout_ms = 4000;
    cfg_offer.retry_interval_ms = 30;
    cfg_offer.start_delay_ms = 140;

    TcpPunchEngine answer_engine;
    std::promise<TcpPunchResult> answer_prom;
    auto answer_fut = answer_prom.get_future();
    assert(answer_engine.Start(cfg_answer, [&](TcpPunchResult r) {
      answer_prom.set_value(std::move(r));
    }));

    std::this_thread::sleep_for(std::chrono::milliseconds(30));

    TcpPunchEngine offer_engine;
    const auto t0 = std::chrono::steady_clock::now();
    TcpPunchResult res_offer = offer_engine.Run(cfg_offer);
    const auto elapsed_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - t0)
            .count();
    TcpPunchResult res_answer = answer_fut.get();

    assert(res_offer.connected && res_offer.fd >= 0);
    assert(res_answer.connected && res_answer.fd >= 0);
    assert(elapsed_ms >= 125);

    CloseTcpPunchFd(res_offer.fd);
    CloseTcpPunchFd(res_answer.fd);
  }

  // 2. Verify listener binds immediately BEFORE start_delay_ms sleep so early
  //    incoming peer connections are never dropped.
  {
    const uint16_t port_offer = ReserveLoopbackPort();
    const uint16_t port_answer = ReserveLoopbackPort();

    TcpPunchConfig cfg_answer;
    cfg_answer.offer = false;
    cfg_answer.local_ip = "127.0.0.1";
    cfg_answer.local_port = port_answer;
    cfg_answer.enable_listener = true;
    cfg_answer.start_delay_ms = 120;
    CopyProbeKeys(keys, cfg_answer.keys);
    cfg_answer.generation = gen;
    cfg_answer.timeout_ms = 4000;

    TcpPunchConfig cfg_offer;
    cfg_offer.offer = true;
    cfg_offer.local_ip = "127.0.0.1";
    cfg_offer.local_port = port_offer;
    cfg_offer.enable_listener = false;
    cfg_offer.peer_endpoints = {{"127.0.0.1", port_answer}};
    cfg_offer.max_connect_attempts = 2;
    CopyProbeKeys(keys, cfg_offer.keys);
    cfg_offer.generation = gen;
    cfg_offer.timeout_ms = 4000;
    cfg_offer.retry_interval_ms = 500;

    TcpPunchEngine answer_engine;
    std::promise<TcpPunchResult> answer_prom;
    auto answer_fut = answer_prom.get_future();
    assert(answer_engine.Start(cfg_answer, [&](TcpPunchResult r) {
      answer_prom.set_value(std::move(r));
    }));

    std::this_thread::sleep_for(std::chrono::milliseconds(20));

    TcpPunchEngine offer_engine;
    TcpPunchResult res_offer = offer_engine.Run(cfg_offer);
    TcpPunchResult res_answer = answer_fut.get();

    assert(res_offer.connected && res_offer.fd >= 0);
    assert(res_answer.connected && res_answer.fd >= 0);
    assert(res_answer.via_accept);

    CloseTcpPunchFd(res_offer.fd);
    CloseTcpPunchFd(res_answer.fd);
  }

  // 3. Verify cancellation during start_delay_ms aborts quickly (<100ms).
  {
    const uint16_t unused_port = ReserveLoopbackPort();
    TcpPunchConfig cfg;
    cfg.offer = true;
    cfg.local_ip = "127.0.0.1";
    cfg.local_port = ReserveLoopbackPort();
    cfg.peer_endpoints = {{"127.0.0.1", unused_port}};
    CopyProbeKeys(keys, cfg.keys);
    cfg.generation = gen;
    cfg.timeout_ms = 6000;
    cfg.start_delay_ms = 3000;

    TcpPunchEngine engine;
    std::promise<TcpPunchResult> prom;
    auto fut = prom.get_future();
    assert(engine.Start(cfg, [&](TcpPunchResult r) {
      prom.set_value(std::move(r));
    }));

    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    assert(engine.running());

    const auto t0 = std::chrono::steady_clock::now();
    engine.Stop();
    TcpPunchResult res = fut.get();
    const auto stop_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - t0)
            .count();

    assert(!res.connected);
    assert(res.fd == -1);
    assert(stop_ms < 100);
  }

  std::cout << "[PASS] TestStartDelayTimingAndCancellation" << std::endl;
}

void TestPeerPortStepPrediction() {
  punch::Keys keys;
  punch::Id gen{};
  FillKeys(keys, gen);

  // 1. Positive step (+2): peer actually listens at base + 2*step.
  {
    uint16_t target_port = 0;
    for (int attempt = 0; attempt < 16; ++attempt) {
      const uint16_t p = ReserveLoopbackPort();
      if (p >= 2048 && p <= 64000) {
        target_port = p;
        break;
      }
    }
    assert(target_port != 0);
    const int32_t step = 2;
    const uint16_t stale_base_port =
        static_cast<uint16_t>(target_port - 2 * step);
    const uint16_t offer_port = ReserveLoopbackPort();

    TcpPunchConfig cfg_answer;
    cfg_answer.offer = false;
    cfg_answer.local_ip = "127.0.0.1";
    cfg_answer.local_port = target_port;
    cfg_answer.enable_listener = true;
    CopyProbeKeys(keys, cfg_answer.keys);
    cfg_answer.generation = gen;
    cfg_answer.timeout_ms = 4000;

    TcpPunchConfig cfg_offer;
    cfg_offer.offer = true;
    cfg_offer.local_ip = "127.0.0.1";
    cfg_offer.local_port = offer_port;
    cfg_offer.enable_listener = false;
    cfg_offer.peer_endpoints = {{"127.0.0.1", stale_base_port}};
    cfg_offer.peer_port_step = step;
    CopyProbeKeys(keys, cfg_offer.keys);
    cfg_offer.generation = gen;
    cfg_offer.timeout_ms = 4000;
    cfg_offer.retry_interval_ms = 25;

    TcpPunchEngine answer_engine;
    std::promise<TcpPunchResult> answer_prom;
    auto answer_fut = answer_prom.get_future();
    assert(answer_engine.Start(cfg_answer, [&](TcpPunchResult r) {
      answer_prom.set_value(std::move(r));
    }));

    std::this_thread::sleep_for(std::chrono::milliseconds(30));

    TcpPunchEngine offer_engine;
    TcpPunchResult res_offer = offer_engine.Run(cfg_offer);
    TcpPunchResult res_answer = answer_fut.get();

    assert(res_offer.connected && res_offer.fd >= 0);
    assert(res_answer.connected && res_answer.fd >= 0);
    assert(res_offer.remote_port == target_port);
    assert(res_answer.local_port == target_port);

    const std::string ping = "LINEAR_SYM_PREDICTED_PORT_OK";
    std::vector<uint8_t> recv_buf(ping.size(), 0);
    assert(SendAll(res_offer.fd, reinterpret_cast<const uint8_t*>(ping.data()),
                   ping.size()));
    assert(RecvExact(res_answer.fd, recv_buf.data(), recv_buf.size()));
    assert(std::string(recv_buf.begin(), recv_buf.end()) == ping);

    CloseTcpPunchFd(res_offer.fd);
    CloseTcpPunchFd(res_answer.fd);
  }

  // 2. Negative step (-3): peer actually listens at base + 2*step (= base - 6).
  {
    uint16_t target_port = 0;
    for (int attempt = 0; attempt < 16; ++attempt) {
      const uint16_t p = ReserveLoopbackPort();
      if (p >= 2048 && p <= 64000) {
        target_port = p;
        break;
      }
    }
    assert(target_port != 0);
    const int32_t step = -3;
    const uint16_t stale_base_port =
        static_cast<uint16_t>(target_port - 2 * step);
    const uint16_t offer_port = ReserveLoopbackPort();

    TcpPunchConfig cfg_answer;
    cfg_answer.offer = false;
    cfg_answer.local_ip = "127.0.0.1";
    cfg_answer.local_port = target_port;
    cfg_answer.enable_listener = true;
    CopyProbeKeys(keys, cfg_answer.keys);
    cfg_answer.generation = gen;
    cfg_answer.timeout_ms = 4000;

    TcpPunchConfig cfg_offer;
    cfg_offer.offer = true;
    cfg_offer.local_ip = "127.0.0.1";
    cfg_offer.local_port = offer_port;
    cfg_offer.enable_listener = false;
    cfg_offer.peer_endpoints = {{"127.0.0.1", stale_base_port}};
    cfg_offer.peer_port_step = step;
    CopyProbeKeys(keys, cfg_offer.keys);
    cfg_offer.generation = gen;
    cfg_offer.timeout_ms = 4000;
    cfg_offer.retry_interval_ms = 25;

    TcpPunchEngine answer_engine;
    std::promise<TcpPunchResult> answer_prom;
    auto answer_fut = answer_prom.get_future();
    assert(answer_engine.Start(cfg_answer, [&](TcpPunchResult r) {
      answer_prom.set_value(std::move(r));
    }));

    std::this_thread::sleep_for(std::chrono::milliseconds(30));

    TcpPunchEngine offer_engine;
    TcpPunchResult res_offer = offer_engine.Run(cfg_offer);
    TcpPunchResult res_answer = answer_fut.get();

    assert(res_offer.connected && res_offer.fd >= 0);
    assert(res_answer.connected && res_answer.fd >= 0);
    assert(res_offer.remote_port == target_port);

    CloseTcpPunchFd(res_offer.fd);
    CloseTcpPunchFd(res_answer.fd);
  }

  std::cout << "[PASS] TestPeerPortStepPrediction" << std::endl;
}

void TestLowTtlPrewarm() {
  punch::Keys keys;
  punch::Id gen{};
  FillKeys(keys, gen);

  // 1. Loopback target with enable_low_ttl_prewarm=true skips prewarm cleanly
  //    and establishes P2P without breaking loopback.
  {
    const uint16_t port_a = ReserveLoopbackPort();
    const uint16_t port_b = ReserveLoopbackPort();

    TcpPunchConfig cfg_a;
    cfg_a.offer = true;
    cfg_a.local_ip = "127.0.0.1";
    cfg_a.local_port = port_a;
    cfg_a.peer_endpoints = {{"127.0.0.1", port_b}};
    cfg_a.enable_low_ttl_prewarm = true;
    cfg_a.low_ttl_hops = 3;
    CopyProbeKeys(keys, cfg_a.keys);
    cfg_a.generation = gen;
    cfg_a.timeout_ms = 4000;
    cfg_a.retry_interval_ms = 30;

    TcpPunchConfig cfg_b;
    cfg_b.offer = false;
    cfg_b.local_ip = "127.0.0.1";
    cfg_b.local_port = port_b;
    cfg_b.peer_endpoints = {{"127.0.0.1", port_a}};
    cfg_b.enable_low_ttl_prewarm = true;
    cfg_b.low_ttl_hops = 3;
    CopyProbeKeys(keys, cfg_b.keys);
    cfg_b.generation = gen;
    cfg_b.timeout_ms = 4000;
    cfg_b.retry_interval_ms = 30;

    TcpPunchEngine engine_a;
    TcpPunchEngine engine_b;
    std::promise<TcpPunchResult> prom_a;
    auto fut_a = prom_a.get_future();
    assert(engine_a.Start(cfg_a, [&](TcpPunchResult r) {
      prom_a.set_value(std::move(r));
    }));

    TcpPunchResult res_b = engine_b.Run(cfg_b);
    TcpPunchResult res_a = fut_a.get();
    assert(res_a.connected && res_a.fd >= 0);
    assert(res_b.connected && res_b.fd >= 0);
    assert(!res_a.low_ttl_prewarmed);
    assert(!res_b.low_ttl_prewarmed);

    CloseTcpPunchFd(res_a.fd);
    CloseTcpPunchFd(res_b.fd);
  }

  // 2. Non-loopback target: disabled or low_ttl_hops==0 skips prewarm.
  {
    TcpPunchConfig cfg;
    cfg.offer = true;
    cfg.local_port = ReserveLoopbackPort();
    cfg.enable_listener = false;
    cfg.peer_endpoints = {{"198.51.100.200", 44444}};
    CopyProbeKeys(keys, cfg.keys);
    cfg.generation = gen;
    cfg.timeout_ms = 80;
    cfg.retry_interval_ms = 50;

    cfg.enable_low_ttl_prewarm = false;
    cfg.low_ttl_hops = 3;
    TcpPunchEngine engine1;
    TcpPunchResult res1 = engine1.Run(cfg);
    assert(!res1.connected && res1.fd == -1);
    assert(!res1.low_ttl_prewarmed);

    cfg.enable_low_ttl_prewarm = true;
    cfg.low_ttl_hops = 0;
    TcpPunchEngine engine2;
    TcpPunchResult res2 = engine2.Run(cfg);
    assert(!res2.connected && res2.fd == -1);
    assert(!res2.low_ttl_prewarmed);
  }

  // 3. Non-loopback target with enable_low_ttl_prewarm=true and low_ttl_hops=3
  //    executes low-TTL SYN prewarm cleanly when a route exists.
  {
    TcpPunchConfig cfg;
    cfg.offer = true;
    cfg.local_port = ReserveLoopbackPort();
    cfg.enable_listener = false;
    cfg.peer_endpoints = {{"198.51.100.200", 44444}};
    cfg.enable_low_ttl_prewarm = true;
    cfg.low_ttl_hops = 3;
    CopyProbeKeys(keys, cfg.keys);
    cfg.generation = gen;
    cfg.timeout_ms = 120;
    cfg.retry_interval_ms = 60;

    // Check whether host has a route to TEST-NET-2 so offline sandboxes don't flake.
    bool has_default_route = false;
    {
      int probe_fd = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
      if (probe_fd >= 0) {
        sockaddr_in dst{};
        dst.sin_family = AF_INET;
        dst.sin_port = htons(44444);
        inet_pton(AF_INET, "198.51.100.200", &dst.sin_addr);
        has_default_route =
            (::connect(probe_fd, reinterpret_cast<const sockaddr*>(&dst),
                       sizeof(dst)) == 0);
        CloseTcpPunchFd(probe_fd);
      }
    }

    TcpPunchEngine engine;
    TcpPunchResult res = engine.Run(cfg);
    assert(!res.connected && res.fd == -1);
    if (has_default_route) {
      assert(res.low_ttl_prewarmed);
    }
  }

  std::cout << "[PASS] TestLowTtlPrewarm" << std::endl;
}

void TestRstBackoffAndLinearWindowWraparound() {
  punch::Keys keys;
  punch::Id gen{};
  FillKeys(keys, gen);

  // C4: Closed port returns immediate ECONNREFUSED (simulating firewall RST).
  // Engine must apply 200-400ms jittered backoff instead of burning all 64
  // connect attempts in < 500ms!
  {
    const uint16_t closed_port = ReserveLoopbackPort();
    TcpPunchConfig cfg;
    cfg.offer = true;
    cfg.local_ip = "127.0.0.1";
    cfg.local_port = ReserveLoopbackPort();
    cfg.enable_listener = false;
    cfg.peer_endpoints = {{"127.0.0.1", closed_port}};
    CopyProbeKeys(keys, cfg.keys);
    cfg.generation = gen;
    cfg.timeout_ms = 650;
    cfg.retry_interval_ms = 10;
    cfg.max_connect_attempts = 64;

    TcpPunchEngine engine;
    const TcpPunchResult res = engine.Run(cfg);
    assert(!res.connected && res.fd == -1);
    assert(res.rst_backoffs >= 1);
    // With 200-400ms backoff over 650ms, attempts must be throttled (<= 6),
    // never burning all 64 retries!
    assert(res.connect_attempts >= 1 && res.connect_attempts <= 6);
  }

  // A3 + C4: Linear prediction window reaches up to k=10*step (window 48) and
  // wraps modularly across 65535 -> 1024.
  {
    const uint16_t actual_port = ReserveLoopbackPort();
    const int32_t step = 4;
    const uint16_t base_port = static_cast<uint16_t>(
        1024 + ((static_cast<int>(actual_port) - 1024 - 10 * step + 64512) %
                64512));

    const uint16_t offer_port = ReserveLoopbackPort();
    TcpPunchConfig cfg_ans;
    cfg_ans.offer = false;
    cfg_ans.local_ip = "127.0.0.1";
    cfg_ans.local_port = actual_port;
    cfg_ans.enable_listener = true;
    CopyProbeKeys(keys, cfg_ans.keys);
    cfg_ans.generation = gen;
    cfg_ans.timeout_ms = 4000;

    TcpPunchConfig cfg_off;
    cfg_off.offer = true;
    cfg_off.local_ip = "127.0.0.1";
    cfg_off.local_port = offer_port;
    cfg_off.enable_listener = false;
    cfg_off.peer_endpoints = {{"127.0.0.1", base_port}};
    cfg_off.peer_port_step = step;
    CopyProbeKeys(keys, cfg_off.keys);
    cfg_off.generation = gen;
    cfg_off.timeout_ms = 4000;
    cfg_off.retry_interval_ms = 20;

    TcpPunchEngine ans_engine, off_engine;
    std::promise<TcpPunchResult> ans_prom;
    auto ans_fut = ans_prom.get_future();
    assert(ans_engine.Start(cfg_ans, [&](TcpPunchResult r) {
      ans_prom.set_value(std::move(r));
    }));
    std::this_thread::sleep_for(std::chrono::milliseconds(30));

    TcpPunchResult off_res = off_engine.Run(cfg_off);
    TcpPunchResult ans_res = ans_fut.get();
    assert(off_res.connected && off_res.fd >= 0);
    assert(ans_res.connected && ans_res.fd >= 0);
    assert(off_res.remote_port == actual_port);
    CloseTcpPunchFd(off_res.fd);
    CloseTcpPunchFd(ans_res.fd);
  }

  std::cout << "[PASS] TestRstBackoffAndLinearWindowWraparound" << std::endl;
}

void TestTcpPunchSecurityTargetFiltering() {
  punch::Keys keys;
  punch::Id gen{};
  FillKeys(keys, gen);

  TcpPunchConfig cfg;
  cfg.offer = true;
  cfg.local_ip = "10.10.0.2";
  cfg.local_port = 0;
  cfg.enable_listener = false;
  cfg.peer_endpoints = {{"169.254.169.254", 80},
                        {"127.0.0.1", 80},
                        {"0.0.0.0", 80},
                        {"198.18.0.1", 80},
                        {"224.0.0.1", 80},
                        {"192.168.1.5", 80},
                        {"10.20.0.3", 80}};
  CopyProbeKeys(keys, cfg.keys);
  cfg.generation = gen;
  cfg.timeout_ms = 500;

  TcpPunchEngine engine;
  TcpPunchResult res = engine.Run(cfg);
  assert(!res.connected);
  assert(res.fd < 0);
  assert(res.connect_attempts == 0);
  assert(res.error == "no valid peer endpoints and listener disabled");

  std::cout << "[PASS] TestTcpPunchSecurityTargetFiltering" << std::endl;
}

}  // namespace

int main() {
  TestHandshakeAuth();
  TestLoopbackPeerToPeer();
  TestRogueScannerRejection();
  TestCancellationLatency();
  TestListenerPortInUseFallback();
  TestLibniceTcpPunchEndToEnd();
  TestAllowPeerIpWhitelistAndPromotePeer();
  TestStartDelayTimingAndCancellation();
  TestPeerPortStepPrediction();
  TestLowTtlPrewarm();
  TestRstBackoffAndLinearWindowWraparound();
  TestTcpPunchSecurityTargetFiltering();
  std::cout << "ALL TCP PUNCH & LIBNICE TESTS PASSED!" << std::endl;
  return 0;
}
