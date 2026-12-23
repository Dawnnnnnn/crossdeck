/*
 * @Author: DI JUNKUN
 * @Date: 2026-12-16
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstring>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "ice_agent.h"
#include "stun_probe.h"

namespace {

using namespace minirtc;

void WriteBe16(uint8_t* dst, uint16_t v) {
  dst[0] = static_cast<uint8_t>((v >> 8) & 0xFFu);
  dst[1] = static_cast<uint8_t>(v & 0xFFu);
}

void WriteBe32(uint8_t* dst, uint32_t v) {
  dst[0] = static_cast<uint8_t>((v >> 24) & 0xFFu);
  dst[1] = static_cast<uint8_t>((v >> 16) & 0xFFu);
  dst[2] = static_cast<uint8_t>((v >> 8) & 0xFFu);
  dst[3] = static_cast<uint8_t>(v & 0xFFu);
}

uint16_t ReadBe16(const uint8_t* src) {
  return static_cast<uint16_t>((static_cast<uint16_t>(src[0]) << 8) |
                               static_cast<uint16_t>(src[1]));
}

uint32_t ReadBe32(const uint8_t* src) {
  return (static_cast<uint32_t>(src[0]) << 24) |
         (static_cast<uint32_t>(src[1]) << 16) |
         (static_cast<uint32_t>(src[2]) << 8) |
         static_cast<uint32_t>(src[3]);
}

std::vector<uint8_t> BuildMockStunResponse(
    const std::array<uint8_t, 12>& tx_id, const std::string& ip, uint16_t port,
    bool use_xor = true, bool include_software_attr = false,
    const std::string& other_ip = {}, uint16_t other_port = 0) {
  constexpr uint32_t kCookie = 0x2112A442u;
  std::vector<uint8_t> attrs;

  if (include_software_attr) {
    // 5-byte value "mock!" padded to 8 bytes to test 4-byte TLV padding.
    const char* sw = "mock!";
    attrs.push_back(0x80);
    attrs.push_back(0x22);  // SOFTWARE
    attrs.push_back(0x00);
    attrs.push_back(0x05);
    for (int i = 0; i < 5; ++i) attrs.push_back(static_cast<uint8_t>(sw[i]));
    attrs.push_back(0x00);
    attrs.push_back(0x00);
    attrs.push_back(0x00);
  }

  in_addr v4{};
  in6_addr v6{};
  const uint16_t attr_type = use_xor ? 0x0020u : 0x0001u;
  if (inet_pton(AF_INET, ip.c_str(), &v4) == 1) {
    uint8_t attr[12] = {};
    WriteBe16(attr + 0, attr_type);
    WriteBe16(attr + 2, 8u);
    attr[4] = 0;
    attr[5] = 0x01u;
    const uint16_t enc_port =
        use_xor ? static_cast<uint16_t>(port ^ 0x2112u) : port;
    WriteBe16(attr + 6, enc_port);
    uint8_t raw[4] = {};
    std::memcpy(raw, &v4, 4);
    const uint8_t cookie_bytes[4] = {0x21, 0x12, 0xA4, 0x42};
    for (size_t i = 0; i < 4; ++i) {
      attr[8 + i] = use_xor ? static_cast<uint8_t>(raw[i] ^ cookie_bytes[i])
                            : raw[i];
    }
    attrs.insert(attrs.end(), attr, attr + sizeof(attr));
  } else if (inet_pton(AF_INET6, ip.c_str(), &v6) == 1) {
    uint8_t attr[24] = {};
    WriteBe16(attr + 0, attr_type);
    WriteBe16(attr + 2, 20u);
    attr[4] = 0;
    attr[5] = 0x02u;
    const uint16_t enc_port =
        use_xor ? static_cast<uint16_t>(port ^ 0x2112u) : port;
    WriteBe16(attr + 6, enc_port);
    uint8_t raw[16] = {};
    std::memcpy(raw, &v6, 16);
    uint8_t mask[16] = {0x21, 0x12, 0xA4, 0x42};
    std::memcpy(mask + 4, tx_id.data(), 12);
    for (size_t i = 0; i < 16; ++i) {
      attr[8 + i] = use_xor ? static_cast<uint8_t>(raw[i] ^ mask[i]) : raw[i];
    }
    attrs.insert(attrs.end(), attr, attr + sizeof(attr));
  } else {
    assert(false && "invalid mock IP");
  }

  if (!other_ip.empty() && other_port != 0) {
    in_addr ov4{};
    if (inet_pton(AF_INET, other_ip.c_str(), &ov4) == 1) {
      uint8_t oattr[12] = {};
      WriteBe16(oattr + 0, 0x802cu);  // RFC 5780 OTHER-ADDRESS
      WriteBe16(oattr + 2, 8u);
      oattr[4] = 0;
      oattr[5] = 0x01u;
      WriteBe16(oattr + 6, other_port);
      std::memcpy(oattr + 8, &ov4, 4);
      attrs.insert(attrs.end(), oattr, oattr + sizeof(oattr));
    }
  }

  std::vector<uint8_t> pkt(20 + attrs.size(), 0);
  WriteBe16(pkt.data() + 0, 0x0101u);
  WriteBe16(pkt.data() + 2, static_cast<uint16_t>(attrs.size()));
  WriteBe32(pkt.data() + 4, kCookie);
  std::memcpy(pkt.data() + 8, tx_id.data(), 12);
  std::memcpy(pkt.data() + 20, attrs.data(), attrs.size());
  return pkt;
}

bool ParseMockStunRequest(const uint8_t* data, size_t len,
                          std::array<uint8_t, 12>& tx_id, bool& change_ip,
                          bool& change_port) {
  if (!data || len < 20) return false;
  if (ReadBe16(data + 0) != 0x0001u) return false;
  if (ReadBe32(data + 4) != 0x2112A442u) return false;
  const uint16_t msg_len = ReadBe16(data + 2);
  if (20u + msg_len > len) return false;
  std::memcpy(tx_id.data(), data + 8, 12);
  change_ip = false;
  change_port = false;

  size_t off = 20;
  const size_t end = 20u + msg_len;
  while (off + 4 <= end) {
    const uint16_t type = ReadBe16(data + off);
    const uint16_t alen = ReadBe16(data + off + 2);
    off += 4;
    if (off + alen > end) return false;
    if (type == 0x0003u && alen == 4) {
      const uint32_t flags = ReadBe32(data + off);
      change_ip = (flags & 0x04u) != 0;
      change_port = (flags & 0x02u) != 0;
    }
    off += (static_cast<size_t>(alen) + 3u) & ~size_t(3u);
  }
  return true;
}

// Local UDP Mock STUN server with 2 sockets / 2 ports on 127.0.0.1.
class MockUdpStunServer {
 public:
  struct Request {
    std::array<uint8_t, 12> tx_id{};
    bool change_ip = false;
    bool change_port = false;
    std::string peer_ip;
    uint16_t peer_port = 0;
  };
  struct Reply {
    bool send = false;
    bool from_alt_socket = false;
    std::string mapped_ip;
    uint16_t mapped_port = 0;
    bool use_xor = true;
    bool include_other_address = false;
    std::string other_ip;
    uint16_t other_port = 0;
  };
  using Handler = std::function<Reply(const Request&)>;

  explicit MockUdpStunServer(Handler handler) : handler_(std::move(handler)) {
    primary_fd_ = CreateLoopbackUdp(primary_port_);
    alt_fd_ = CreateLoopbackUdp(alt_port_);
    thread_ = std::thread([this]() { Serve(); });
  }

  ~MockUdpStunServer() {
    stop_.store(true);
    if (thread_.joinable()) thread_.join();
    if (primary_fd_ >= 0) close(primary_fd_);
    if (alt_fd_ >= 0) close(alt_fd_);
  }

  uint16_t primary_port() const { return primary_port_; }
  uint16_t alt_port() const { return alt_port_; }

 private:
  static int CreateLoopbackUdp(uint16_t& out_port) {
    int fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    assert(fd >= 0);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = 0;
    assert(inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr) == 1);
    assert(bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
    socklen_t len = sizeof(addr);
    assert(getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len) == 0);
    out_port = ntohs(addr.sin_port);
    return fd;
  }

  void Serve() {
    std::array<uint8_t, 1500> buf{};
    while (!stop_.load()) {
      struct pollfd pfd {};
      pfd.fd = primary_fd_;
      pfd.events = POLLIN;
      if (poll(&pfd, 1, 20) <= 0) continue;

      sockaddr_in peer{};
      socklen_t peer_len = sizeof(peer);
      const ssize_t n =
          recvfrom(primary_fd_, buf.data(), buf.size(), 0,
                   reinterpret_cast<sockaddr*>(&peer), &peer_len);
      if (n <= 0) continue;

      Request req;
      if (!ParseMockStunRequest(buf.data(), static_cast<size_t>(n), req.tx_id,
                                req.change_ip, req.change_port)) {
        continue;
      }
      char ip_buf[INET_ADDRSTRLEN] = {};
      inet_ntop(AF_INET, &peer.sin_addr, ip_buf, sizeof(ip_buf));
      req.peer_ip = ip_buf;
      req.peer_port = ntohs(peer.sin_port);

      const Reply rep = handler_(req);
      if (!rep.send) continue;

      const std::string other_ip =
          rep.include_other_address
              ? (rep.other_ip.empty() ? std::string("127.0.0.1") : rep.other_ip)
              : std::string();
      const uint16_t other_port =
          rep.include_other_address
              ? (rep.other_port ? rep.other_port : alt_port_)
              : uint16_t{0};
      const auto pkt = BuildMockStunResponse(
          req.tx_id, rep.mapped_ip.empty() ? req.peer_ip : rep.mapped_ip,
          rep.mapped_port ? rep.mapped_port : req.peer_port, rep.use_xor, false,
          other_ip, other_port);
      const int send_fd = rep.from_alt_socket ? alt_fd_ : primary_fd_;
      (void)sendto(send_fd, pkt.data(), pkt.size(), 0,
                   reinterpret_cast<const sockaddr*>(&peer), peer_len);
    }
  }

  int primary_fd_ = -1;
  int alt_fd_ = -1;
  uint16_t primary_port_ = 0;
  uint16_t alt_port_ = 0;
  std::atomic<bool> stop_{false};
  Handler handler_;
  std::thread thread_;
};

// Local loopback TCP Mock STUN server with optional split-write framing test.
class MockTcpStunServer {
 public:
  MockTcpStunServer(std::string mapped_ip, uint16_t mapped_port,
                    bool silent = false, bool split_response = false,
                    std::vector<uint16_t> mapped_ports_seq = {})
      : mapped_ip_(std::move(mapped_ip)),
        mapped_port_(mapped_port),
        mapped_ports_seq_(std::move(mapped_ports_seq)),
        silent_(silent),
        split_response_(split_response) {
    listen_fd_ = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    assert(listen_fd_ >= 0);
    int opt = 1;
    setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = 0;
    assert(inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr) == 1);
    assert(bind(listen_fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) ==
           0);
    assert(listen(listen_fd_, 8) == 0);
    socklen_t len = sizeof(addr);
    assert(getsockname(listen_fd_, reinterpret_cast<sockaddr*>(&addr), &len) ==
           0);
    port_ = ntohs(addr.sin_port);
    thread_ = std::thread([this]() { Serve(); });
  }

  ~MockTcpStunServer() {
    stop_.store(true);
    if (thread_.joinable()) thread_.join();
    if (listen_fd_ >= 0) close(listen_fd_);
  }

  uint16_t port() const { return port_; }

  std::vector<uint16_t> observed_client_ports() const {
    std::lock_guard<std::mutex> lock(mu_);
    return observed_client_ports_;
  }

 private:
  void Serve() {
    while (!stop_.load()) {
      struct pollfd pfd {};
      pfd.fd = listen_fd_;
      pfd.events = POLLIN;
      if (poll(&pfd, 1, 20) <= 0) continue;

      sockaddr_in peer{};
      socklen_t peer_len = sizeof(peer);
      int client_fd =
          accept(listen_fd_, reinterpret_cast<sockaddr*>(&peer), &peer_len);
      if (client_fd < 0) continue;

      {
        std::lock_guard<std::mutex> lock(mu_);
        observed_client_ports_.push_back(ntohs(peer.sin_port));
      }

      if (silent_) {
        while (!stop_.load()) {
          struct pollfd cpfd {};
          cpfd.fd = client_fd;
          cpfd.events = POLLIN;
          const int r = poll(&cpfd, 1, 20);
          if (r > 0) {
            uint8_t sink[64];
            if (recv(client_fd, sink, sizeof(sink), 0) <= 0) break;
          }
        }
        close(client_fd);
        continue;
      }

      uint8_t req_buf[64] = {};
      size_t recvd = 0;
      while (recvd < 20 && !stop_.load()) {
        struct pollfd cpfd {};
        cpfd.fd = client_fd;
        cpfd.events = POLLIN;
        if (poll(&cpfd, 1, 20) <= 0) continue;
        const ssize_t n = recv(client_fd, req_buf + recvd, 20 - recvd, 0);
        if (n <= 0) break;
        recvd += static_cast<size_t>(n);
      }

      std::array<uint8_t, 12> tx_id{};
      bool cip = false, cport = false;
      if (recvd == 20 &&
          ParseMockStunRequest(req_buf, recvd, tx_id, cip, cport)) {
        uint16_t reply_port = mapped_port_;
        if (!mapped_ports_seq_.empty()) {
          const size_t call_idx =
              reply_seq_idx_.fetch_add(1, std::memory_order_relaxed);
          reply_port =
              mapped_ports_seq_[std::min(call_idx, mapped_ports_seq_.size() - 1)];
        }
        const auto resp = BuildMockStunResponse(
            tx_id, mapped_ip_, reply_port, true, split_response_);
        if (split_response_) {
          // Send in 3 fragmented chunks to verify partial TCP read handling.
          (void)send(client_fd, resp.data(), 7, 0);
          std::this_thread::sleep_for(std::chrono::milliseconds(5));
          (void)send(client_fd, resp.data() + 7, 15, 0);
          std::this_thread::sleep_for(std::chrono::milliseconds(5));
          (void)send(client_fd, resp.data() + 22, resp.size() - 22, 0);
        } else {
          (void)send(client_fd, resp.data(), resp.size(), 0);
        }
      }
      close(client_fd);
    }
  }

  int listen_fd_ = -1;
  uint16_t port_ = 0;
  std::string mapped_ip_;
  uint16_t mapped_port_ = 0;
  std::vector<uint16_t> mapped_ports_seq_;
  std::atomic<size_t> reply_seq_idx_{0};
  bool silent_ = false;
  bool split_response_ = false;
  std::atomic<bool> stop_{false};
  mutable std::mutex mu_;
  std::vector<uint16_t> observed_client_ports_;
  std::thread thread_;
};

uint16_t FindClosedLoopbackTcpPort() {
  int fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  assert(fd >= 0);
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = 0;
  assert(inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr) == 1);
  assert(bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
  socklen_t len = sizeof(addr);
  assert(getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len) == 0);
  const uint16_t port = ntohs(addr.sin_port);
  close(fd);
  return port;
}

void TestStunCodec() {
  // Enum name & parser round-trips.
  assert(std::string(NatFilterTypeName(NatFilterType::Unknown)) == "unknown");
  assert(std::string(NatFilterTypeName(NatFilterType::FullCone)) == "full-cone");
  assert(std::string(NatFilterTypeName(NatFilterType::Restricted)) ==
         "restricted");
  assert(std::string(NatFilterTypeName(NatFilterType::PortRestricted)) ==
         "port-restricted");
  assert(ParseNatFilterType("full-cone") == NatFilterType::FullCone);
  assert(ParseNatFilterType("RESTRICTED") == NatFilterType::Restricted);
  assert(ParseNatFilterType(" port-restricted ") ==
         NatFilterType::PortRestricted);
  assert(ParseNatFilterType("bogus") == NatFilterType::Unknown);

  assert(std::string(TcpNatTypeName(TcpNatType::Unknown)) == "unknown");
  assert(std::string(TcpNatTypeName(TcpNatType::None)) == "none");
  assert(std::string(TcpNatTypeName(TcpNatType::Cone)) == "cone");
  assert(std::string(TcpNatTypeName(TcpNatType::Symmetric)) == "symmetric");
  assert(std::string(TcpNatTypeName(TcpNatType::Blocked)) == "blocked");
  assert(std::string(TcpNatTypeName(TcpNatType::LinearSymmetric)) ==
         "linear-symmetric");
  assert(ParseTcpNatType("none") == TcpNatType::None);
  assert(ParseTcpNatType("Cone") == TcpNatType::Cone);
  assert(ParseTcpNatType("symmetric") == TcpNatType::Symmetric);
  assert(ParseTcpNatType("blocked") == TcpNatType::Blocked);
  assert(ParseTcpNatType("linear-symmetric") == TcpNatType::LinearSymmetric);
  assert(ParseTcpNatType(" LINEAR-SYMMETRIC ") == TcpNatType::LinearSymmetric);
  assert(ParseTcpNatType("invalid") == TcpNatType::Unknown);

  assert(std::string(HairpinStateName(HairpinState::Unknown)) == "unknown");
  assert(std::string(HairpinStateName(HairpinState::Unsupported)) ==
         "unsupported");
  assert(std::string(HairpinStateName(HairpinState::Supported)) == "supported");

  const std::array<uint8_t, 12> tx_id = {0x01, 0x02, 0x03, 0x04, 0x05, 0x06,
                                         0x07, 0x08, 0x09, 0x0A, 0x0B, 0x0C};

  // Baseline Binding Request (20 bytes).
  const auto req_base = BuildStunBindingRequest(tx_id, false, false);
  assert(req_base.size() == 20);
  assert(ReadBe16(req_base.data() + 0) == 0x0001u);
  assert(ReadBe16(req_base.data() + 2) == 0u);
  assert(ReadBe32(req_base.data() + 4) == 0x2112A442u);
  assert(std::memcmp(req_base.data() + 8, tx_id.data(), 12) == 0);

  // CHANGE-REQUEST (change_ip + change_port -> flags 0x06).
  const auto req_both = BuildStunBindingRequest(tx_id, true, true);
  assert(req_both.size() == 28);
  assert(ReadBe16(req_both.data() + 2) == 8u);
  assert(ReadBe16(req_both.data() + 20) == 0x0003u);
  assert(ReadBe16(req_both.data() + 22) == 4u);
  assert(ReadBe32(req_both.data() + 24) == 0x06u);

  // CHANGE-REQUEST (change_port only -> flags 0x02).
  const auto req_port = BuildStunBindingRequest(tx_id, false, true);
  assert(req_port.size() == 28);
  assert(ReadBe32(req_port.data() + 24) == 0x02u);

  // IPv4 XOR-MAPPED-ADDRESS with padded preceding SOFTWARE attribute.
  {
    const auto resp =
        BuildMockStunResponse(tx_id, "203.0.113.42", 54321, true, true);
    StunMappedAddress out;
    assert(ParseStunBindingResponse(resp.data(), resp.size(), tx_id, out));
    assert(out.valid());
    assert(out.ip == "203.0.113.42");
    assert(out.port == 54321);
  }

  // IPv6 XOR-MAPPED-ADDRESS.
  {
    const auto resp =
        BuildMockStunResponse(tx_id, "2001:db8::abcd:1234", 49152, true, false);
    StunMappedAddress out;
    assert(ParseStunBindingResponse(resp.data(), resp.size(), tx_id, out));
    assert(out.ip == "2001:db8::abcd:1234");
    assert(out.port == 49152);
  }

  // IPv4 MAPPED-ADDRESS fallback.
  {
    const auto resp =
        BuildMockStunResponse(tx_id, "198.51.100.7", 33445, false, false);
    StunMappedAddress out;
    assert(ParseStunBindingResponse(resp.data(), resp.size(), tx_id, out));
    assert(out.ip == "198.51.100.7");
    assert(out.port == 33445);
  }

  // IPv6 MAPPED-ADDRESS fallback.
  {
    const auto resp =
        BuildMockStunResponse(tx_id, "2001:db8::99", 44556, false, false);
    StunMappedAddress out;
    assert(ParseStunBindingResponse(resp.data(), resp.size(), tx_id, out));
    assert(out.ip == "2001:db8::99");
    assert(out.port == 44556);
  }

  // Precedence: XOR-MAPPED-ADDRESS preferred over MAPPED-ADDRESS even when
  // MAPPED-ADDRESS appears first.
  {
    auto plain_resp =
        BuildMockStunResponse(tx_id, "198.51.100.1", 11111, false, false);
    auto xor_resp =
        BuildMockStunResponse(tx_id, "203.0.113.99", 22222, true, false);
    std::vector<uint8_t> combined = plain_resp;
    combined.insert(combined.end(), xor_resp.begin() + 20, xor_resp.end());
    WriteBe16(combined.data() + 2,
              static_cast<uint16_t>(combined.size() - 20));
    StunMappedAddress out;
    assert(
        ParseStunBindingResponse(combined.data(), combined.size(), tx_id, out));
    assert(out.ip == "203.0.113.99");
    assert(out.port == 22222);
  }

  // Reject wrong tx_id, bad cookie, bad type, truncated packet.
  {
    auto resp = BuildMockStunResponse(tx_id, "203.0.113.42", 54321, true);
    auto wrong_tx = tx_id;
    wrong_tx[0] ^= 0xFF;
    StunMappedAddress out;
    assert(!ParseStunBindingResponse(resp.data(), resp.size(), wrong_tx, out));
    assert(!ParseStunBindingResponse(resp.data(), 19, tx_id, out));
    assert(!ParseStunBindingResponse(resp.data(), resp.size() - 2, tx_id, out));

    auto bad_cookie = resp;
    bad_cookie[4] ^= 0x01;
    assert(!ParseStunBindingResponse(bad_cookie.data(), bad_cookie.size(),
                                     tx_id, out));

    auto bad_type = resp;
    bad_type[0] = 0x01;
    bad_type[1] = 0x11;  // Error response.
    assert(
        !ParseStunBindingResponse(bad_type.data(), bad_type.size(), tx_id, out));
  }

  std::cout << "[PASS] TestStunCodec\n";
}

void TestProbeNatFilter() {
  // 1. FullCone: advertises RFC 5780 OTHER-ADDRESS and replies from alt port on
  // change_ip + change_port.
  {
    MockUdpStunServer srv([](const MockUdpStunServer::Request& req) {
      MockUdpStunServer::Reply rep;
      rep.mapped_ip = "203.0.113.10";
      rep.mapped_port = 41000;
      rep.include_other_address = true;
      if (!req.change_ip && !req.change_port) {
        rep.send = true;
        rep.from_alt_socket = false;
      } else if (req.change_ip && req.change_port) {
        rep.send = true;
        rep.from_alt_socket = true;
      }
      return rep;
    });

    const auto res =
        ProbeNatFilter({{"127.0.0.1", srv.primary_port()}}, "127.0.0.1", 250);
    assert(res.filter == NatFilterType::FullCone);
    assert(res.baseline_ok);
    assert(res.rfc5780_supported);
    assert(res.change_both_ok);
    assert(res.mapped.ip == "203.0.113.10" && res.mapped.port == 41000);
  }

  // 2. Restricted: advertises OTHER-ADDRESS, drops change_ip+change_port,
  // replies from alt port on change_port.
  {
    MockUdpStunServer srv([](const MockUdpStunServer::Request& req) {
      MockUdpStunServer::Reply rep;
      rep.mapped_ip = "203.0.113.11";
      rep.mapped_port = 41001;
      rep.include_other_address = true;
      if (!req.change_ip && !req.change_port) {
        rep.send = true;
        rep.from_alt_socket = false;
      } else if (!req.change_ip && req.change_port) {
        rep.send = true;
        rep.from_alt_socket = true;
      }
      return rep;
    });

    const auto res =
        ProbeNatFilter({{"127.0.0.1", srv.primary_port()}}, "127.0.0.1", 150);
    assert(res.filter == NatFilterType::Restricted);
    assert(res.baseline_ok);
    assert(res.rfc5780_supported);
    assert(!res.change_both_ok);
    assert(res.change_port_ok);
    assert(res.mapped.ip == "203.0.113.11" && res.mapped.port == 41001);
  }

  // 3. PortRestricted: advertises OTHER-ADDRESS (RFC 5780) and replies only on
  // baseline (drops CHANGE-REQUEST).
  {
    MockUdpStunServer srv([](const MockUdpStunServer::Request& req) {
      MockUdpStunServer::Reply rep;
      rep.mapped_ip = "203.0.113.12";
      rep.mapped_port = 41002;
      rep.include_other_address = true;
      if (!req.change_ip && !req.change_port) {
        rep.send = true;
        rep.from_alt_socket = false;
      }
      return rep;
    });

    const auto res =
        ProbeNatFilter({{"127.0.0.1", srv.primary_port()}}, "127.0.0.1", 120);
    assert(res.filter == NatFilterType::PortRestricted);
    assert(res.baseline_ok);
    assert(res.rfc5780_supported);
    assert(!res.change_both_ok);
    assert(!res.change_port_ok);
    assert(res.mapped.ip == "203.0.113.12" && res.mapped.port == 41002);
  }

  // 3b. A4 RFC 5389-only STUN server (NO OTHER-ADDRESS attribute): dropping
  // CHANGE-REQUEST must NOT misclassify FullCone as PortRestricted -> Unknown!
  {
    MockUdpStunServer rfc5389_only([](const MockUdpStunServer::Request& req) {
      MockUdpStunServer::Reply rep;
      rep.mapped_ip = "203.0.113.19";
      rep.mapped_port = 41019;
      rep.include_other_address = false;
      if (!req.change_ip && !req.change_port) {
        rep.send = true;
        rep.from_alt_socket = false;
      }
      return rep;
    });
    const auto res = ProbeNatFilter(
        {{"127.0.0.1", rfc5389_only.primary_port()}}, "127.0.0.1", 120);
    assert(res.baseline_ok);
    assert(!res.rfc5780_supported);
    assert(res.filter == NatFilterType::Unknown);
    assert(res.mapped.ip == "203.0.113.19" && res.mapped.port == 41019);

    // When paired with a 2nd RFC 5780 server, ProbeNatFilter skips the RFC 5389
    // server cleanly and classifies FullCone on the 2nd server!
    MockUdpStunServer rfc5780_fc([](const MockUdpStunServer::Request& req) {
      MockUdpStunServer::Reply rep;
      rep.mapped_ip = "203.0.113.19";
      rep.mapped_port = 41019;
      rep.include_other_address = true;
      if (!req.change_ip && !req.change_port) {
        rep.send = true;
        rep.from_alt_socket = false;
      } else if (req.change_ip && req.change_port) {
        rep.send = true;
        rep.from_alt_socket = true;
      }
      return rep;
    });
    const auto res2 = ProbeNatFilter(
        {{"127.0.0.1", rfc5389_only.primary_port()},
         {"127.0.0.1", rfc5780_fc.primary_port()}},
        "127.0.0.1", 150);
    assert(res2.rfc5780_supported);
    assert(res2.filter == NatFilterType::FullCone);
  }

  // 4. Server ignoring CHANGE-REQUEST (replies from same port) must NOT cause
  // false FullCone; falls through to server 2.
  {
    MockUdpStunServer ignoring_srv([](const MockUdpStunServer::Request&) {
      MockUdpStunServer::Reply rep;
      rep.send = true;
      rep.from_alt_socket = false;  // Always replies from primary port!
      rep.mapped_ip = "203.0.113.13";
      rep.mapped_port = 41003;
      rep.include_other_address = true;
      return rep;
    });
    MockUdpStunServer restricted_srv([](const MockUdpStunServer::Request& req) {
      MockUdpStunServer::Reply rep;
      rep.mapped_ip = "203.0.113.13";
      rep.mapped_port = 41003;
      rep.include_other_address = true;
      if (!req.change_ip && !req.change_port) {
        rep.send = true;
        rep.from_alt_socket = false;
      } else if (!req.change_ip && req.change_port) {
        rep.send = true;
        rep.from_alt_socket = true;
      }
      return rep;
    });

    const auto res = ProbeNatFilter(
        {{"127.0.0.1", ignoring_srv.primary_port()},
         {"127.0.0.1", restricted_srv.primary_port()}},
        "127.0.0.1", 120);
    assert(res.filter == NatFilterType::Restricted);
    assert(!res.change_both_ok);
    assert(res.change_port_ok);
  }

  // 5. Fast cancellation.
  {
    MockUdpStunServer silent_srv([](const MockUdpStunServer::Request&) {
      return MockUdpStunServer::Reply{};
    });
    std::atomic<bool> cancel{false};
    std::thread canceller([&]() {
      std::this_thread::sleep_for(std::chrono::milliseconds(40));
      cancel.store(true, std::memory_order_release);
    });
    const auto t0 = std::chrono::steady_clock::now();
    const auto res = ProbeNatFilter({{"127.0.0.1", silent_srv.primary_port()}},
                                    "127.0.0.1", 2000, &cancel);
    const auto elapsed_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - t0)
            .count();
    canceller.join();
    assert(res.filter == NatFilterType::Unknown);
    assert(elapsed_ms < 250);
  }

  std::cout << "[PASS] TestProbeNatFilter\n";
}

void TestProbeCrossSocketStep() {
  // 1. Linear increasing across 4 sequential fresh sockets: 40000 -> 40002 ->
  //    40004 -> 40006 (step +2), ignoring a stale bogus reference_port (A3).
  {
    std::atomic<int> seq{0};
    MockUdpStunServer srv([&](const MockUdpStunServer::Request&) {
      const int idx = seq.fetch_add(1);
      MockUdpStunServer::Reply rep;
      rep.send = true;
      rep.mapped_ip = "203.0.113.20";
      rep.mapped_port = static_cast<uint16_t>(40000 + idx * 2);
      return rep;
    });
    const auto res = ProbeCrossSocketStep({{"127.0.0.1", srv.primary_port()}},
                                          12345, "127.0.0.1", 300);
    assert(res.confirmed == true);
    assert(res.linear == true);
    assert(res.port_step == 2);
    assert(res.port_jitter == 0);
    assert(res.samples.size() == 4);
  }

  // 2. Linear decreasing: 50000 -> 49999 -> 49998 -> 49997 (step -1).
  {
    std::atomic<int> seq{0};
    MockUdpStunServer srv([&](const MockUdpStunServer::Request&) {
      const int idx = seq.fetch_add(1);
      MockUdpStunServer::Reply rep;
      rep.send = true;
      rep.mapped_ip = "203.0.113.21";
      rep.mapped_port = static_cast<uint16_t>(50000 - idx);
      return rep;
    });
    const auto res = ProbeCrossSocketStep({{"127.0.0.1", srv.primary_port()}},
                                          50000, "127.0.0.1", 300);
    assert(res.confirmed == true);
    assert(res.linear == true);
    assert(res.port_step == -1);
    assert(res.port_jitter == 0);
    assert(res.samples.size() == 4);
  }

  // 3. No reference_port (4 fresh sockets): 31000 -> 31003 -> 31006 -> 31009.
  {
    std::atomic<int> seq{0};
    MockUdpStunServer srv([&](const MockUdpStunServer::Request&) {
      const int idx = seq.fetch_add(1);
      MockUdpStunServer::Reply rep;
      rep.send = true;
      rep.mapped_ip = "203.0.113.22";
      rep.mapped_port = static_cast<uint16_t>(31000 + idx * 3);
      return rep;
    });
    const auto res = ProbeCrossSocketStep({{"127.0.0.1", srv.primary_port()}},
                                          0, "127.0.0.1", 300);
    assert(res.confirmed == true);
    assert(res.linear == true);
    assert(res.port_step == 3);
    assert(res.port_jitter == 0);
    assert(res.samples.size() == 4);
  }

  // 4. Quasi-linear across 4 sockets: 40000 -> 40001 -> 40003 -> 40004
  //    (deltas +1, +2, +1 -> step=1, jitter=1).
  {
    std::atomic<int> seq{0};
    MockUdpStunServer srv([&](const MockUdpStunServer::Request&) {
      const int idx = seq.fetch_add(1);
      static constexpr uint16_t kPorts[4] = {40000, 40001, 40003, 40004};
      MockUdpStunServer::Reply rep;
      rep.send = true;
      rep.mapped_ip = "203.0.113.25";
      rep.mapped_port = kPorts[idx < 4 ? idx : 3];
      return rep;
    });
    const auto res = ProbeCrossSocketStep({{"127.0.0.1", srv.primary_port()}},
                                          40000, "127.0.0.1", 300);
    assert(res.confirmed == true);
    assert(res.linear == true);
    assert(res.port_step == 1);
    assert(res.port_jitter == 1);
  }

  // 4b. A3: Large step (+128 with jitter) + wraparound across 65535 -> 1024.
  {
    std::atomic<int> seq{0};
    MockUdpStunServer srv([&](const MockUdpStunServer::Request&) {
      const int idx = seq.fetch_add(1);
      static constexpr uint16_t kPorts[4] = {40000, 40128, 40258, 40386};
      MockUdpStunServer::Reply rep;
      rep.send = true;
      rep.mapped_ip = "203.0.113.27";
      rep.mapped_port = kPorts[idx < 4 ? idx : 3];
      return rep;
    });
    const auto res = ProbeCrossSocketStep({{"127.0.0.1", srv.primary_port()}},
                                          0, "127.0.0.1", 300);
    assert(res.confirmed == true);
    assert(res.linear == true);
    assert(res.port_step == 128);
    assert(res.port_jitter == 2);
  }
  {
    std::atomic<int> seq{0};
    MockUdpStunServer srv([&](const MockUdpStunServer::Request&) {
      const int idx = seq.fetch_add(1);
      static constexpr uint16_t kPorts[4] = {65500, 65532, 1052, 1084};
      MockUdpStunServer::Reply rep;
      rep.send = true;
      rep.mapped_ip = "203.0.113.28";
      rep.mapped_port = kPorts[idx < 4 ? idx : 3];
      return rep;
    });
    const auto res = ProbeCrossSocketStep({{"127.0.0.1", srv.primary_port()}},
                                          0, "127.0.0.1", 300);
    assert(res.confirmed == true);
    assert(res.linear == true);
    assert(res.port_step == 32);
    assert(res.port_jitter == 0);
  }

  // 4c. False-linear guard: 4 random ports where the first 2 deltas are
  //     coincidentally same-sign and close (+280, +310) while the 3rd jumps
  //     randomly MUST NOT be misclassified as linear.
  {
    std::atomic<int> seq{0};
    MockUdpStunServer srv([&](const MockUdpStunServer::Request&) {
      const int idx = seq.fetch_add(1);
      static constexpr uint16_t kPorts[4] = {40000, 40280, 40590, 21433};
      MockUdpStunServer::Reply rep;
      rep.send = true;
      rep.mapped_ip = "203.0.113.29";
      rep.mapped_port = kPorts[idx < 4 ? idx : 3];
      return rep;
    });
    const auto res = ProbeCrossSocketStep({{"127.0.0.1", srv.primary_port()}},
                                          0, "127.0.0.1", 300);
    assert(res.confirmed == true);
    assert(res.samples.size() == 4);
    assert(res.linear == false);
    assert(res.port_step == 0);
  }

  // 5. Random ports: 40000 -> 52111 -> 33009 -> 48912.
  {
    std::atomic<int> seq{0};
    MockUdpStunServer srv([&](const MockUdpStunServer::Request&) {
      const int idx = seq.fetch_add(1);
      static constexpr uint16_t kPorts[4] = {40000, 52111, 33009, 48912};
      MockUdpStunServer::Reply rep;
      rep.send = true;
      rep.mapped_ip = "203.0.113.23";
      rep.mapped_port = kPorts[idx < 4 ? idx : 3];
      return rep;
    });
    const auto res = ProbeCrossSocketStep({{"127.0.0.1", srv.primary_port()}},
                                          40000, "127.0.0.1", 300);
    assert(res.confirmed == true);
    assert(res.linear == false);
    assert(res.port_step == 0);
  }

  // 5. Multi-egress IP mismatch -> non-linear.
  {
    std::atomic<int> seq{0};
    MockUdpStunServer srv([&](const MockUdpStunServer::Request&) {
      const int idx = seq.fetch_add(1);
      MockUdpStunServer::Reply rep;
      rep.send = true;
      rep.mapped_ip = idx == 0 ? "203.0.113.24" : "198.51.100.24";
      rep.mapped_port = static_cast<uint16_t>(40001 + idx);
      return rep;
    });
    const auto res = ProbeCrossSocketStep({{"127.0.0.1", srv.primary_port()}},
                                          40000, "127.0.0.1", 300);
    assert(res.confirmed == true);
    assert(res.linear == false);
  }

  // 6. Port-preserving detection: echoing real client socket port ->
  // port_preserving=true; remapped symmetric ports -> port_preserving=false.
  {
    MockUdpStunServer srv([](const MockUdpStunServer::Request& req) {
      MockUdpStunServer::Reply rep;
      rep.send = true;
      rep.mapped_ip = "203.0.113.25";
      rep.mapped_port = req.peer_port;
      return rep;
    });
    const auto res = ProbeCrossSocketStep({{"127.0.0.1", srv.primary_port()}},
                                          0, "127.0.0.1", 300);
    assert(res.confirmed == true);
    assert(res.port_preserving == true);
  }
  {
    std::atomic<int> seq{0};
    MockUdpStunServer srv([&](const MockUdpStunServer::Request&) {
      const int idx = seq.fetch_add(1);
      MockUdpStunServer::Reply rep;
      rep.send = true;
      rep.mapped_ip = "203.0.113.26";
      rep.mapped_port = static_cast<uint16_t>(43429 + idx * 2);
      return rep;
    });
    const auto res = ProbeCrossSocketStep({{"127.0.0.1", srv.primary_port()}},
                                          0, "127.0.0.1", 300);
    assert(res.confirmed == true);
    assert(res.linear == true);
    assert(res.port_preserving == false);
    assert(res.port_step == 2);
    assert(res.port_jitter == 0);
  }

  std::cout << "[PASS] TestProbeCrossSocketStep\n";
}

void TestRefreshFreshMappedEndpoint() {
  MockUdpStunServer silent([](const MockUdpStunServer::Request&) {
    return MockUdpStunServer::Reply{};
  });
  MockUdpStunServer live([](const MockUdpStunServer::Request&) {
    MockUdpStunServer::Reply rep;
    rep.send = true;
    rep.mapped_ip = "203.0.113.77";
    rep.mapped_port = 45678;
    return rep;
  });

  // Fast direct hit on server 1.
  const auto direct = RefreshFreshMappedEndpoint(
      {{"127.0.0.1", live.primary_port()}}, "127.0.0.1", 300);
  assert(direct.has_value());
  assert(direct->ip == "203.0.113.77");
  assert(direct->port == 45678);

  // Fallback to server 2 when server 1 is silent.
  const auto fallback = RefreshFreshMappedEndpoint(
      {{"127.0.0.1", silent.primary_port()},
       {"127.0.0.1", live.primary_port()}},
      "127.0.0.1", 300);
  assert(fallback.has_value());
  assert(fallback->ip == "203.0.113.77");
  assert(fallback->port == 45678);

  std::cout << "[PASS] TestRefreshFreshMappedEndpoint\n";
}

void TestProbeTcpStun() {
  // 1. Two TCP STUN servers returning identical mapped port -> Cone, reusing
  // exact same local port (and testing fragmented TCP reads!).
  {
    MockTcpStunServer s1("203.0.113.10", 54321, false, true);
    MockTcpStunServer s2("203.0.113.10", 54321, false, true);

    const auto res = ProbeTcpStun(
        {{"127.0.0.1", s1.port()}, {"127.0.0.1", s2.port()}}, "127.0.0.1", 0,
        1000);
    assert(res.nat_type == TcpNatType::Cone);
    assert(res.successful_servers == 2);
    assert(res.local_port != 0);
    assert(res.mapped_ip == "203.0.113.10");
    assert(res.mapped_port == 54321);
    assert(res.extra_ips.empty());

    const auto p1 = s1.observed_client_ports();
    const auto p2 = s2.observed_client_ports();
    assert(p1.size() == 1 && p2.size() == 1);
    assert(p1[0] == res.local_port && p2[0] == res.local_port);
  }

  // 2. Two TCP STUN servers returning distinct mapped ports & IPs -> Symmetric
  // + extra_ips populated.
  {
    MockTcpStunServer s1("203.0.113.10", 54321);
    MockTcpStunServer s2("198.51.100.20", 54999);

    const auto res = ProbeTcpStun(
        {{"127.0.0.1", s1.port()}, {"127.0.0.1", s2.port()}}, "127.0.0.1", 0,
        1000);
    assert(res.nat_type == TcpNatType::Symmetric);
    assert(res.successful_servers == 2);
    assert(res.mapped_ip == "203.0.113.10");
    assert(res.mapped_port == 54321);
    assert(res.extra_ips.size() == 1);
    assert(res.extra_ips[0] == "198.51.100.20");
  }

  // 3. Single responsive TCP STUN server -> Unknown (conservative) with usable
  // mapped_ip/mapped_port.
  {
    MockTcpStunServer s1("203.0.113.50", 55000);
    const auto res =
        ProbeTcpStun({{"127.0.0.1", s1.port()}}, "127.0.0.1", 0, 800);
    assert(res.nat_type == TcpNatType::Unknown);
    assert(res.successful_servers == 1);
    assert(res.mapped_ip == "203.0.113.50");
    assert(res.mapped_port == 55000);
    assert(res.local_port != 0);
  }

  // 4. Closed port -> Blocked.
  {
    const uint16_t closed_port = FindClosedLoopbackTcpPort();
    const auto res =
        ProbeTcpStun({{"127.0.0.1", closed_port}}, "127.0.0.1", 0, 500);
    assert(res.nat_type == TcpNatType::Blocked);
    assert(res.successful_servers == 0);
  }

  // 5. Fast cancellation against silent TCP server.
  {
    MockTcpStunServer silent("203.0.113.99", 55555, true);
    std::atomic<bool> cancel{false};
    std::thread canceller([&]() {
      std::this_thread::sleep_for(std::chrono::milliseconds(40));
      cancel.store(true, std::memory_order_release);
    });
    const auto t0 = std::chrono::steady_clock::now();
    const auto res =
        ProbeTcpStun({{"127.0.0.1", silent.port()}}, "127.0.0.1", 0, 2000,
                     &cancel);
    const auto elapsed_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - t0)
            .count();
    canceller.join();
    assert(res.nat_type == TcpNatType::Unknown);
    assert(elapsed_ms < 250);
  }

  std::cout << "[PASS] TestProbeTcpStun\n";
}

void TestProbeTcpStunLinearSymmetric() {
  // 1. 3x TCP STUN servers returning linear +2 ports -> LinearSymmetric,
  //    port_step == 2, port_jitter == 0, mapped_port updated to fresh cursor.
  {
    MockTcpStunServer s1("203.0.113.10", 40000);
    MockTcpStunServer s2("203.0.113.10", 40002);
    MockTcpStunServer s3("203.0.113.10", 40004);

    const auto res = ProbeTcpStun(
        {{"127.0.0.1", s1.port()},
         {"127.0.0.1", s2.port()},
         {"127.0.0.1", s3.port()}},
        "127.0.0.1", 0, 1200);
    assert(res.nat_type == TcpNatType::LinearSymmetric);
    assert(res.successful_servers == 3);
    assert(res.port_step == 2);
    assert(res.port_jitter == 0);
    assert(res.mapped_ip == "203.0.113.10");
    assert(res.mapped_port == 40004);
    assert(res.extra_ips.empty());
  }

  // 2. 3x TCP STUN servers returning linear decreasing -3 ports.
  {
    MockTcpStunServer s1("203.0.113.11", 50000);
    MockTcpStunServer s2("203.0.113.11", 49997);
    MockTcpStunServer s3("203.0.113.11", 49994);

    const auto res = ProbeTcpStun(
        {{"127.0.0.1", s1.port()},
         {"127.0.0.1", s2.port()},
         {"127.0.0.1", s3.port()}},
        "127.0.0.1", 0, 1200);
    assert(res.nat_type == TcpNatType::LinearSymmetric);
    assert(res.port_step == -3);
    assert(res.port_jitter == 0);
    assert(res.mapped_port == 49994);
  }

  // 3. 3x TCP STUN servers returning quasi-linear (+2, +3 -> step=2, jitter=1).
  {
    MockTcpStunServer s1("203.0.113.12", 41000);
    MockTcpStunServer s2("203.0.113.12", 41002);
    MockTcpStunServer s3("203.0.113.12", 41005);

    const auto res = ProbeTcpStun(
        {{"127.0.0.1", s1.port()},
         {"127.0.0.1", s2.port()},
         {"127.0.0.1", s3.port()}},
        "127.0.0.1", 0, 1200);
    assert(res.nat_type == TcpNatType::LinearSymmetric);
    assert(res.port_step == 2);
    assert(res.port_jitter == 1);
    assert(res.mapped_port == 41005);
  }

  // 4. Only 2 TCP STUN servers available: ProbeTcpStun performs 1 quick extra
  //    query to server 1 on a fresh ephemeral local port to confirm +2 step.
  {
    MockTcpStunServer s1("203.0.113.13", 42000, false, false, {42000, 42004});
    MockTcpStunServer s2("203.0.113.13", 42002);

    const auto res = ProbeTcpStun(
        {{"127.0.0.1", s1.port()}, {"127.0.0.1", s2.port()}}, "127.0.0.1", 0,
        1200);
    assert(res.nat_type == TcpNatType::LinearSymmetric);
    assert(res.successful_servers == 2);
    assert(res.port_step == 2);
    assert(res.port_jitter == 0);
    assert(res.mapped_port == 42004);
    const auto p1 = s1.observed_client_ports();
    assert(p1.size() == 2);
    assert(p1[0] != p1[1]);
  }

  // 5. 3x TCP STUN servers returning random ports on same IP -> Symmetric.
  {
    MockTcpStunServer s1("203.0.113.14", 40000);
    MockTcpStunServer s2("203.0.113.14", 52111);
    MockTcpStunServer s3("203.0.113.14", 33009);

    const auto res = ProbeTcpStun(
        {{"127.0.0.1", s1.port()},
         {"127.0.0.1", s2.port()},
         {"127.0.0.1", s3.port()}},
        "127.0.0.1", 0, 1200);
    assert(res.nat_type == TcpNatType::Symmetric);
    assert(res.port_step == 0);
    assert(res.port_jitter == 0);
  }

  std::cout << "[PASS] TestProbeTcpStunLinearSymmetric\n";
}

void TestProbeNatHairpinning() {
  // 1. Cross-socket Hairpin Supported: STUN server reflects each socket's real
  //    loopback endpoint and verifies TWO distinct sockets queried STUN (A5).
  {
    std::mutex mu;
    std::vector<uint16_t> seen_client_ports;
    MockUdpStunServer srv([&](const MockUdpStunServer::Request& req) {
      {
        std::lock_guard<std::mutex> lock(mu);
        if (std::find(seen_client_ports.begin(), seen_client_ports.end(),
                      req.peer_port) == seen_client_ports.end()) {
          seen_client_ports.push_back(req.peer_port);
        }
      }
      MockUdpStunServer::Reply rep;
      rep.send = true;
      rep.mapped_ip = req.peer_ip;
      rep.mapped_port = req.peer_port;
      return rep;
    });

    const auto res = ProbeNatHairpinning(
        {{"127.0.0.1", srv.primary_port()}}, "127.0.0.1", 250);
    assert(res.state == HairpinState::Supported);
    assert(res.mapped.valid());
    assert(res.mapped.ip == "127.0.0.1");
    assert(res.mapped.port != 0);
    assert(res.rtt_ms < 200);
    assert(seen_client_ports.size() == 2);
  }

  // 2. Hairpin Unsupported: STUN server maps to a sink socket that drops self
  //    probes (and sends a wrong-nonce packet to verify strict payload check).
  {
    int sink_fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    assert(sink_fd >= 0);
    sockaddr_in sink_addr{};
    sink_addr.sin_family = AF_INET;
    sink_addr.sin_port = 0;
    assert(inet_pton(AF_INET, "127.0.0.1", &sink_addr.sin_addr) == 1);
    assert(bind(sink_fd, reinterpret_cast<sockaddr*>(&sink_addr),
                sizeof(sink_addr)) == 0);
    socklen_t sink_len = sizeof(sink_addr);
    assert(getsockname(sink_fd, reinterpret_cast<sockaddr*>(&sink_addr),
                       &sink_len) == 0);
    const uint16_t sink_port = ntohs(sink_addr.sin_port);

    std::atomic<bool> stop_sink{false};
    std::atomic<int> valid_magic_seen{0};
    std::thread sink_thread([&]() {
      std::array<uint8_t, 64> buf{};
      while (!stop_sink.load()) {
        struct pollfd pfd {};
        pfd.fd = sink_fd;
        pfd.events = POLLIN;
        if (poll(&pfd, 1, 15) <= 0) continue;
        sockaddr_in from{};
        socklen_t from_len = sizeof(from);
        const ssize_t n =
            recvfrom(sink_fd, buf.data(), buf.size(), 0,
                     reinterpret_cast<sockaddr*>(&from), &from_len);
        if (n == 20 && buf[0] == 'C' && buf[1] == 'D' && buf[2] == 'H' &&
            buf[3] == 'P') {
          valid_magic_seen.fetch_add(1);
          // Send back a tampered nonce to confirm ProbeNatHairpinning rejects it.
          buf[4] ^= 0xFFu;
          (void)sendto(sink_fd, buf.data(), 20, 0,
                       reinterpret_cast<const sockaddr*>(&from), from_len);
        }
      }
    });

    MockUdpStunServer srv([sink_port](const MockUdpStunServer::Request&) {
      MockUdpStunServer::Reply rep;
      rep.send = true;
      rep.mapped_ip = "127.0.0.1";
      rep.mapped_port = sink_port;
      return rep;
    });

    const auto res = ProbeNatHairpinning(
        {{"127.0.0.1", srv.primary_port()}}, "127.0.0.1", 120);
    stop_sink.store(true);
    sink_thread.join();
    close(sink_fd);

    assert(res.state == HairpinState::Unsupported);
    assert(res.mapped.ip == "127.0.0.1");
    assert(res.mapped.port == sink_port);
    assert(valid_magic_seen.load() >= 2);
  }

  // 3. Hairpin Unknown when no STUN server responds + fast cancellation.
  {
    MockUdpStunServer silent([](const MockUdpStunServer::Request&) {
      return MockUdpStunServer::Reply{};
    });
    const auto res = ProbeNatHairpinning(
        {{"127.0.0.1", silent.primary_port()}}, "127.0.0.1", 100);
    assert(res.state == HairpinState::Unknown);
    assert(!res.mapped.valid());

    // Fast cancellation during hairpin wait phase.
    int sink_fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    assert(sink_fd >= 0);
    sockaddr_in sink_addr{};
    sink_addr.sin_family = AF_INET;
    sink_addr.sin_port = 0;
    assert(inet_pton(AF_INET, "127.0.0.1", &sink_addr.sin_addr) == 1);
    assert(bind(sink_fd, reinterpret_cast<sockaddr*>(&sink_addr),
                sizeof(sink_addr)) == 0);
    socklen_t sink_len = sizeof(sink_addr);
    assert(getsockname(sink_fd, reinterpret_cast<sockaddr*>(&sink_addr),
                       &sink_len) == 0);
    const uint16_t sink_port = ntohs(sink_addr.sin_port);

    MockUdpStunServer srv([sink_port](const MockUdpStunServer::Request&) {
      MockUdpStunServer::Reply rep;
      rep.send = true;
      rep.mapped_ip = "127.0.0.1";
      rep.mapped_port = sink_port;
      return rep;
    });

    std::atomic<bool> cancel{false};
    std::thread canceller([&]() {
      std::this_thread::sleep_for(std::chrono::milliseconds(40));
      cancel.store(true, std::memory_order_release);
    });
    const auto t0 = std::chrono::steady_clock::now();
    const auto cancelled = ProbeNatHairpinning(
        {{"127.0.0.1", srv.primary_port()}}, "127.0.0.1", 2000, &cancel);
    const auto elapsed_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - t0)
            .count();
    canceller.join();
    close(sink_fd);

    assert(cancelled.state == HairpinState::Unknown);
    assert(elapsed_ms < 250);
  }

  std::cout << "[PASS] TestProbeNatHairpinning\n";
}

// Local loopback TCP HTTP mock server for Captive Portal testing.
class MockHttpServer {
 public:
  MockHttpServer(std::string response, bool silent = false,
                 bool split_body = false)
      : response_(std::move(response)),
        silent_(silent),
        split_body_(split_body) {
    listen_fd_ = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    assert(listen_fd_ >= 0);
    int opt = 1;
    setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = 0;
    assert(inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr) == 1);
    assert(bind(listen_fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) ==
           0);
    assert(listen(listen_fd_, 8) == 0);
    socklen_t len = sizeof(addr);
    assert(getsockname(listen_fd_, reinterpret_cast<sockaddr*>(&addr), &len) ==
           0);
    port_ = ntohs(addr.sin_port);
    thread_ = std::thread([this]() { Serve(); });
  }

  ~MockHttpServer() {
    stop_.store(true);
    if (thread_.joinable()) thread_.join();
    if (listen_fd_ >= 0) close(listen_fd_);
  }

  uint16_t port() const { return port_; }

 private:
  void Serve() {
    while (!stop_.load()) {
      struct pollfd pfd {};
      pfd.fd = listen_fd_;
      pfd.events = POLLIN;
      if (poll(&pfd, 1, 20) <= 0) continue;

      sockaddr_in peer{};
      socklen_t peer_len = sizeof(peer);
      int client_fd =
          accept(listen_fd_, reinterpret_cast<sockaddr*>(&peer), &peer_len);
      if (client_fd < 0) continue;

      if (silent_) {
        while (!stop_.load()) {
          struct pollfd cpfd {};
          cpfd.fd = client_fd;
          cpfd.events = POLLIN;
          if (poll(&cpfd, 1, 20) > 0) {
            char sink[128];
            if (recv(client_fd, sink, sizeof(sink), 0) <= 0) break;
          }
        }
        close(client_fd);
        continue;
      }

      std::string req;
      char buf[256];
      while (!stop_.load() && req.find("\r\n\r\n") == std::string::npos &&
             req.size() < 2048) {
        struct pollfd cpfd {};
        cpfd.fd = client_fd;
        cpfd.events = POLLIN;
        if (poll(&cpfd, 1, 20) <= 0) continue;
        const ssize_t n = recv(client_fd, buf, sizeof(buf), 0);
        if (n <= 0) break;
        req.append(buf, static_cast<size_t>(n));
      }

      if (req.find("GET ") == 0) {
        if (split_body_) {
          const size_t split = response_.find("\r\n\r\n");
          if (split != std::string::npos) {
            const size_t hdr_len = split + 4;
            (void)send(client_fd, response_.data(), hdr_len, 0);
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            if (hdr_len < response_.size()) {
              (void)send(client_fd, response_.data() + hdr_len,
                         response_.size() - hdr_len, 0);
            }
          } else {
            (void)send(client_fd, response_.data(), response_.size(), 0);
          }
        } else {
          (void)send(client_fd, response_.data(), response_.size(), 0);
        }
      }
      close(client_fd);
    }
  }

  int listen_fd_ = -1;
  uint16_t port_ = 0;
  std::string response_;
  bool silent_ = false;
  bool split_body_ = false;
  std::atomic<bool> stop_{false};
  std::thread thread_;
};

void TestProbeStunConcurrentEarlyStop() {
  // 1. 4 servers (3 fast <10ms, 1 blackhole) with timeout=2000ms,
  //    enough_servers=3 -> early-stop returns in <600ms, collects all 3 fast
  //    responses, detects mapping_varies_by_dest, filters count==1 noise in
  //    stable_mapped, and populates extra_ips.
  {
    MockUdpStunServer s1([](const MockUdpStunServer::Request&) {
      MockUdpStunServer::Reply rep;
      rep.send = true;
      rep.mapped_ip = "203.0.113.10";
      rep.mapped_port = 41000;
      return rep;
    });
    MockUdpStunServer s2([](const MockUdpStunServer::Request&) {
      MockUdpStunServer::Reply rep;
      rep.send = true;
      rep.mapped_ip = "203.0.113.10";
      rep.mapped_port = 41000;
      return rep;
    });
    MockUdpStunServer s3([](const MockUdpStunServer::Request&) {
      std::this_thread::sleep_for(std::chrono::milliseconds(6));
      MockUdpStunServer::Reply rep;
      rep.send = true;
      rep.mapped_ip = "198.51.100.20";
      rep.mapped_port = 51234;
      return rep;
    });
    MockUdpStunServer blackhole([](const MockUdpStunServer::Request&) {
      return MockUdpStunServer::Reply{};
    });

    const auto t0 = std::chrono::steady_clock::now();
    const auto res = ProbeStunConcurrent(
        {{"127.0.0.1", s1.primary_port()},
         {"127.0.0.1", s2.primary_port()},
         {"127.0.0.1", s3.primary_port()},
         {"127.0.0.1", blackhole.primary_port()}},
        "127.0.0.1", 2000, 3);
    const auto wall_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now() - t0)
                             .count();

    assert(res.udp_reachable);
    assert(wall_ms < 600);
    assert(res.elapsed_ms < 600);
    assert(res.observations.size() == 3);
    assert(res.observations[0].sequence == 1);
    assert(res.observations[1].sequence == 2);
    assert(res.observations[2].sequence == 3);
    assert(res.mapping_varies_by_dest);
    assert(res.best_mapped.ip == "203.0.113.10");
    assert(res.best_mapped.port == 41000);
    // Count==1 noise (198.51.100.20:51234) is excluded from stable_mapped.
    assert(res.stable_mapped.size() == 1);
    assert(res.stable_mapped[0].ip == "203.0.113.10");
    assert(res.stable_mapped[0].port == 41000);
    assert(res.extra_ips.size() == 1);
    assert(res.extra_ips[0] == "198.51.100.20");
  }

  // 2. Multi-egress stable pool preserved (2 distinct endpoints seen count==2,
  //    plus 1 noise seen count==1).
  {
    MockUdpStunServer s1([](const MockUdpStunServer::Request&) {
      MockUdpStunServer::Reply rep;
      rep.send = true;
      rep.mapped_ip = "203.0.113.10";
      rep.mapped_port = 41000;
      return rep;
    });
    MockUdpStunServer s2([](const MockUdpStunServer::Request&) {
      MockUdpStunServer::Reply rep;
      rep.send = true;
      rep.mapped_ip = "203.0.113.10";
      rep.mapped_port = 41000;
      return rep;
    });
    MockUdpStunServer s3([](const MockUdpStunServer::Request&) {
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
      MockUdpStunServer::Reply rep;
      rep.send = true;
      rep.mapped_ip = "198.51.100.30";
      rep.mapped_port = 42000;
      return rep;
    });
    MockUdpStunServer s4([](const MockUdpStunServer::Request&) {
      std::this_thread::sleep_for(std::chrono::milliseconds(6));
      MockUdpStunServer::Reply rep;
      rep.send = true;
      rep.mapped_ip = "198.51.100.30";
      rep.mapped_port = 42000;
      return rep;
    });
    MockUdpStunServer s5([](const MockUdpStunServer::Request&) {
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
      MockUdpStunServer::Reply rep;
      rep.send = true;
      rep.mapped_ip = "203.0.113.99";
      rep.mapped_port = 55555;
      return rep;
    });

    const auto res = ProbeStunConcurrent(
        {{"127.0.0.1", s1.primary_port()},
         {"127.0.0.1", s2.primary_port()},
         {"127.0.0.1", s3.primary_port()},
         {"127.0.0.1", s4.primary_port()},
         {"127.0.0.1", s5.primary_port()}},
        "127.0.0.1", 1500, 5);
    assert(res.udp_reachable);
    assert(res.observations.size() == 5);
    assert(res.best_mapped.ip == "203.0.113.10");
    assert(res.best_mapped.port == 41000);
    assert(res.stable_mapped.size() == 2);
    assert(res.stable_mapped[0].ip == "203.0.113.10");
    assert(res.stable_mapped[1].ip == "198.51.100.30");
    assert(res.stable_mapped[1].port == 42000);
    assert(res.extra_ips.size() == 2);
  }

  // 3. Staggered retry recovers from initial packet drop + fast cancellation.
  {
    std::atomic<int> hits{0};
    MockUdpStunServer flaky([&](const MockUdpStunServer::Request&) {
      MockUdpStunServer::Reply rep;
      if (hits.fetch_add(1) >= 1) {
        rep.send = true;
        rep.mapped_ip = "203.0.113.55";
        rep.mapped_port = 44000;
      }
      return rep;
    });

    const auto res = ProbeStunConcurrent(
        {{"127.0.0.1", flaky.primary_port()}}, "127.0.0.1", 800, 1);
    assert(res.udp_reachable);
    assert(res.observations.size() == 1);
    assert(res.best_mapped.ip == "203.0.113.55");
    assert(res.best_mapped.port == 44000);
    assert(!res.mapping_varies_by_dest);

    MockUdpStunServer silent([](const MockUdpStunServer::Request&) {
      return MockUdpStunServer::Reply{};
    });
    std::atomic<bool> cancel{false};
    std::thread canceller([&]() {
      std::this_thread::sleep_for(std::chrono::milliseconds(40));
      cancel.store(true, std::memory_order_release);
    });
    const auto t0 = std::chrono::steady_clock::now();
    const auto cancelled = ProbeStunConcurrent(
        {{"127.0.0.1", silent.primary_port()}}, "127.0.0.1", 2000, 1, &cancel);
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now() - t0)
                             .count();
    canceller.join();
    assert(!cancelled.udp_reachable);
    assert(elapsed < 250);
  }

  std::cout << "[PASS] TestProbeStunConcurrentEarlyStop\n";
}

void TestProbeCaptivePortal() {
  const auto defaults = DefaultCaptivePortalTargets();
  assert(defaults.size() >= 2);
  assert(std::string(CaptivePortalStateName(CaptivePortalState::Unknown)) ==
         "unknown");
  assert(std::string(CaptivePortalStateName(CaptivePortalState::Clear)) ==
         "clear");
  assert(std::string(CaptivePortalStateName(CaptivePortalState::Detected)) ==
         "detected");

  // 1. HTTP 204 No Content -> Clear.
  {
    MockHttpServer srv("HTTP/1.1 204 No Content\r\n\r\n");
    const auto res =
        ProbeCaptivePortal({{"127.0.0.1", srv.port(), "/generate_204"}}, 1000);
    assert(res.state == CaptivePortalState::Clear);
    assert(res.http_status == 204);
  }

  // 2. HTTP 302 Redirect -> Detected + redirect_location extracted.
  {
    MockHttpServer srv(
        "HTTP/1.1 302 Found\r\n"
        "Location: http://portal.hotel.local/login\r\n\r\n");
    const auto res =
        ProbeCaptivePortal({{"127.0.0.1", srv.port(), "/generate_204"}}, 1000);
    assert(res.state == CaptivePortalState::Detected);
    assert(res.http_status == 302);
    assert(res.redirect_location == "http://portal.hotel.local/login");
  }

  // 3. HTTP 200 with HTML body (split headers + body) -> Detected.
  {
    MockHttpServer srv(
        "HTTP/1.1 200 OK\r\n"
        "Content-Length: 18\r\n\r\n"
        "<html>Login</html>",
        false, true);
    const auto res =
        ProbeCaptivePortal({{"127.0.0.1", srv.port(), "/generate_204"}}, 1000);
    assert(res.state == CaptivePortalState::Detected);
    assert(res.http_status == 200);
  }

  // 4. HTTP 200 without Content-Length but with split HTML body -> Detected.
  {
    MockHttpServer srv("HTTP/1.1 200 OK\r\n\r\n<html>Portal</html>", false,
                       true);
    const auto res =
        ProbeCaptivePortal({{"127.0.0.1", srv.port(), "/generate_204"}}, 1000);
    assert(res.state == CaptivePortalState::Detected);
    assert(res.http_status == 200);
  }

  // 5. Fallback from closed port to clear target + fast cancellation.
  {
    const uint16_t closed_port = FindClosedLoopbackTcpPort();
    MockHttpServer clear_srv("HTTP/1.1 204 No Content\r\n\r\n");
    const auto res = ProbeCaptivePortal(
        {{"127.0.0.1", closed_port, "/generate_204"},
         {"127.0.0.1", clear_srv.port(), "/generate_204"}},
        1000);
    assert(res.state == CaptivePortalState::Clear);
    assert(res.http_status == 204);

    MockHttpServer silent("", true);
    std::atomic<bool> cancel{false};
    std::thread canceller([&]() {
      std::this_thread::sleep_for(std::chrono::milliseconds(40));
      cancel.store(true, std::memory_order_release);
    });
    const auto t0 = std::chrono::steady_clock::now();
    const auto cancelled = ProbeCaptivePortal(
        {{"127.0.0.1", silent.port(), "/generate_204"}}, 2000, &cancel);
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now() - t0)
                             .count();
    canceller.join();
    assert(cancelled.state == CaptivePortalState::Unknown);
    assert(elapsed < 250);
  }

  std::cout << "[PASS] TestProbeCaptivePortal\n";
}

void TestComputeNatDepthFromHops() {
  // 1. Direct public IP at hop 1 -> 0 NAT layers.
  {
    const auto r = ComputeNatDepthFromHops({"198.51.100.1", "203.0.113.1"});
    assert(r.nat_hops == 0);
    assert(!r.double_nat);
    assert(r.recommended_low_ttl == 0);
  }
  // 2. Single home NAT (192.168.1.1 -> public ISP router).
  {
    const auto r = ComputeNatDepthFromHops({"192.168.1.1", "198.51.100.1"});
    assert(r.nat_hops == 1);
    assert(!r.double_nat);
    assert(r.recommended_low_ttl == 2);
  }
  // 3. Double NAT (home router + carrier CGNAT 100.64.x.x -> public).
  {
    const auto r = ComputeNatDepthFromHops(
        {"192.168.0.1", "100.64.91.1", "198.51.100.1"});
    assert(r.nat_hops == 2);
    assert(r.double_nat);
    assert(r.recommended_low_ttl == 3);
  }
  // 4. Silent hop-1 router (ICMP blocked) + hop-2 CGNAT -> still detects 2 hops!
  {
    const auto r =
        ComputeNatDepthFromHops({"", "100.64.91.1", "198.51.100.1"});
    assert(r.nat_hops == 2);
    assert(r.double_nat);
    assert(r.recommended_low_ttl == 3);
  }
  // 5. Triple NAT (office VLAN -> campus NAT -> carrier CGNAT -> public).
  {
    const auto r = ComputeNatDepthFromHops(
        {"10.10.0.1", "172.16.0.1", "100.64.12.1", "203.0.113.5"});
    assert(r.nat_hops == 3);
    assert(r.double_nat);
    assert(r.recommended_low_ttl == 4);
  }
  // 6. All silent / loopback -> unknown (0).
  {
    const auto r = ComputeNatDepthFromHops({"", "127.0.0.1", ""});
    assert(r.nat_hops == 0);
    assert(!r.double_nat);
    assert(r.recommended_low_ttl == 0);
  }

  std::cout << "[PASS] TestComputeNatDepthFromHops\n";
}

void TestDnsPoisoningAndEcmp16Pool() {
  // C7: DNS poisoning filter rejects loopback, unspecified, RFC1918, link-local,
  // ULA, while permitting public IPv4, RFC 5737 TEST-NET, and global IPv6.
  assert(!IsSafeDnsResolvedIp("127.0.0.1"));
  assert(!IsSafeDnsResolvedIp("127.255.0.1"));
  assert(!IsSafeDnsResolvedIp("0.0.0.0"));
  assert(!IsSafeDnsResolvedIp("::1"));
  assert(!IsSafeDnsResolvedIp("::"));
  assert(!IsSafeDnsResolvedIp("10.0.0.1"));
  assert(!IsSafeDnsResolvedIp("172.16.0.1"));
  assert(!IsSafeDnsResolvedIp("192.168.1.1"));
  assert(!IsSafeDnsResolvedIp("169.254.1.1"));
  assert(!IsSafeDnsResolvedIp("fe80::1"));
  assert(!IsSafeDnsResolvedIp("fc00::1"));
  assert(IsSafeDnsResolvedIp("192.0.2.1"));
  assert(IsSafeDnsResolvedIp("198.51.100.1"));
  assert(IsSafeDnsResolvedIp("203.0.113.1"));
  assert(IsSafeDnsResolvedIp("8.8.8.8"));
  assert(IsSafeDnsResolvedIp("2001:db8::1"));

  // C8: 10-IP ECMP pool via ProbeStunConcurrent discovers all 10 IPs (1 best +
  // 9 extra_ips, no longer capped at 3!).
  std::vector<std::unique_ptr<MockUdpStunServer>> servers;
  std::vector<StunEndpoint> eps;
  for (int i = 0; i < 10; ++i) {
    const std::string ip = "198.51.100." + std::to_string(10 + i);
    const uint16_t port = static_cast<uint16_t>(41000 + i);
    servers.push_back(std::make_unique<MockUdpStunServer>(
        [ip, port](const MockUdpStunServer::Request&) {
          MockUdpStunServer::Reply rep;
          rep.send = true;
          rep.mapped_ip = ip;
          rep.mapped_port = port;
          return rep;
        }));
    eps.push_back({"127.0.0.1", servers.back()->primary_port()});
  }
  const auto ecmp_res = ProbeStunConcurrent(eps, "127.0.0.1", 1500, 10);
  assert(ecmp_res.udp_reachable);
  assert(ecmp_res.observations.size() == 10);
  assert(ecmp_res.extra_ips.size() == 9);

  // B5: Concurrent ProbeTcpStun succeeds when 4 silent servers sit ahead of 2
  // responsive servers (previously sequential timeout division starved them!).
  {
    MockTcpStunServer silent1("203.0.113.91", 55001, true);
    MockTcpStunServer silent2("203.0.113.92", 55002, true);
    MockTcpStunServer silent3("203.0.113.93", 55003, true);
    MockTcpStunServer silent4("203.0.113.94", 55004, true);
    MockTcpStunServer live1("203.0.113.70", 54700);
    MockTcpStunServer live2("203.0.113.70", 54700);
    const auto t0 = std::chrono::steady_clock::now();
    const auto tcp_res = ProbeTcpStun(
        {{"127.0.0.1", silent1.port()},
         {"127.0.0.1", silent2.port()},
         {"127.0.0.1", silent3.port()},
         {"127.0.0.1", silent4.port()},
         {"127.0.0.1", live1.port()},
         {"127.0.0.1", live2.port()}},
        "127.0.0.1", 0, 1000);
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now() - t0)
                             .count();
    assert(tcp_res.nat_type == TcpNatType::Cone);
    assert(tcp_res.successful_servers == 2);
    assert(tcp_res.mapped_ip == "203.0.113.70" && tcp_res.mapped_port == 54700);
    assert(elapsed < 1200);
  }

  std::cout << "[PASS] TestDnsPoisoningAndEcmp16Pool\n";
}

void TestProbeStunConcurrentMultiPortEcmpDiscovery() {
  // 1. Symmetric CGNAT with a 4-IP egress pool behind a firewall where only 2
  //    STUN servers respond (+ 2 silent servers): multi-port ECMP burst in
  //    ProbeStunConcurrent must reveal all 4 public IPs without touching
  //    observations.size() (which stays 2).
  {
    const std::array<std::string, 4> pool = {
        "198.51.100.26", "198.51.100.52", "198.51.100.189", "198.51.100.213"};
    std::mutex mu;
    std::map<uint16_t, size_t> port_to_slot;
    size_t next_slot = 0;
    auto assign_ip = [&](uint16_t client_port, size_t server_bias) {
      std::lock_guard<std::mutex> lock(mu);
      auto it = port_to_slot.find(client_port);
      if (it == port_to_slot.end()) {
        it = port_to_slot.emplace(client_port, next_slot++).first;
      }
      return pool[(it->second + server_bias) % pool.size()];
    };

    MockUdpStunServer s1([&](const MockUdpStunServer::Request& req) {
      MockUdpStunServer::Reply rep;
      rep.send = true;
      rep.mapped_ip = assign_ip(req.peer_port, 0);
      rep.mapped_port = static_cast<uint16_t>(30000 + (req.peer_port % 1000));
      return rep;
    });
    MockUdpStunServer s2([&](const MockUdpStunServer::Request& req) {
      MockUdpStunServer::Reply rep;
      rep.send = true;
      rep.mapped_ip = assign_ip(req.peer_port, 1);
      rep.mapped_port = static_cast<uint16_t>(40000 + (req.peer_port % 1000));
      return rep;
    });
    MockUdpStunServer silent1([](const MockUdpStunServer::Request&) {
      return MockUdpStunServer::Reply{};
    });
    MockUdpStunServer silent2([](const MockUdpStunServer::Request&) {
      return MockUdpStunServer::Reply{};
    });

    const auto res = ProbeStunConcurrent(
        {{"127.0.0.1", s1.primary_port()},
         {"127.0.0.1", s2.primary_port()},
         {"127.0.0.1", silent1.primary_port()},
         {"127.0.0.1", silent2.primary_port()}},
        "127.0.0.1", 600, 3);
    assert(res.udp_reachable);
    assert(res.mapping_varies_by_dest);
    assert(res.observations.size() == 2);
    std::set<std::string> all_discovered;
    all_discovered.insert(res.best_mapped.ip);
    for (const auto& ip : res.extra_ips) all_discovered.insert(ip);
    assert(all_discovered.size() == 4);
    for (const auto& expected : pool) {
      assert(all_discovered.count(expected) == 1);
    }
  }

  // 2. Normal Cone NAT (mapping_varies_by_dest == false) must NOT trigger any
  //    extra multi-port STUN requests (zero overhead).
  {
    std::atomic<int> hits1{0};
    std::atomic<int> hits2{0};
    MockUdpStunServer c1([&](const MockUdpStunServer::Request&) {
      hits1.fetch_add(1);
      MockUdpStunServer::Reply rep;
      rep.send = true;
      rep.mapped_ip = "203.0.113.40";
      rep.mapped_port = 52222;
      return rep;
    });
    MockUdpStunServer c2([&](const MockUdpStunServer::Request&) {
      hits2.fetch_add(1);
      MockUdpStunServer::Reply rep;
      rep.send = true;
      rep.mapped_ip = "203.0.113.40";
      rep.mapped_port = 52222;
      return rep;
    });
    const auto cone_res = ProbeStunConcurrent(
        {{"127.0.0.1", c1.primary_port()}, {"127.0.0.1", c2.primary_port()}},
        "127.0.0.1", 500, 2);
    assert(cone_res.udp_reachable);
    assert(!cone_res.mapping_varies_by_dest);
    assert(cone_res.extra_ips.empty());
    assert(hits1.load() == 1 && hits2.load() == 1);
  }

  std::cout << "[PASS] TestProbeStunConcurrentMultiPortEcmpDiscovery\n";
}

void TestCrossSocketGuardConeProtectionAndTransientUdpBlocked() {
  // 1. Bug 2: ShouldPromoteCrossSocketLinear permits genuine linear symmetric
  //    NATs (including single-STUN and 1 moderate background spike) while
  //    blocking false promotion on multi-egress / irregular / random NATs.
  {
    CrossSocketStepResult linear_ok;
    linear_ok.confirmed = true;
    linear_ok.linear = true;
    linear_ok.port_step = 2;
    linear_ok.port_jitter = 0;
    linear_ok.port_preserving = false;
    linear_ok.samples = {{"203.0.113.20", 40000},
                         {"203.0.113.20", 40002},
                         {"203.0.113.20", 40004},
                         {"203.0.113.20", 40006}};

    ConcurrentStunProbeResult conc_single;
    conc_single.udp_reachable = true;
    conc_single.best_mapped = {"203.0.113.20", 39998};
    StunServerObservation o1;
    o1.mapped = {"203.0.113.20", 39998};
    conc_single.observations.push_back(o1);

    PunchMappingSnapshot single_snap;
    single_snap.socket = 1;
    single_snap.generation = 1;
    single_snap.local_ip = "10.0.0.10";
    single_snap.local_port = 51000;
    single_snap.addr_family = 4;
    single_snap.samples.push_back(
        {1, 1, "192.0.2.1", "203.0.113.20", 3478, 39998, 1000, 1});

    assert(IceAgent::ShouldPromoteCrossSocketLinear(
        linear_ok, /*single_stun=*/true, &conc_single, single_snap));

    // Genuine linear NAT with 1 moderate same-sign spike (+58) still passes.
    CrossSocketStepResult linear_spike = linear_ok;
    linear_spike.samples = {{"203.0.113.20", 40000},
                            {"203.0.113.20", 40002},
                            {"203.0.113.20", 40060},
                            {"203.0.113.20", 40062}};
    assert(IceAgent::ShouldPromoteCrossSocketLinear(
        linear_spike, false, &conc_single, single_snap));

    // Multi-egress live conc.extra_ips blocks false linear promotion.
    ConcurrentStunProbeResult conc_ecmp = conc_single;
    conc_ecmp.extra_ips.push_back("198.51.100.26");
    assert(!IceAgent::ShouldPromoteCrossSocketLinear(
        linear_ok, false, &conc_ecmp, single_snap));

    // Cached multi-egress gateway blocks false promotion even when live probe
    // had packet drops (conc.extra_ips empty).
    NatGatewayProfile ecmp_profile;
    ecmp_profile.preferred_local_ip = "10.0.0.10";
    ecmp_profile.known_egress_ips = {"203.0.113.20", "198.51.100.26"};
    assert(!IceAgent::ShouldPromoteCrossSocketLinear(
        linear_ok, true, &conc_single, single_snap, ecmp_profile));

    // Cached random-symmetric rejects noisy jitter > 0 fit.
    NatGatewayProfile random_profile;
    random_profile.preferred_local_ip = "10.0.0.10";
    random_profile.nat_type = "random-symmetric";
    CrossSocketStepResult noisy_step = linear_ok;
    noisy_step.port_jitter = 1;
    assert(!IceAgent::ShouldPromoteCrossSocketLinear(
        noisy_step, false, &conc_single, single_snap, random_profile));

    // Accidental 2-of-3 match with huge random outlier in step_res.samples.
    CrossSocketStepResult accidental_2of3 = linear_ok;
    accidental_2of3.port_jitter = 1;
    accidental_2of3.samples = {{"203.0.113.20", 40000},
                               {"203.0.113.20", 40002},
                               {"203.0.113.20", 40003},
                               {"203.0.113.20", 18421}};
    assert(!IceAgent::ShouldPromoteCrossSocketLinear(
        accidental_2of3, true, &conc_single, single_snap));

    // Same-socket same-IP large port jump contradicts small linear step.
    PunchMappingSnapshot irregular_snap = single_snap;
    irregular_snap.samples.push_back(
        {1, 1, "192.0.2.2", "203.0.113.20", 3478, 54123, 1100, 2});
    assert(!IceAgent::ShouldPromoteCrossSocketLinear(
        linear_ok, false, &conc_single, irregular_snap));
  }

  // 2. Bug 4: IsConfirmedStableConeSnapshot protects verified real libnice
  //    Cone NAT snapshots from ephemeral probe port clobbering / linear
  //    reclassification while still allowing refresh on actual WAN IP change.
  {
    PunchMappingSnapshot cone_snap;
    cone_snap.socket = 7;
    cone_snap.generation = 1;
    cone_snap.local_ip = "192.168.0.104";
    cone_snap.local_port = 64122;
    cone_snap.addr_family = 4;
    cone_snap.samples.push_back(
        {7, 1, "192.0.2.1", "198.51.100.151", 3478, 24518, 1000, 1});
    cone_snap.samples.push_back(
        {7, 1, "192.0.2.2", "198.51.100.151", 3478, 24518, 1050, 2});

    assert(IceAgent::IsConfirmedStableConeSnapshot(cone_snap, "198.51.100.151"));
    // WAN IP changed (roam/rebind) -> returns false so snapshot refreshes.
    assert(!IceAgent::IsConfirmedStableConeSnapshot(cone_snap, "198.51.100.200"));
    // Cross-socket linear promotion MUST be rejected on confirmed Cone NAT.
    CrossSocketStepResult cone_seq_step;
    cone_seq_step.confirmed = true;
    cone_seq_step.linear = true;
    cone_seq_step.port_step = 1;
    cone_seq_step.port_preserving = false;
    cone_seq_step.samples = {{"198.51.100.151", 24542},
                             {"198.51.100.151", 24543},
                             {"198.51.100.151", 24544},
                             {"198.51.100.151", 24545}};
    assert(!IceAgent::ShouldPromoteCrossSocketLinear(
        cone_seq_step, false, nullptr, cone_snap));

    // Symmetric snapshot is not Cone.
    PunchMappingSnapshot sym_snap = cone_snap;
    sym_snap.samples[1].mapped_port = 48122;
    assert(!IceAgent::IsConfirmedStableConeSnapshot(sym_snap, "198.51.100.151"));
  }

  // 3. Bug 5: Transient aux STUN timeout must NOT mark local_udp_blocked when
  //    real libnice UDP STUN samples are already present, while true UDP block
  //    (no live samples, only synthetic/expired or empty) still marks blocked.
  {
    const int64_t now_mono = 100000;
    std::map<std::string, PunchMappingSnapshot> snaps;
    assert(!IceAgent::HasFreshLibniceUdpStunSample(snaps, now_mono, 60000));
    assert(IceAgent::ShouldMarkLocalUdpBlocked(false, false));

    // Synthetic / portmap snapshots do not prove libnice UDP STUN works.
    PunchMappingSnapshot synth;
    synth.addr_family = 4;
    synth.samples.push_back(
        {1, 1, "192.0.2.1", "198.51.100.1", 3478, 50000, now_mono - 100, 1});
    snaps["nic/192.168.0.104:64122"] = synth;
    snaps["portmap/192.168.0.104:64122"] = synth;
    assert(!IceAgent::HasFreshLibniceUdpStunSample(snaps, now_mono, 60000));

    // Expired real snapshot (> 60s) does not count as fresh.
    PunchMappingSnapshot expired_real = synth;
    expired_real.samples[0].received_ms = now_mono - 70000;
    snaps["1/1/192.168.0.104:64122"] = expired_real;
    assert(!IceAgent::HasFreshLibniceUdpStunSample(snaps, now_mono, 60000));

    // Fresh real libnice UDP STUN sample suppresses false local_udp_blocked.
    snaps["1/1/192.168.0.104:64122"].samples[0].received_ms = now_mono - 500;
    const bool has_fresh =
        IceAgent::HasFreshLibniceUdpStunSample(snaps, now_mono, 60000);
    assert(has_fresh);
    assert(!IceAgent::ShouldMarkLocalUdpBlocked(false, has_fresh));
    assert(!IceAgent::ShouldMarkLocalUdpBlocked(true, false));
  }

  std::cout << "[PASS] TestCrossSocketGuardConeProtectionAndTransientUdpBlocked\n";
}

}  // namespace

int main() {
  TestStunCodec();
  TestProbeNatFilter();
  TestProbeCrossSocketStep();
  TestRefreshFreshMappedEndpoint();
  TestProbeTcpStun();
  TestProbeTcpStunLinearSymmetric();
  TestProbeNatHairpinning();
  TestProbeStunConcurrentEarlyStop();
  TestProbeCaptivePortal();
  TestComputeNatDepthFromHops();
  TestDnsPoisoningAndEcmp16Pool();
  TestProbeStunConcurrentMultiPortEcmpDiscovery();
  TestCrossSocketGuardConeProtectionAndTransientUdpBlocked();
  std::cout << "ALL STUN PROBE TESTS PASSED!\n";
  return 0;
}
