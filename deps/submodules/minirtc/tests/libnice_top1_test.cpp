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

#include <gio/gio.h>
#include <glib.h>
#include "nice/agent.h"
#include "nice/interfaces.h"
#include "nice/punch.h"

// Keep test assertions active regardless of NDEBUG.
#undef NDEBUG
#include <cassert>

namespace {

#ifdef _WIN32
using NativeSocket = SOCKET;
constexpr NativeSocket kInvalidSocket = INVALID_SOCKET;
void CloseSocket(NativeSocket s) { ::closesocket(s); }
#else
using NativeSocket = int;
constexpr NativeSocket kInvalidSocket = -1;
void CloseSocket(NativeSocket s) { ::close(s); }
#endif

NiceAddress MakeAddress(const char* ip, uint16_t port) {
  NiceAddress addr;
  nice_address_init(&addr);
  assert(nice_address_set_from_string(&addr, ip));
  nice_address_set_port(&addr, port);
  return addr;
}

std::vector<uint8_t> MakeValidPunchProbe(uint8_t tag) {
  std::vector<uint8_t> buf(80, 0);
  // Matches probe_shape() in agent/punch.c:
  // len == 80, magic 0xf3 0x4d 0x50 0x31, ver 1, kind 0x20|0x21, reserved 0, payload_hdr 20.
  buf[0] = 0xf3;
  buf[1] = 0x4d;
  buf[2] = 0x50;
  buf[3] = 0x31;
  buf[4] = 1;
  buf[5] = 0x20;
  buf[6] = 0;
  buf[7] = 20;
  buf[8] = tag;
  return buf;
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
  bool gathering_done = false;
  std::vector<EmittedCandidate> emitted_candidates;

  explicit MainContextPeer(bool controlling,
                           const char* stun_server = nullptr,
                           guint stun_port = 0,
                           bool force_relay = false,
                           bool ice_udp = true) {
    ctx = g_main_context_new();
    loop = g_main_loop_new(ctx, FALSE);
    thread = std::thread([this]() {
      g_main_context_push_thread_default(ctx);
      g_main_loop_run(loop);
      g_main_context_pop_thread_default(ctx);
    });
    Invoke([this, controlling, stun_server, stun_port, force_relay, ice_udp]() {
      agent = static_cast<NiceAgent*>(g_object_new(
          NICE_TYPE_AGENT,
          "main-context", ctx,
          "compatibility", NICE_COMPATIBILITY_RFC5245,
          "controlling-mode", controlling ? TRUE : FALSE,
          "nomination-mode", NICE_NOMINATION_MODE_REGULAR,
          "relay-upgrade-timeout", 15000,
          "support-renomination", TRUE,
          "force-relay", force_relay ? TRUE : FALSE,
          "ice-udp", ice_udp ? TRUE : FALSE,
          "upnp", FALSE,
          nullptr));
      if (stun_server && stun_server[0] != '\0') {
        g_object_set(G_OBJECT(agent),
                     "stun-server", stun_server,
                     "stun-server-port", stun_port,
                     nullptr);
      }
      g_signal_connect(G_OBJECT(agent), "component-state-changed",
                       G_CALLBACK(&MainContextPeer::OnStateChanged), this);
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

  bool WaitGatheringDone(int timeout_ms) {
    std::unique_lock<std::mutex> lk(mu);
    return cv.wait_for(lk, std::chrono::milliseconds(timeout_ms),
                       [&]() { return gathering_done; });
  }

  bool WaitForCandidate(const std::function<bool(const EmittedCandidate&)>& pred,
                        int timeout_ms) {
    std::unique_lock<std::mutex> lk(mu);
    return cv.wait_for(lk, std::chrono::milliseconds(timeout_ms), [&]() {
      for (const auto& c : emitted_candidates) {
        if (pred(c)) return true;
      }
      return false;
    });
  }

  static void OnStateChanged(NiceAgent*, guint, guint, guint st, gpointer data) {
    auto* self = static_cast<MainContextPeer*>(data);
    {
      std::lock_guard<std::mutex> lk(self->mu);
      self->state = static_cast<NiceComponentState>(st);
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

  static void OnRecv(NiceAgent*, guint, guint, guint, gchar*, gpointer) {}
};

// Find the OS socket fd inside a NiceAgent component bound to a specific port.
NativeSocket FindAgentSocketFdByPort(NiceAgent* agent, guint stream_id,
                                     guint component_id, uint16_t port,
                                     int expected_family) {
  GPtrArray* socks = nice_agent_get_sockets(agent, stream_id, component_id);
  assert(socks != nullptr);
  NativeSocket found = kInvalidSocket;
  for (guint i = 0; i < socks->len; ++i) {
    auto* gsock = static_cast<GSocket*>(g_ptr_array_index(socks, i));
    if (!gsock) continue;
    NativeSocket fd = static_cast<NativeSocket>(g_socket_get_fd(gsock));
    sockaddr_storage ss{};
    socklen_t sslen = sizeof(ss);
    if (::getsockname(fd, reinterpret_cast<sockaddr*>(&ss), &sslen) != 0)
      continue;
    if (ss.ss_family != expected_family) continue;
    uint16_t bound_port = 0;
    if (ss.ss_family == AF_INET) {
      bound_port = ntohs(reinterpret_cast<sockaddr_in*>(&ss)->sin_port);
    } else if (ss.ss_family == AF_INET6) {
      bound_port = ntohs(reinterpret_cast<sockaddr_in6*>(&ss)->sin6_port);
    }
    if (bound_port == port) {
      found = fd;
      break;
    }
  }
  g_ptr_array_unref(socks);
  return found;
}

int QuerySocketTtlV4(NativeSocket fd) {
#ifdef _WIN32
  DWORD ttl = 0;
  int len = sizeof(ttl);
  assert(::getsockopt(fd, IPPROTO_IP, IP_TTL, reinterpret_cast<char*>(&ttl), &len) == 0);
  return static_cast<int>(ttl);
#else
  int ttl = 0;
  socklen_t len = sizeof(ttl);
  assert(::getsockopt(fd, IPPROTO_IP, IP_TTL, &ttl, &len) == 0);
  return ttl;
#endif
}

int QuerySocketHopsV6(NativeSocket fd) {
#ifdef _WIN32
  DWORD hops = 0;
  int len = sizeof(hops);
  assert(::getsockopt(fd, IPPROTO_IPV6, IPV6_UNICAST_HOPS,
                      reinterpret_cast<char*>(&hops), &len) == 0);
  return static_cast<int>(hops);
#else
  int hops = 0;
  socklen_t len = sizeof(hops);
  assert(::getsockopt(fd, IPPROTO_IPV6, IPV6_UNICAST_HOPS, &hops, &len) == 0);
  return hops;
#endif
}

#ifndef _WIN32
// Receive a single UDP packet and optionally extract its received IPv4 TTL or
// IPv6 hop limit from ancillary data (returns -1 if cmsg not present).
ssize_t RecvUdpWithTtl(int rx_fd, std::vector<uint8_t>& out_buf,
                       int* out_wire_ttl) {
  out_buf.assign(256, 0);
  if (out_wire_ttl) *out_wire_ttl = -1;

  iovec iov{};
  iov.iov_base = out_buf.data();
  iov.iov_len = out_buf.size();

  alignas(struct cmsghdr) char cbuf[128];
  std::memset(cbuf, 0, sizeof(cbuf));

  msghdr msg{};
  msg.msg_iov = &iov;
  msg.msg_iovlen = 1;
  msg.msg_control = cbuf;
  msg.msg_controllen = sizeof(cbuf);

  ssize_t n = ::recvmsg(rx_fd, &msg, 0);
  if (n < 0) return n;
  out_buf.resize(static_cast<size_t>(n));

  if (out_wire_ttl) {
    for (cmsghdr* cmsg = CMSG_FIRSTHDR(&msg); cmsg != nullptr;
         cmsg = CMSG_NXTHDR(&msg, cmsg)) {
      if (cmsg->cmsg_level == IPPROTO_IP &&
          (cmsg->cmsg_type == IP_TTL
#ifdef IP_RECVTTL
           || cmsg->cmsg_type == IP_RECVTTL
#endif
          )) {
        if (cmsg->cmsg_len >= CMSG_LEN(sizeof(int))) {
          int val = 0;
          std::memcpy(&val, CMSG_DATA(cmsg), sizeof(int));
          *out_wire_ttl = val;
        } else if (cmsg->cmsg_len >= CMSG_LEN(sizeof(uint8_t))) {
          uint8_t val = 0;
          std::memcpy(&val, CMSG_DATA(cmsg), sizeof(uint8_t));
          *out_wire_ttl = static_cast<int>(val);
        }
      } else if (cmsg->cmsg_level == IPPROTO_IPV6 &&
                 cmsg->cmsg_type == IPV6_HOPLIMIT) {
        if (cmsg->cmsg_len >= CMSG_LEN(sizeof(int))) {
          int val = 0;
          std::memcpy(&val, CMSG_DATA(cmsg), sizeof(int));
          *out_wire_ttl = val;
        }
      }
    }
  }
  return n;
}
#endif

void TestPunchV2Abi5() {
  static_assert(NICE_PUNCH_V2_ABI == 5, "NICE_PUNCH_V2_ABI must be 5");
  assert(nice_agent_punch_get_v1_abi() == 2u);
  assert(nice_agent_punch_get_v2_abi() == 5u);
  std::cout << "[PASS] TestPunchV2Abi5" << std::endl;
}

void TestPunchSendTtlIpv4() {
  MainContextPeer peer(true);

  NiceAddress local_base{};
  peer.Invoke([&]() {
    NiceAddress lo = MakeAddress("127.0.0.1", 0);
    assert(nice_agent_add_local_address(peer.agent, &lo));
    assert(nice_agent_gather_candidates(peer.agent, peer.stream_id));
  });
  assert(peer.WaitGatheringDone(5000));

  peer.Invoke([&]() {
    GSList* cands = nice_agent_get_local_candidates(peer.agent, peer.stream_id, 1);
    assert(cands != nullptr);
    auto* hc = static_cast<NiceCandidate*>(cands->data);
    local_base = hc->addr;
    g_slist_free_full(cands, reinterpret_cast<GDestroyNotify>(nice_candidate_free));
  });
  assert(nice_address_get_port(&local_base) > 0);

  // Create UDP receiver on 127.0.0.1:0 with IP_RECVTTL enabled.
  NativeSocket rx_fd = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  assert(rx_fd != kInvalidSocket);
#ifndef _WIN32
  timeval tv{};
  tv.tv_sec = 2;
  tv.tv_usec = 0;
  assert(::setsockopt(rx_fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) == 0);
#ifdef IP_RECVTTL
  int one = 1;
  (void)::setsockopt(rx_fd, IPPROTO_IP, IP_RECVTTL, &one, sizeof(one));
#endif
#endif
  sockaddr_in rx_sa{};
  rx_sa.sin_family = AF_INET;
  rx_sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  rx_sa.sin_port = 0;
  assert(::bind(rx_fd, reinterpret_cast<const sockaddr*>(&rx_sa), sizeof(rx_sa)) == 0);
  socklen_t rx_len = sizeof(rx_sa);
  assert(::getsockname(rx_fd, reinterpret_cast<sockaddr*>(&rx_sa), &rx_len) == 0);
  const uint16_t rx_port = ntohs(rx_sa.sin_port);
  const NiceAddress rx_addr = MakeAddress("127.0.0.1", rx_port);

  constexpr guint64 kGen = 42;
  guint64 handle = 0;
  NiceAddress bound{};
  nice_address_init(&bound);

  int orig_ttl = 0;
  int ttl_after_low = 0;
  int ttl_after_zero = 0;
  int ttl_after_high = 0;

  peer.Invoke([&]() {
    const gint64 deadline = g_get_monotonic_time() + 30 * G_USEC_PER_SEC;
    assert(nice_agent_punch_set_standalone(peer.agent, peer.stream_id, 1,
                                           TRUE, deadline));
    handle = nice_agent_punch_open_v1(peer.agent, peer.stream_id, 1, kGen,
                                      &local_base, TRUE, &bound);
    assert(handle != 0);
    assert(nice_address_get_port(&bound) > 0);

    NativeSocket punch_fd = FindAgentSocketFdByPort(
        peer.agent, peer.stream_id, 1,
        static_cast<uint16_t>(nice_address_get_port(&bound)), AF_INET);
    assert(punch_fd != kInvalidSocket);

    orig_ttl = QuerySocketTtlV4(punch_fd);
    assert(orig_ttl >= 32);

    // 1) Low TTL (ttl=3) send: must succeed AND restore original TTL immediately.
    const auto probe1 = MakeValidPunchProbe(0x11);
    const gint rc1 = nice_agent_punch_send_ttl(
        peer.agent, peer.stream_id, 1, kGen, handle, &rx_addr,
        probe1.data(), probe1.size(), 3);
    assert(rc1 == 80);
    ttl_after_low = QuerySocketTtlV4(punch_fd);
    assert(ttl_after_low == orig_ttl);
    assert(ttl_after_low >= 32);

    // 2) ttl=0 sends normally without disturbing socket TTL.
    const auto probe2 = MakeValidPunchProbe(0x22);
    const gint rc2 = nice_agent_punch_send_ttl(
        peer.agent, peer.stream_id, 1, kGen, handle, &rx_addr,
        probe2.data(), probe2.size(), 0);
    assert(rc2 == 80);
    ttl_after_zero = QuerySocketTtlV4(punch_fd);
    assert(ttl_after_zero == orig_ttl);
    assert(ttl_after_zero >= 32);

    // 3) ttl > 255 sends normally without disturbing socket TTL.
    const auto probe3 = MakeValidPunchProbe(0x33);
    const gint rc3 = nice_agent_punch_send_ttl(
        peer.agent, peer.stream_id, 1, kGen, handle, &rx_addr,
        probe3.data(), probe3.size(), 300);
    assert(rc3 == 80);
    ttl_after_high = QuerySocketTtlV4(punch_fd);
    assert(ttl_after_high == orig_ttl);

    // 4) Invalid probe shape / bad handle must return -1 and preserve TTL.
    std::vector<uint8_t> bad_probe(16, 0xaa);
    assert(nice_agent_punch_send_ttl(peer.agent, peer.stream_id, 1, kGen,
                                     handle, &rx_addr, bad_probe.data(),
                                     bad_probe.size(), 2) == -1);
    assert(nice_agent_punch_send_ttl(peer.agent, peer.stream_id, 1, kGen,
                                     handle + 9999, &rx_addr, probe1.data(),
                                     probe1.size(), 2) == -1);
    assert(QuerySocketTtlV4(punch_fd) == orig_ttl);
  });

#ifndef _WIN32
  std::vector<uint8_t> pkt;
  int wire_ttl = -1;

  // Verify packet 1 arrived with IP TTL == 3.
  assert(RecvUdpWithTtl(rx_fd, pkt, &wire_ttl) == 80);
  assert(pkt[8] == 0x11);
  if (wire_ttl > 0) {
    assert(wire_ttl == 3);
  }

  // Verify packet 2 arrived with normal restored TTL (>= 32).
  assert(RecvUdpWithTtl(rx_fd, pkt, &wire_ttl) == 80);
  assert(pkt[8] == 0x22);
  if (wire_ttl > 0) {
    assert(wire_ttl >= 32);
  }

  // Verify packet 3 arrived with normal restored TTL (>= 32).
  assert(RecvUdpWithTtl(rx_fd, pkt, &wire_ttl) == 80);
  assert(pkt[8] == 0x33);
  if (wire_ttl > 0) {
    assert(wire_ttl >= 32);
  }
#endif

  peer.Invoke([&]() {
    nice_agent_punch_stop(peer.agent, peer.stream_id, 1, kGen, TRUE);
  });
  CloseSocket(rx_fd);
  std::cout << "[PASS] TestPunchSendTtlIpv4 (orig_ttl=" << orig_ttl
            << ", restored=" << ttl_after_low << ")" << std::endl;
}

void TestPunchSendTtlIpv6() {
  // Probe whether IPv6 loopback is available in this runtime environment.
  NativeSocket rx_fd = ::socket(AF_INET6, SOCK_DGRAM, IPPROTO_UDP);
  if (rx_fd == kInvalidSocket) {
    std::cout << "[SKIP] TestPunchSendTtlIpv6 (IPv6 socket unavailable)" << std::endl;
    return;
  }
  sockaddr_in6 rx_sa{};
  rx_sa.sin6_family = AF_INET6;
  rx_sa.sin6_addr = in6addr_loopback;
  rx_sa.sin6_port = 0;
  if (::bind(rx_fd, reinterpret_cast<const sockaddr*>(&rx_sa), sizeof(rx_sa)) != 0) {
    CloseSocket(rx_fd);
    std::cout << "[SKIP] TestPunchSendTtlIpv6 (IPv6 loopback bind unavailable)" << std::endl;
    return;
  }
#ifndef _WIN32
  timeval tv{};
  tv.tv_sec = 2;
  tv.tv_usec = 0;
  assert(::setsockopt(rx_fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) == 0);
#ifdef IPV6_RECVHOPLIMIT
  int one = 1;
  (void)::setsockopt(rx_fd, IPPROTO_IPV6, IPV6_RECVHOPLIMIT, &one, sizeof(one));
#endif
#endif
  socklen_t rx_len = sizeof(rx_sa);
  assert(::getsockname(rx_fd, reinterpret_cast<sockaddr*>(&rx_sa), &rx_len) == 0);
  const NiceAddress rx_addr = MakeAddress("::1", ntohs(rx_sa.sin6_port));

  MainContextPeer peer(true);
  NiceAddress local_base{};
  peer.Invoke([&]() {
    NiceAddress lo6 = MakeAddress("::1", 0);
    assert(nice_agent_add_local_address(peer.agent, &lo6));
    assert(nice_agent_gather_candidates(peer.agent, peer.stream_id));
  });
  assert(peer.WaitGatheringDone(5000));

  peer.Invoke([&]() {
    GSList* cands = nice_agent_get_local_candidates(peer.agent, peer.stream_id, 1);
    assert(cands != nullptr);
    local_base = static_cast<NiceCandidate*>(cands->data)->addr;
    g_slist_free_full(cands, reinterpret_cast<GDestroyNotify>(nice_candidate_free));
  });

  constexpr guint64 kGen = 43;
  guint64 handle = 0;
  NiceAddress bound{};
  nice_address_init(&bound);
  int orig_hops = 0;
  int after_hops = 0;

  peer.Invoke([&]() {
    const gint64 deadline = g_get_monotonic_time() + 30 * G_USEC_PER_SEC;
    assert(nice_agent_punch_set_standalone(peer.agent, peer.stream_id, 1,
                                           TRUE, deadline));
    handle = nice_agent_punch_open_v1(peer.agent, peer.stream_id, 1, kGen,
                                      &local_base, TRUE, &bound);
    assert(handle != 0);

    NativeSocket punch_fd = FindAgentSocketFdByPort(
        peer.agent, peer.stream_id, 1,
        static_cast<uint16_t>(nice_address_get_port(&bound)), AF_INET6);
    assert(punch_fd != kInvalidSocket);

    orig_hops = QuerySocketHopsV6(punch_fd);
    const auto probe1 = MakeValidPunchProbe(0x61);
    assert(nice_agent_punch_send_ttl(peer.agent, peer.stream_id, 1, kGen,
                                     handle, &rx_addr, probe1.data(),
                                     probe1.size(), 3) == 80);
    after_hops = QuerySocketHopsV6(punch_fd);
    assert(after_hops == orig_hops || after_hops >= 32);
    assert(after_hops != 3);

    const auto probe2 = MakeValidPunchProbe(0x62);
    assert(nice_agent_punch_send_ttl(peer.agent, peer.stream_id, 1, kGen,
                                     handle, &rx_addr, probe2.data(),
                                     probe2.size(), 0) == 80);
    assert(QuerySocketHopsV6(punch_fd) == after_hops);
  });

#ifndef _WIN32
  std::vector<uint8_t> pkt;
  int wire_hops = -1;
  assert(RecvUdpWithTtl(rx_fd, pkt, &wire_hops) == 80);
  assert(pkt[8] == 0x61);
  if (wire_hops > 0) {
    assert(wire_hops == 3);
  }
  assert(RecvUdpWithTtl(rx_fd, pkt, &wire_hops) == 80);
  assert(pkt[8] == 0x62);
  if (wire_hops > 0) {
    assert(wire_hops >= 32);
  }
#endif

  peer.Invoke([&]() {
    nice_agent_punch_stop(peer.agent, peer.stream_id, 1, kGen, TRUE);
  });
  CloseSocket(rx_fd);
  std::cout << "[PASS] TestPunchSendTtlIpv6 (orig_hops=" << orig_hops
            << ", restored=" << after_hops << ")" << std::endl;
}

void TestRefreshLocalInterfacesAlreadyGathered() {
  MainContextPeer peer(true);
  peer.Invoke([&]() {
    assert(nice_agent_gather_candidates(peer.agent, peer.stream_id));
  });
  assert(peer.WaitGatheringDone(5000));

  guint added1 = 99;
  guint added2 = 99;
  peer.Invoke([&]() {
    added1 = nice_agent_refresh_local_interfaces(peer.agent, peer.stream_id, 1);
    added2 = nice_agent_refresh_local_interfaces(peer.agent, peer.stream_id, 1);
    // Invalid stream/component guards must safely return 0.
    assert(nice_agent_refresh_local_interfaces(peer.agent, 9999, 1) == 0);
    assert(nice_agent_refresh_local_interfaces(peer.agent, peer.stream_id, 9) == 0);
  });
  assert(added1 == 0);
  assert(added2 == 0);
  std::cout << "[PASS] TestRefreshLocalInterfacesAlreadyGathered" << std::endl;
}

// Lightweight local mock RFC 5389 STUN responder for verifying automatic
// hotplug srflx discovery.
class MockStunServer {
 public:
  bool Start(const std::string& bind_ip) {
    fd_ = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (fd_ == kInvalidSocket) return false;
#ifndef _WIN32
    timeval tv{};
    tv.tv_sec = 0;
    tv.tv_usec = 100000;
    ::setsockopt(fd_, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
#endif
    sockaddr_in sa{};
    sa.sin_family = AF_INET;
    if (::inet_pton(AF_INET, bind_ip.c_str(), &sa.sin_addr) != 1) {
      CloseSocket(fd_);
      fd_ = kInvalidSocket;
      return false;
    }
    sa.sin_port = 0;
    if (::bind(fd_, reinterpret_cast<const sockaddr*>(&sa), sizeof(sa)) != 0) {
      CloseSocket(fd_);
      fd_ = kInvalidSocket;
      return false;
    }
    socklen_t len = sizeof(sa);
    if (::getsockname(fd_, reinterpret_cast<sockaddr*>(&sa), &len) != 0) {
      CloseSocket(fd_);
      fd_ = kInvalidSocket;
      return false;
    }
    port_ = ntohs(sa.sin_port);
    running_.store(true);
    thread_ = std::thread([this]() { Run(); });
    return true;
  }

  ~MockStunServer() {
    running_.store(false);
    if (thread_.joinable()) thread_.join();
    if (fd_ != kInvalidSocket) CloseSocket(fd_);
  }

  uint16_t port() const { return port_; }
  int requests_served() const { return requests_served_.load(); }
  int hotplug_requests_served() const { return hotplug_requests_served_.load(); }

 private:
  void Run() {
    uint8_t req[512];
    while (running_.load()) {
      sockaddr_in from{};
      socklen_t from_len = sizeof(from);
      auto n = ::recvfrom(fd_, reinterpret_cast<char*>(req), sizeof(req), 0,
                          reinterpret_cast<sockaddr*>(&from), &from_len);
      if (n < 20) continue;
      // RFC 5389 Binding Request: type 0x0001, magic cookie 0x2112A442.
      if (req[0] != 0x00 || req[1] != 0x01) continue;
      if (req[4] != 0x21 || req[5] != 0x12 || req[6] != 0xa4 || req[7] != 0x42)
        continue;

      // Build RFC 5389 Binding Success Response (0x0101) with XOR-MAPPED-ADDRESS.
      // Return a distinct public mapping for non-loopback hotplug sockets so
      // libnice does not deduplicate against the initial loopback mapping.
      const bool from_loopback =
          (ntohl(from.sin_addr.s_addr) & 0xff000000u) == 0x7f000000u;
      const uint16_t mapped_port = from_loopback ? 54321u : 54322u;
      const uint32_t mapped_ip = from_loopback
          ? ((203u << 24) | (0u << 16) | (113u << 8) | 77u)
          : ((203u << 24) | (0u << 16) | (113u << 8) | 88u);

      uint8_t resp[32];
      std::memset(resp, 0, sizeof(resp));
      resp[0] = 0x01;
      resp[1] = 0x01;
      resp[2] = 0x00;
      resp[3] = 12;  // attribute length: 4-byte header + 8-byte IPv4 XOR-MAPPED-ADDRESS
      std::memcpy(resp + 4, req + 4, 16);  // magic cookie + 12-byte transaction ID

      // Attribute: XOR-MAPPED-ADDRESS (0x0020), len 8
      resp[20] = 0x00;
      resp[21] = 0x20;
      resp[22] = 0x00;
      resp[23] = 0x08;
      resp[24] = 0x00;
      resp[25] = 0x01;  // IPv4 family
      const uint16_t xport = static_cast<uint16_t>(mapped_port ^ 0x2112u);
      resp[26] = static_cast<uint8_t>((xport >> 8) & 0xff);
      resp[27] = static_cast<uint8_t>(xport & 0xff);
      const uint32_t xip = mapped_ip ^ 0x2112a442u;
      resp[28] = static_cast<uint8_t>((xip >> 24) & 0xff);
      resp[29] = static_cast<uint8_t>((xip >> 16) & 0xff);
      resp[30] = static_cast<uint8_t>((xip >> 8) & 0xff);
      resp[31] = static_cast<uint8_t>(xip & 0xff);

      ::sendto(fd_, reinterpret_cast<const char*>(resp), sizeof(resp), 0,
               reinterpret_cast<const sockaddr*>(&from), from_len);
      if (!from_loopback) {
        hotplug_requests_served_.fetch_add(1);
      }
      requests_served_.fetch_add(1);
    }
  }

  NativeSocket fd_ = kInvalidSocket;
  uint16_t port_ = 0;
  std::atomic<bool> running_{false};
  std::atomic<int> requests_served_{0};
  std::atomic<int> hotplug_requests_served_{0};
  std::thread thread_;
};

void TestRefreshLocalInterfacesHotplugAndGuards() {
  // Inspect eligible non-loopback, non-linklocal OS IPs.
  std::vector<std::string> eligible_ips;
  std::string first_ipv4;
  GList* os_ips = nice_interfaces_get_local_ips(FALSE);
  for (GList* it = os_ips; it != nullptr; it = it->next) {
    const char* s = static_cast<const char*>(it->data);
    if (!s || !*s) continue;
    NiceAddress a;
    nice_address_init(&a);
    if (!nice_address_set_from_string(&a, s)) continue;
    const int ver = nice_address_ip_version(&a);
    if (ver != 4 && ver != 6) continue;
    if (nice_address_is_linklocal(&a)) continue;
    if (ver == 4 && (ntohl(a.s.ip4.sin_addr.s_addr) & 0xff000000u) == 0x7f000000u)
      continue;
    if (ver == 6 && IN6_IS_ADDR_LOOPBACK(&a.s.ip6.sin6_addr)) continue;
    eligible_ips.emplace_back(s);
    if (ver == 4 && first_ipv4.empty()) first_ipv4 = s;
  }
  g_list_free_full(os_ips, g_free);
  assert(!eligible_ips.empty());

  MockStunServer stun_srv;
  bool has_mock_stun = false;
  if (!first_ipv4.empty()) {
    has_mock_stun = stun_srv.Start(first_ipv4);
  }

  // Gather with ONLY 127.0.0.1 initially so real OS interfaces appear as
  // newly hotplugged NICs when nice_agent_refresh_local_interfaces() is called.
  MainContextPeer peer(true,
                       has_mock_stun ? first_ipv4.c_str() : nullptr,
                       has_mock_stun ? stun_srv.port() : 0);
  peer.Invoke([&]() {
    NiceAddress lo = MakeAddress("127.0.0.1", 0);
    assert(nice_agent_add_local_address(peer.agent, &lo));
    assert(nice_agent_gather_candidates(peer.agent, peer.stream_id));
  });
  assert(peer.WaitGatheringDone(5000));

  // Add a remote direct UDP candidate to exercise pair creation & scheduling.
  peer.Invoke([&]() {
    assert(nice_agent_set_remote_credentials(peer.agent, peer.stream_id,
                                             "remufrag", "rempassword123456789012"));
    NiceCandidate* rc = nice_candidate_new(NICE_CANDIDATE_TYPE_HOST);
    rc->stream_id = peer.stream_id;
    rc->component_id = 1;
    rc->transport = NICE_CANDIDATE_TRANSPORT_UDP;
    rc->addr = MakeAddress("198.51.100.10", 40000);
    rc->base_addr = rc->addr;
    rc->priority = 2130706431u;
    g_strlcpy(rc->foundation, "rem1", NICE_CANDIDATE_MAX_FOUNDATION);
    GSList* list = g_slist_append(nullptr, rc);
    assert(nice_agent_set_remote_candidates(peer.agent, peer.stream_id, 1, list) == 1);
    g_slist_free_full(list, reinterpret_cast<GDestroyNotify>(nice_candidate_free));
  });

  // Clear previously recorded emissions before hotplug refresh.
  {
    std::lock_guard<std::mutex> lk(peer.mu);
    peer.emitted_candidates.clear();
  }

  guint added = 0;
  peer.Invoke([&]() {
    added = nice_agent_refresh_local_interfaces(peer.agent, peer.stream_id, 1);
  });
  const guint expected_first =
      eligible_ips.size() > 4 ? 4u : static_cast<guint>(eligible_ips.size());
  assert(added >= 1 && added <= expected_first);

  // Verify hotplug host candidates were emitted with "hotplug-" foundation.
  const bool saw_hotplug = peer.WaitForCandidate(
      [](const EmittedCandidate& c) {
        return c.type == NICE_CANDIDATE_TYPE_HOST &&
               c.transport == NICE_CANDIDATE_TRANSPORT_UDP &&
               c.foundation.rfind("hotplug-", 0) == 0 &&
               nice_address_get_port(&c.addr) > 0 &&
               c.has_username && c.has_password;
      },
      2000);
  assert(saw_hotplug);

  // If all eligible interfaces fit in the 4-per-call cap, an immediate second
  // refresh must return 0 (idempotent).
  if (eligible_ips.size() <= 4) {
    guint added_second = 99;
    peer.Invoke([&]() {
      added_second = nice_agent_refresh_local_interfaces(peer.agent, peer.stream_id, 1);
    });
    assert(added_second == 0);
  }

  // If mock STUN was bound to the discovered IPv4 interface, verify automatic
  // STUN srflx discovery fired on the hotplugged socket and emitted srflx.
  if (has_mock_stun) {
    const NiceAddress expected_srflx = MakeAddress("203.0.113.88", 54322);
    const NiceAddress hotplug_v4 = MakeAddress(first_ipv4.c_str(), 0);
    const bool saw_srflx = peer.WaitForCandidate(
        [&](const EmittedCandidate& c) {
          return c.type == NICE_CANDIDATE_TYPE_SERVER_REFLEXIVE &&
                 c.transport == NICE_CANDIDATE_TRANSPORT_UDP &&
                 nice_address_equal(&c.addr, &expected_srflx) &&
                 nice_address_equal_no_port(&c.base_addr, &hotplug_v4);
        },
        3000);
    assert(saw_srflx);
    assert(stun_srv.hotplug_requests_served() >= 1);
  }

  // Verify force-relay and ice-udp=FALSE guards return 0 without adding anything.
  {
    MainContextPeer relay_only(true, nullptr, 0, /*force_relay=*/true, /*ice_udp=*/true);
    guint relay_added = 99;
    relay_only.Invoke([&]() {
      relay_added = nice_agent_refresh_local_interfaces(relay_only.agent,
                                                        relay_only.stream_id, 1);
    });
    assert(relay_added == 0);
  }
  {
    MainContextPeer no_udp(true, nullptr, 0, /*force_relay=*/false, /*ice_udp=*/false);
    guint no_udp_added = 99;
    no_udp.Invoke([&]() {
      no_udp_added = nice_agent_refresh_local_interfaces(no_udp.agent,
                                                         no_udp.stream_id, 1);
    });
    assert(no_udp_added == 0);
  }

  std::cout << "[PASS] TestRefreshLocalInterfacesHotplugAndGuards (added=" << added
            << ", mock_stun_served=" << stun_srv.requests_served() << ")" << std::endl;
}

void TestRfc2544BenchmarkFilterAndResetHook() {
#ifndef NICE_AGENT_HAS_RESET_DIRECT_RECHECK
#error "NICE_AGENT_HAS_RESET_DIRECT_RECHECK must be defined"
#endif
  // Verify nice_interfaces_get_local_ips(FALSE) never leaks RFC 2544 198.18.0.0/15
  // synthetic proxy TUN addresses when virtual-interface filtering is active.
  GList* os_ips = nice_interfaces_get_local_ips(FALSE);
  for (GList* it = os_ips; it != nullptr; it = it->next) {
    const char* s = static_cast<const char*>(it->data);
    if (!s || !*s) continue;
    NiceAddress a;
    nice_address_init(&a);
    if (!nice_address_set_from_string(&a, s)) continue;
    if (nice_address_ip_version(&a) == 4) {
      const uint32_t ip = ntohl(a.s.ip4.sin_addr.s_addr);
      assert((ip & 0xfffe0000u) != 0xc6120000u);
    }
  }
  g_list_free_full(os_ips, g_free);

  // Verify nice_agent_reset_direct_recheck safely accepts valid & invalid streams.
  MainContextPeer peer(true);
  nice_agent_reset_direct_recheck(peer.agent, peer.stream_id);
  nice_agent_reset_direct_recheck(peer.agent, 99999);
  std::cout << "[PASS] TestRfc2544BenchmarkFilterAndResetHook" << std::endl;
}

}  // namespace

int main() {
  TestPunchV2Abi5();
  TestPunchSendTtlIpv4();
  TestPunchSendTtlIpv6();
  TestRefreshLocalInterfacesAlreadyGathered();
  TestRefreshLocalInterfacesHotplugAndGuards();
  TestRfc2544BenchmarkFilterAndResetHook();
  std::cout << "ALL libnice_top1_test PASSED" << std::endl;
  return 0;
}
