/*
 * Full-stack two-peer loopback E2E stress test exercising real libnice 0.1.24,
 * real IceAgent, real OpenSSL DTLS 1.2+, real RFC 7714 AES-128-GCM SRTP/SRTCP,
 * real IOStatistics, real RouteQualityMonitor, real PunchRuntime, a local
 * programmable lossy/capture/replay UDP relay, and a local RFC 5389 STUN
 * responder across all 6 production resilience scenarios.
 */

#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <glib.h>
#include <openssl/evp.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <iostream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "ice_agent.h"
#include "ice_utils.h"
#include "io_statistics.h"
#include "nice/agent.h"
#include "nice/punch.h"
#include "punch_protocol.h"
#include "route_quality_monitor.h"
#include "stun_probe.h"

#undef NDEBUG
#include <cassert>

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

bool IsStunPacket(const uint8_t* data, size_t len) {
  return data && len >= 20 && (data[0] & 0xC0u) == 0 &&
         data[4] == 0x21 && data[5] == 0x12 && data[6] == 0xA4 &&
         data[7] == 0x42;
}

bool IsStunBindingRequest(const uint8_t* data, size_t len) {
  return IsStunPacket(data, len) && data[0] == 0x00 && data[1] == 0x01;
}

bool IsDtlsPacket(const uint8_t* data, size_t len) {
  return data && len >= 13 && data[0] >= 20 && data[0] <= 63;
}

bool IsRtpOrRtcpPacket(const uint8_t* data, size_t len) {
  return data && len >= 12 && (data[0] & 0xC0u) == 0x80u;
}

bool IsRtcpPacket(const uint8_t* data, size_t len) {
  if (!data || len < 8 || (data[0] & 0xC0u) != 0x80u) return false;
  const uint8_t pt = data[1];
  return pt >= 200 && pt <= 207;
}

// =============================================================================
// Real RFC 7714 AES-128-GCM SRTP / SRTCP Engine built on OpenSSL EVP_aes_128_gcm
// using keys exported directly from IceAgent's live DTLS 1.2+ handshake.
// =============================================================================
class OpenSslGcmSrtp {
 public:
  static constexpr size_t kGcmTagLen = 16;

  void Configure(const std::vector<uint8_t>& local_key,
                 const std::vector<uint8_t>& local_salt,
                 const std::vector<uint8_t>& remote_key,
                 const std::vector<uint8_t>& remote_salt) {
    assert(local_key.size() == 16 && local_salt.size() == 12);
    assert(remote_key.size() == 16 && remote_salt.size() == 12);
    {
      std::lock_guard<std::mutex> lk(tx_mu_);
      std::memcpy(tx_key_.data(), local_key.data(), 16);
      std::memcpy(tx_salt_.data(), local_salt.data(), 12);
      tx_srtcp_index_ = 1;
    }
    {
      std::lock_guard<std::mutex> lk(rx_mu_);
      std::memcpy(rx_key_.data(), remote_key.data(), 16);
      std::memcpy(rx_salt_.data(), remote_salt.data(), 12);
    }
    active_.store(true, std::memory_order_release);
  }

  bool IsActive() const { return active_.load(std::memory_order_acquire); }

  // RFC 7714 Section 8.1 SRTP AES-128-GCM protect.
  bool ProtectRtp(const std::vector<uint8_t>& plain_rtp,
                  std::vector<uint8_t>& out_srtp) {
    if (!IsActive() || plain_rtp.size() < 12) return false;
    std::lock_guard<std::mutex> lk(tx_mu_);
    const size_t hdr_len = RtpHeaderLen(plain_rtp.data(), plain_rtp.size());
    if (hdr_len == 0 || hdr_len > plain_rtp.size()) return false;
    const uint16_t seq = ReadBe16(plain_rtp.data() + 2);
    const uint32_t ssrc = ReadBe32(plain_rtp.data() + 8);
    uint8_t iv[12]{};
    BuildRtpIv(tx_salt_.data(), ssrc, /*roc=*/0, seq, iv);
    return EncryptGcm(tx_key_.data(), iv, plain_rtp.data(), hdr_len,
                      plain_rtp.data() + hdr_len, plain_rtp.size() - hdr_len,
                      out_srtp);
  }

  // RFC 7714 Section 8.1 SRTP AES-128-GCM unprotect + authenticate.
  bool UnprotectRtp(const uint8_t* srtp, size_t len,
                    std::vector<uint8_t>& out_plain) {
    if (!IsActive() || !srtp || len < 12 + kGcmTagLen) return false;
    std::lock_guard<std::mutex> lk(rx_mu_);
    const size_t hdr_len = RtpHeaderLen(srtp, len - kGcmTagLen);
    if (hdr_len == 0 || hdr_len + kGcmTagLen > len) return false;
    const uint16_t seq = ReadBe16(srtp + 2);
    const uint32_t ssrc = ReadBe32(srtp + 8);
    uint8_t iv[12]{};
    BuildRtpIv(rx_salt_.data(), ssrc, /*roc=*/0, seq, iv);
    return DecryptGcm(rx_key_.data(), iv, srtp, hdr_len, srtp + hdr_len,
                      len - hdr_len - kGcmTagLen, srtp + len - kGcmTagLen,
                      out_plain);
  }

  // RFC 7714 Section 9.1 SRTCP AES-128-GCM protect.
  bool ProtectRtcp(const std::vector<uint8_t>& plain_rtcp,
                   std::vector<uint8_t>& out_srtcp) {
    if (!IsActive() || plain_rtcp.size() < 8) return false;
    std::lock_guard<std::mutex> lk(tx_mu_);
    const uint32_t ssrc = ReadBe32(plain_rtcp.data() + 4);
    const uint32_t idx = tx_srtcp_index_++;
    const uint32_t e_idx = 0x80000000u | (idx & 0x7FFFFFFFu);
    uint8_t iv[12]{};
    BuildRtcpIv(tx_salt_.data(), ssrc, idx & 0x7FFFFFFFu, iv);

    // AAD = 8-byte RTCP header || 4-byte (E || SRTCP index).
    uint8_t aad[12]{};
    std::memcpy(aad, plain_rtcp.data(), 8);
    WriteBe32(aad + 8, e_idx);

    EVP_CIPHER_CTX* ctx = EVP_CIPHER_CTX_new();
    if (!ctx) return false;
    bool ok = false;
    const size_t pt_len = plain_rtcp.size() - 8;
    out_srtcp.resize(8 + pt_len + kGcmTagLen + 4);
    std::memcpy(out_srtcp.data(), plain_rtcp.data(), 8);
    int outl = 0;
    int finl = 0;
    if (EVP_EncryptInit_ex(ctx, EVP_aes_128_gcm(), nullptr, nullptr, nullptr) == 1 &&
        EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_IVLEN, 12, nullptr) == 1 &&
        EVP_EncryptInit_ex(ctx, nullptr, nullptr, tx_key_.data(), iv) == 1 &&
        EVP_EncryptUpdate(ctx, nullptr, &outl, aad, sizeof(aad)) == 1 &&
        (pt_len == 0 ||
         EVP_EncryptUpdate(ctx, out_srtcp.data() + 8, &outl,
                           plain_rtcp.data() + 8, static_cast<int>(pt_len)) == 1) &&
        EVP_EncryptFinal_ex(ctx, out_srtcp.data() + 8 + outl, &finl) == 1 &&
        EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_GET_TAG, kGcmTagLen,
                            out_srtcp.data() + 8 + pt_len) == 1) {
      WriteBe32(out_srtcp.data() + 8 + pt_len + kGcmTagLen, e_idx);
      ok = true;
    }
    EVP_CIPHER_CTX_free(ctx);
    return ok;
  }

  // RFC 7714 Section 9.1 SRTCP AES-128-GCM unprotect + authenticate.
  bool UnprotectRtcp(const uint8_t* srtcp, size_t len,
                     std::vector<uint8_t>& out_plain) {
    if (!IsActive() || !srtcp || len < 8 + kGcmTagLen + 4) return false;
    std::lock_guard<std::mutex> lk(rx_mu_);
    const uint32_t ssrc = ReadBe32(srtcp + 4);
    const uint32_t e_idx = ReadBe32(srtcp + len - 4);
    if ((e_idx & 0x80000000u) == 0) return false;
    const uint32_t idx = e_idx & 0x7FFFFFFFu;
    uint8_t iv[12]{};
    BuildRtcpIv(rx_salt_.data(), ssrc, idx, iv);

    uint8_t aad[12]{};
    std::memcpy(aad, srtcp, 8);
    WriteBe32(aad + 8, e_idx);

    const size_t ct_len = len - 8 - kGcmTagLen - 4;
    const uint8_t* tag = srtcp + 8 + ct_len;

    EVP_CIPHER_CTX* ctx = EVP_CIPHER_CTX_new();
    if (!ctx) return false;
    out_plain.resize(8 + ct_len);
    std::memcpy(out_plain.data(), srtcp, 8);
    int outl = 0;
    int finl = 0;
    bool ok = false;
    if (EVP_DecryptInit_ex(ctx, EVP_aes_128_gcm(), nullptr, nullptr, nullptr) == 1 &&
        EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_IVLEN, 12, nullptr) == 1 &&
        EVP_DecryptInit_ex(ctx, nullptr, nullptr, rx_key_.data(), iv) == 1 &&
        EVP_DecryptUpdate(ctx, nullptr, &outl, aad, sizeof(aad)) == 1 &&
        (ct_len == 0 ||
         EVP_DecryptUpdate(ctx, out_plain.data() + 8, &outl, srtcp + 8,
                           static_cast<int>(ct_len)) == 1) &&
        EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_TAG, kGcmTagLen,
                            const_cast<uint8_t*>(tag)) == 1 &&
        EVP_DecryptFinal_ex(ctx, out_plain.data() + 8 + outl, &finl) == 1) {
      ok = true;
    }
    EVP_CIPHER_CTX_free(ctx);
    return ok;
  }

 private:
  static size_t RtpHeaderLen(const uint8_t* rtp, size_t len) {
    if (len < 12) return 0;
    const size_t cc = rtp[0] & 0x0Fu;
    size_t hdr = 12 + cc * 4;
    if (hdr > len) return 0;
    if ((rtp[0] & 0x10u) != 0) {
      if (hdr + 4 > len) return 0;
      const uint16_t ext_words = ReadBe16(rtp + hdr + 2);
      hdr += 4 + static_cast<size_t>(ext_words) * 4;
      if (hdr > len) return 0;
    }
    return hdr;
  }

  static void BuildRtpIv(const uint8_t salt[12], uint32_t ssrc, uint32_t roc,
                         uint16_t seq, uint8_t iv[12]) {
    uint8_t counter[12]{};
    WriteBe32(counter + 2, ssrc);
    WriteBe32(counter + 6, roc);
    WriteBe16(counter + 10, seq);
    for (size_t i = 0; i < 12; ++i) iv[i] = salt[i] ^ counter[i];
  }

  static void BuildRtcpIv(const uint8_t salt[12], uint32_t ssrc, uint32_t idx,
                          uint8_t iv[12]) {
    uint8_t counter[12]{};
    WriteBe32(counter + 2, ssrc);
    WriteBe32(counter + 8, idx);
    for (size_t i = 0; i < 12; ++i) iv[i] = salt[i] ^ counter[i];
  }

  static bool EncryptGcm(const uint8_t key[16], const uint8_t iv[12],
                         const uint8_t* hdr, size_t hdr_len,
                         const uint8_t* pt, size_t pt_len,
                         std::vector<uint8_t>& out) {
    EVP_CIPHER_CTX* ctx = EVP_CIPHER_CTX_new();
    if (!ctx) return false;
    out.resize(hdr_len + pt_len + kGcmTagLen);
    std::memcpy(out.data(), hdr, hdr_len);
    int outl = 0;
    int finl = 0;
    bool ok = false;
    if (EVP_EncryptInit_ex(ctx, EVP_aes_128_gcm(), nullptr, nullptr, nullptr) == 1 &&
        EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_IVLEN, 12, nullptr) == 1 &&
        EVP_EncryptInit_ex(ctx, nullptr, nullptr, key, iv) == 1 &&
        EVP_EncryptUpdate(ctx, nullptr, &outl, hdr, static_cast<int>(hdr_len)) == 1 &&
        (pt_len == 0 ||
         EVP_EncryptUpdate(ctx, out.data() + hdr_len, &outl, pt,
                           static_cast<int>(pt_len)) == 1) &&
        EVP_EncryptFinal_ex(ctx, out.data() + hdr_len + outl, &finl) == 1 &&
        EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_GET_TAG, kGcmTagLen,
                            out.data() + hdr_len + pt_len) == 1) {
      ok = true;
    }
    EVP_CIPHER_CTX_free(ctx);
    return ok;
  }

  static bool DecryptGcm(const uint8_t key[16], const uint8_t iv[12],
                         const uint8_t* hdr, size_t hdr_len,
                         const uint8_t* ct, size_t ct_len, const uint8_t* tag,
                         std::vector<uint8_t>& out) {
    EVP_CIPHER_CTX* ctx = EVP_CIPHER_CTX_new();
    if (!ctx) return false;
    out.resize(hdr_len + ct_len);
    std::memcpy(out.data(), hdr, hdr_len);
    int outl = 0;
    int finl = 0;
    bool ok = false;
    if (EVP_DecryptInit_ex(ctx, EVP_aes_128_gcm(), nullptr, nullptr, nullptr) == 1 &&
        EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_IVLEN, 12, nullptr) == 1 &&
        EVP_DecryptInit_ex(ctx, nullptr, nullptr, key, iv) == 1 &&
        EVP_DecryptUpdate(ctx, nullptr, &outl, hdr, static_cast<int>(hdr_len)) == 1 &&
        (ct_len == 0 ||
         EVP_DecryptUpdate(ctx, out.data() + hdr_len, &outl, ct,
                           static_cast<int>(ct_len)) == 1) &&
        EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_TAG, kGcmTagLen,
                            const_cast<uint8_t*>(tag)) == 1 &&
        EVP_DecryptFinal_ex(ctx, out.data() + hdr_len + outl, &finl) == 1) {
      ok = true;
    }
    EVP_CIPHER_CTX_free(ctx);
    return ok;
  }

  std::atomic<bool> active_{false};
  std::mutex tx_mu_;
  std::array<uint8_t, 16> tx_key_{};
  std::array<uint8_t, 12> tx_salt_{};
  uint32_t tx_srtcp_index_ = 1;
  std::mutex rx_mu_;
  std::array<uint8_t, 16> rx_key_{};
  std::array<uint8_t, 12> rx_salt_{};
};

// Build a minimal real RFC 3550 video RTP packet (PT=96).
std::vector<uint8_t> BuildVideoRtpPacket(uint32_t ssrc, uint16_t seq,
                                         uint32_t ts, size_t payload_bytes) {
  std::vector<uint8_t> pkt(12 + payload_bytes, 0);
  pkt[0] = 0x80u;  // V=2
  pkt[1] = 96u;    // Video PT
  WriteBe16(pkt.data() + 2, seq);
  WriteBe32(pkt.data() + 4, ts);
  WriteBe32(pkt.data() + 8, ssrc);
  for (size_t i = 0; i < payload_bytes; ++i) {
    pkt[12 + i] = static_cast<uint8_t>((seq + i) & 0xFFu);
  }
  return pkt;
}

// Build a real RFC 3550/3611 RTCP RR/XR feedback packet carrying a measurable
// RTT payload (millisecond echo in the RR/XR report block body).
std::vector<uint8_t> BuildRtcpFeedbackPacket(uint32_t sender_ssrc,
                                             uint32_t media_ssrc,
                                             uint32_t rtt_ms_x10,
                                             uint32_t seq_echo) {
  // RTCP RR (PT=201, RC=1, length=7 words -> 32 bytes total).
  std::vector<uint8_t> pkt(32, 0);
  pkt[0] = 0x81u;  // V=2, P=0, RC=1
  pkt[1] = 201u;   // PT=RR
  WriteBe16(pkt.data() + 2, 7u);
  WriteBe32(pkt.data() + 4, sender_ssrc);
  WriteBe32(pkt.data() + 8, media_ssrc);
  WriteBe32(pkt.data() + 12, 0u);  // fraction lost + cumulative lost
  WriteBe32(pkt.data() + 16, seq_echo);
  WriteBe32(pkt.data() + 20, 4u);  // jitter
  WriteBe32(pkt.data() + 24, rtt_ms_x10);
  WriteBe32(pkt.data() + 28, 0x58525252u);  // 'XRRR' tag
  return pkt;
}

bool ParseRtcpFeedbackPacket(const uint8_t* data, size_t len,
                             double* out_rtt_ms) {
  if (!data || len < 32) return false;
  if ((data[0] & 0xC0u) != 0x80u || data[1] != 201u) return false;
  if (ReadBe16(data + 2) != 7u) return false;
  if (ReadBe32(data + 28) != 0x58525252u) return false;
  if (out_rtt_ms) {
    *out_rtt_ms = static_cast<double>(ReadBe32(data + 24)) / 10.0;
  }
  return true;
}

// =============================================================================
// Local RFC 5389 UDP STUN Server with configurable delay for real background
// STUN refresh race reproduction (Scenario 3) and CheckMidSessionRebind tests.
// =============================================================================
class LoopbackStunServer {
 public:
  explicit LoopbackStunServer(const std::string& bind_ip) : bind_ip_(bind_ip) {
    fd_ = ::socket(AF_INET, SOCK_DGRAM, 0);
    assert(fd_ >= 0);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    assert(::inet_pton(AF_INET, bind_ip_.c_str(), &addr.sin_addr) == 1);
    addr.sin_port = 0;
    assert(::bind(fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
    socklen_t alen = sizeof(addr);
    assert(::getsockname(fd_, reinterpret_cast<sockaddr*>(&addr), &alen) == 0);
    port_ = ntohs(addr.sin_port);

    running_.store(true, std::memory_order_release);
    worker_ = std::thread([this]() { Run(); });
  }

  ~LoopbackStunServer() { Stop(); }

  void Stop() {
    if (!running_.exchange(false, std::memory_order_acq_rel)) return;
    if (worker_.joinable()) worker_.join();
    if (fd_ >= 0) {
      ::close(fd_);
      fd_ = -1;
    }
  }

  const std::string& ip() const { return bind_ip_; }
  uint16_t port() const { return port_; }

  void SetResponseDelayMs(int delay_ms) {
    delay_ms_.store(delay_ms, std::memory_order_release);
  }

  void SetMappedIpOverride(const std::string& ip) {
    std::lock_guard<std::mutex> lk(mu_);
    mapped_ip_override_ = ip;
  }

  uint64_t request_count() const {
    return req_count_.load(std::memory_order_acquire);
  }

  void ResetCount() { req_count_.store(0, std::memory_order_release); }

 private:
  void Run() {
    uint8_t buf[2048];
    while (running_.load(std::memory_order_acquire)) {
      pollfd pfd{fd_, POLLIN, 0};
      const int pr = ::poll(&pfd, 1, 20);
      if (pr <= 0 || !(pfd.revents & POLLIN)) continue;
      sockaddr_in from{};
      socklen_t flen = sizeof(from);
      const ssize_t n = ::recvfrom(
          fd_, buf, sizeof(buf), 0, reinterpret_cast<sockaddr*>(&from), &flen);
      if (n < 20 || !IsStunBindingRequest(buf, static_cast<size_t>(n))) {
        continue;
      }
      req_count_.fetch_add(1, std::memory_order_acq_rel);
      const int delay = delay_ms_.load(std::memory_order_acquire);
      if (delay > 0) {
        int remaining = delay;
        while (remaining > 0 && running_.load(std::memory_order_acquire)) {
          const int step = std::min(remaining, 10);
          std::this_thread::sleep_for(std::chrono::milliseconds(step));
          remaining -= step;
        }
        if (!running_.load(std::memory_order_acquire)) break;
      }

      std::string mapped_ip;
      {
        std::lock_guard<std::mutex> lk(mu_);
        mapped_ip = mapped_ip_override_;
      }
      in_addr mapped_v4 = from.sin_addr;
      if (!mapped_ip.empty()) {
        assert(::inet_pton(AF_INET, mapped_ip.c_str(), &mapped_v4) == 1);
      }
      const uint16_t mapped_port = ntohs(from.sin_port);

      // Build RFC 5389 Binding Success Response with XOR-MAPPED-ADDRESS.
      uint8_t resp[32]{};
      WriteBe16(resp + 0, 0x0101u);  // Binding Success
      WriteBe16(resp + 2, 12u);      // Attribute length
      WriteBe32(resp + 4, 0x2112A442u);
      std::memcpy(resp + 8, buf + 8, 12);  // Transaction ID
      WriteBe16(resp + 20, 0x0020u);       // XOR-MAPPED-ADDRESS
      WriteBe16(resp + 22, 8u);
      resp[24] = 0;
      resp[25] = 0x01u;  // IPv4
      WriteBe16(resp + 26, static_cast<uint16_t>(mapped_port ^ 0x2112u));
      uint8_t raw_ip[4]{};
      std::memcpy(raw_ip, &mapped_v4, 4);
      const uint8_t cookie[4] = {0x21, 0x12, 0xA4, 0x42};
      for (int i = 0; i < 4; ++i) resp[28 + i] = raw_ip[i] ^ cookie[i];

      (void)::sendto(fd_, resp, sizeof(resp), 0,
                     reinterpret_cast<const sockaddr*>(&from), flen);
    }
  }

  std::string bind_ip_;
  uint16_t port_ = 0;
  int fd_ = -1;
  std::atomic<bool> running_{false};
  std::atomic<int> delay_ms_{0};
  std::atomic<uint64_t> req_count_{0};
  std::mutex mu_;
  std::string mapped_ip_override_;
  std::thread worker_;
};

// =============================================================================
// Local Programmable UDP Relay forwarding between Peer A (offer/controlling)
// and Peer B (answer/controlled), supporting deterministic media packet loss
// injection (>=20%), live packet counting (Make-Before-Break verification),
// STUN USE-CANDIDATE/NOMINATION packet capture, and delayed replay.
// =============================================================================
class ProgrammableUdpRelay {
 public:
  ProgrammableUdpRelay(const std::string& bind_ip, const std::string& peer_a_ip,
                       uint16_t peer_a_port, const std::string& peer_b_ip,
                       uint16_t peer_b_port)
      : bind_ip_(bind_ip),
        peer_a_ip_(peer_a_ip),
        peer_a_port_(peer_a_port),
        peer_b_ip_(peer_b_ip),
        peer_b_port_(peer_b_port) {
    auto open_bound = [&](uint16_t& out_port) -> int {
      int s = ::socket(AF_INET, SOCK_DGRAM, 0);
      assert(s >= 0);
      sockaddr_in addr{};
      addr.sin_family = AF_INET;
      assert(::inet_pton(AF_INET, bind_ip_.c_str(), &addr.sin_addr) == 1);
      addr.sin_port = 0;
      assert(::bind(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
      socklen_t len = sizeof(addr);
      assert(::getsockname(s, reinterpret_cast<sockaddr*>(&addr), &len) == 0);
      out_port = ntohs(addr.sin_port);
      return s;
    };
    fd_a_ = open_bound(port_a_);
    fd_b_ = open_bound(port_b_);
    running_.store(true, std::memory_order_release);
    worker_ = std::thread([this]() { Run(); });
  }

  ~ProgrammableUdpRelay() { Stop(); }

  void Stop() {
    if (!running_.exchange(false, std::memory_order_acq_rel)) return;
    if (worker_.joinable()) worker_.join();
    if (fd_a_ >= 0) {
      ::close(fd_a_);
      fd_a_ = -1;
    }
    if (fd_b_ >= 0) {
      ::close(fd_b_);
      fd_b_ = -1;
    }
  }

  const std::string& ip() const { return bind_ip_; }
  uint16_t port_for_a() const { return port_a_; }
  uint16_t port_for_b() const { return port_b_; }

  // Deterministic media loss: drop 1 out of every N non-STUN/non-DTLS RTP
  // packets in A->B direction (e.g., drop_every=4 => 25.0% exact loss).
  void SetMediaDropEveryN(uint32_t n) {
    media_drop_every_n_.store(n, std::memory_order_release);
  }

  void SetDropAllAtoB(bool drop) {
    drop_all_a_to_b_.store(drop, std::memory_order_release);
  }

  void SetCaptureStunAtoB(bool enable) {
    capture_stun_a_to_b_.store(enable, std::memory_order_release);
  }

  void ClearCapturedStun() {
    std::lock_guard<std::mutex> lk(cap_mu_);
    captured_stun_a_to_b_.clear();
  }

  std::vector<std::vector<uint8_t>> SnapshotCapturedStun() {
    std::lock_guard<std::mutex> lk(cap_mu_);
    return captured_stun_a_to_b_;
  }

  void ReplayToB(const std::vector<uint8_t>& pkt) {
    if (pkt.empty() || fd_b_ < 0) return;
    sockaddr_in dst_b{};
    dst_b.sin_family = AF_INET;
    assert(::inet_pton(AF_INET, peer_b_ip_.c_str(), &dst_b.sin_addr) == 1);
    dst_b.sin_port = htons(peer_b_port_);
    (void)::sendto(fd_b_, pkt.data(), pkt.size(), 0,
                   reinterpret_cast<const sockaddr*>(&dst_b), sizeof(dst_b));
  }

  uint64_t forwarded_media_a_to_b() const {
    return fwd_media_a_to_b_.load(std::memory_order_acquire);
  }
  uint64_t dropped_media_a_to_b() const {
    return drop_media_a_to_b_.load(std::memory_order_acquire);
  }
  uint64_t forwarded_media_b_to_a() const {
    return fwd_media_b_to_a_.load(std::memory_order_acquire);
  }

 private:
  void Run() {
    sockaddr_in dst_a{};
    dst_a.sin_family = AF_INET;
    assert(::inet_pton(AF_INET, peer_a_ip_.c_str(), &dst_a.sin_addr) == 1);
    dst_a.sin_port = htons(peer_a_port_);

    sockaddr_in dst_b{};
    dst_b.sin_family = AF_INET;
    assert(::inet_pton(AF_INET, peer_b_ip_.c_str(), &dst_b.sin_addr) == 1);
    dst_b.sin_port = htons(peer_b_port_);

    uint8_t buf[4096];
    uint64_t media_seq_a_to_b = 0;
    while (running_.load(std::memory_order_acquire)) {
      pollfd pfds[2] = {{fd_a_, POLLIN, 0}, {fd_b_, POLLIN, 0}};
      const int pr = ::poll(pfds, 2, 10);
      if (pr <= 0) continue;

      if (pfds[0].revents & POLLIN) {
        sockaddr_in from{};
        socklen_t flen = sizeof(from);
        const ssize_t n = ::recvfrom(
            fd_a_, buf, sizeof(buf), 0, reinterpret_cast<sockaddr*>(&from), &flen);
        if (n > 0) {
          const size_t sz = static_cast<size_t>(n);
          if (capture_stun_a_to_b_.load(std::memory_order_acquire) &&
              IsStunBindingRequest(buf, sz)) {
            std::lock_guard<std::mutex> lk(cap_mu_);
            if (captured_stun_a_to_b_.size() < 64) {
              captured_stun_a_to_b_.emplace_back(buf, buf + sz);
            }
          }
          bool drop = drop_all_a_to_b_.load(std::memory_order_acquire);
          const bool is_media =
              !IsStunPacket(buf, sz) && !IsDtlsPacket(buf, sz) &&
              IsRtpOrRtcpPacket(buf, sz) && !IsRtcpPacket(buf, sz);
          if (!drop && is_media) {
            ++media_seq_a_to_b;
            const uint32_t every_n =
                media_drop_every_n_.load(std::memory_order_acquire);
            if (every_n > 0 && (media_seq_a_to_b % every_n) == 0) {
              drop = true;
              drop_media_a_to_b_.fetch_add(1, std::memory_order_relaxed);
            }
          }
          if (!drop) {
            (void)::sendto(fd_b_, buf, sz, 0,
                           reinterpret_cast<const sockaddr*>(&dst_b),
                           sizeof(dst_b));
            if (is_media) {
              fwd_media_a_to_b_.fetch_add(1, std::memory_order_relaxed);
            }
          }
        }
      }

      if (pfds[1].revents & POLLIN) {
        sockaddr_in from{};
        socklen_t flen = sizeof(from);
        const ssize_t n = ::recvfrom(
            fd_b_, buf, sizeof(buf), 0, reinterpret_cast<sockaddr*>(&from), &flen);
        if (n > 0) {
          const size_t sz = static_cast<size_t>(n);
          const bool is_media =
              !IsStunPacket(buf, sz) && !IsDtlsPacket(buf, sz) &&
              IsRtpOrRtcpPacket(buf, sz) && !IsRtcpPacket(buf, sz);
          (void)::sendto(fd_a_, buf, sz, 0,
                         reinterpret_cast<const sockaddr*>(&dst_a),
                         sizeof(dst_a));
          if (is_media) {
            fwd_media_b_to_a_.fetch_add(1, std::memory_order_relaxed);
          }
        }
      }
    }
  }

  std::string bind_ip_;
  std::string peer_a_ip_;
  uint16_t peer_a_port_ = 0;
  std::string peer_b_ip_;
  uint16_t peer_b_port_ = 0;
  uint16_t port_a_ = 0;
  uint16_t port_b_ = 0;
  int fd_a_ = -1;
  int fd_b_ = -1;
  std::atomic<bool> running_{false};
  std::atomic<uint32_t> media_drop_every_n_{0};
  std::atomic<bool> drop_all_a_to_b_{false};
  std::atomic<bool> capture_stun_a_to_b_{false};
  std::atomic<uint64_t> fwd_media_a_to_b_{0};
  std::atomic<uint64_t> drop_media_a_to_b_{0};
  std::atomic<uint64_t> fwd_media_b_to_a_{0};
  std::mutex cap_mu_;
  std::vector<std::vector<uint8_t>> captured_stun_a_to_b_;
  std::thread worker_;
};

std::string PickTestIpv4Address() {
  ifaddrs* ifa = nullptr;
  std::string best;
  if (::getifaddrs(&ifa) == 0 && ifa) {
    for (ifaddrs* cur = ifa; cur; cur = cur->ifa_next) {
      if (!cur->ifa_addr || cur->ifa_addr->sa_family != AF_INET) continue;
      if (!(cur->ifa_flags & IFF_UP) || (cur->ifa_flags & IFF_LOOPBACK)) continue;
      const std::string name = cur->ifa_name ? cur->ifa_name : "";
      if (name.rfind("docker", 0) == 0 || name.rfind("veth", 0) == 0 ||
          name.rfind("virbr", 0) == 0 || name.rfind("vnet", 0) == 0) {
        continue;
      }
      char buf[INET_ADDRSTRLEN]{};
      const auto* sin = reinterpret_cast<const sockaddr_in*>(cur->ifa_addr);
      if (::inet_ntop(AF_INET, &sin->sin_addr, buf, sizeof(buf))) {
        best = buf;
        break;
      }
    }
    ::freeifaddrs(ifa);
  }
  return best.empty() ? "127.0.0.1" : best;
}

}  // namespace

namespace minirtc {

// Friend white-box bridge providing deterministic inspection and direct
// invocation on IceAgent's own GLib GMainContext without mocking any logic.
struct IceAgentTestPeer {
  static void InvokeOnIceContext(IceAgent& agent, std::function<void()> fn) {
    std::mutex mu;
    std::condition_variable cv;
    bool done = false;
    agent.DispatchIceCallback([&]() {
      fn();
      {
        std::lock_guard<std::mutex> lk(mu);
        done = true;
      }
      cv.notify_one();
    });
    std::unique_lock<std::mutex> lk(mu);
    assert(cv.wait_for(lk, std::chrono::seconds(5), [&]() { return done; }));
  }

  static void SetRelayAvailability(IceAgent& agent, bool has_udp,
                                   bool has_tcp_tls) {
    agent.has_udp_relay_.store(has_udp, std::memory_order_release);
    agent.has_tcp_tls_relay_.store(has_tcp_tls, std::memory_order_release);
  }

  static void ConfigureSingleVideoStream(IceAgent& agent) {
    agent.has_audio_stream_ = false;
    agent.has_data_stream_ = false;
  }

  static void EnsureLocalAddressIfEmpty(IceAgent& agent, const std::string& ip) {
    InvokeOnIceContext(agent, [&]() {
      NiceAddress addr{};
      nice_address_init(&addr);
      assert(nice_address_set_from_string(&addr, ip.c_str()) == TRUE);
      nice_agent_add_local_address(agent.agent_.load(), &addr);
    });
  }

  static bool ExtractFirstUdpHostCandidate(IceAgent& agent, std::string& out_ip,
                                           uint16_t& out_port,
                                           std::string& out_foundation) {
    bool found = false;
    InvokeOnIceContext(agent, [&]() {
      GSList* list =
          nice_agent_get_local_candidates(agent.agent_.load(), agent.stream_id_, 1);
      for (GSList* it = list; it; it = it->next) {
        const auto* c = static_cast<NiceCandidate*>(it->data);
        if (c->type == NICE_CANDIDATE_TYPE_HOST &&
            c->transport == NICE_CANDIDATE_TRANSPORT_UDP &&
            nice_address_ip_version(&c->addr) == 4) {
          char ip[NICE_ADDRESS_STRING_LEN]{};
          nice_address_to_string(&c->addr, ip);
          out_ip = ip;
          out_port = static_cast<uint16_t>(nice_address_get_port(&c->addr));
          out_foundation = c->foundation;
          found = true;
          break;
        }
      }
      g_slist_free_full(list,
                        reinterpret_cast<GDestroyNotify>(nice_candidate_free));
    });
    return found;
  }

  static void AddRemoteCandidateDirect(IceAgent& agent, const std::string& ip,
                                       uint16_t port, bool is_relay,
                                       const std::string& foundation,
                                       const std::string& remote_ufrag,
                                       const std::string& remote_pwd) {
    InvokeOnIceContext(agent, [&]() {
      NiceCandidate* c = nice_candidate_new(
          is_relay ? NICE_CANDIDATE_TYPE_RELAYED : NICE_CANDIDATE_TYPE_HOST);
      c->stream_id = agent.stream_id_;
      c->component_id = 1;
      c->transport = NICE_CANDIDATE_TRANSPORT_UDP;
      nice_address_init(&c->addr);
      assert(nice_address_set_from_string(&c->addr, ip.c_str()) == TRUE);
      nice_address_set_port(&c->addr, port);
      c->base_addr = c->addr;
      c->priority = is_relay ? 16777215u : 2130706431u;
      g_strlcpy(c->foundation, foundation.c_str(), NICE_CANDIDATE_MAX_FOUNDATION);
      c->username = g_strdup(remote_ufrag.c_str());
      c->password = g_strdup(remote_pwd.c_str());
      GSList* list = g_slist_append(nullptr, c);
      const int added =
          nice_agent_set_remote_candidates(agent.agent_.load(), agent.stream_id_, 1, list);
      assert(added == 1);
      g_slist_free_full(list,
                        reinterpret_cast<GDestroyNotify>(nice_candidate_free));
    });
  }

  static bool SelectedPairIsRelay(IceAgent& agent) {
    bool is_relay = false;
    InvokeOnIceContext(agent, [&]() {
      NiceCandidate *l = nullptr, *r = nullptr;
      if (nice_agent_get_selected_pair(agent.agent_.load(), agent.stream_id_, 1,
                                       &l, &r) &&
          l && r) {
        is_relay = (l->type == NICE_CANDIDATE_TYPE_RELAYED ||
                    r->type == NICE_CANDIDATE_TYPE_RELAYED);
      }
    });
    return is_relay;
  }

  static uint8_t RelayFallbackMode(const IceAgent& agent) {
    return agent.relay_fallback_mode_.load(std::memory_order_acquire);
  }

  static bool OnDirectP2p(const IceAgent& agent) {
    return agent.on_direct_p2p_atomic_.load(std::memory_order_acquire);
  }

  static uint64_t PunchEpoch(IceAgent& agent) {
    uint64_t epoch = 0;
    InvokeOnIceContext(agent, [&]() { epoch = agent.punch_epoch_; });
    return epoch;
  }

  static bool RebindProbeInFlight(const IceAgent& agent) {
    return agent.rebind_probe_in_flight_.load(std::memory_order_acquire);
  }

  static int64_t LastRebindRecoveryMs(IceAgent& agent) {
    int64_t v = 0;
    InvokeOnIceContext(agent, [&]() { v = agent.last_rebind_recovery_ms_; });
    return v;
  }

  static bool RebindMbbPending(IceAgent& agent) {
    bool v = false;
    InvokeOnIceContext(agent, [&]() { v = agent.rebind_mbb_pending_; });
    return v;
  }

  static uint32_t RoamRebindCount(const IceAgent& agent) {
    return agent.roam_rebind_count_.load(std::memory_order_acquire);
  }

  static void SetLastKnownExt(IceAgent& agent, const std::string& local_ip,
                              const std::string& ext_ip, uint16_t ext_port) {
    InvokeOnIceContext(agent, [&]() {
      std::lock_guard<std::mutex> lk(agent.nat_mutex_);
      agent.last_known_ext_by_ip_[local_ip] = {ext_ip, ext_port};
    });
  }

  static void RunCheckMidSessionRebind(IceAgent& agent, int64_t now_ms) {
    InvokeOnIceContext(agent, [&]() { agent.CheckMidSessionRebind(now_ms); });
  }

  static void SetLastP2pRxMs(IceAgent& agent, int64_t rx_ms, int64_t tx_ms) {
    InvokeOnIceContext(agent, [&]() {
      agent.last_p2p_rx_ms_ = rx_ms;
      agent.last_p2p_control_rx_ms_.store(rx_ms, std::memory_order_release);
      agent.last_app_tx_ms_.store(tx_ms, std::memory_order_release);
      agent.last_direct_selected_ms_ = std::min(agent.last_direct_selected_ms_, rx_ms);
    });
  }

  static void ClearExternalNetChangeDebounce(IceAgent& agent) {
    InvokeOnIceContext(agent, [&]() { agent.last_external_net_change_ms_ = 0; });
  }

  static void SetStunEndpoints(IceAgent& agent,
                               const std::vector<StunEndpoint>& eps) {
    InvokeOnIceContext(agent, [&]() { agent.udp_stun_endpoints_ = eps; });
  }

  static void SeedPunchSnapshot(IceAgent& agent, const std::string& local_ip,
                                uint16_t local_port,
                                const std::string& mapped_ip,
                                uint16_t mapped_port) {
    InvokeOnIceContext(agent, [&]() {
      const int64_t now_ms = g_get_monotonic_time() / 1000;
      std::lock_guard<std::mutex> lk(agent.nat_mutex_);
      PunchMappingSnapshot snap;
      snap.socket = ++agent.punch_snapshot_id_;
      snap.generation = agent.punch_epoch_;
      snap.local_ip = local_ip;
      snap.local_port = local_port;
      snap.foundation = "host-v4";
      snap.component = 1;
      snap.addr_family = 4;
      snap.samples.push_back({snap.socket, snap.generation, "192.0.2.1",
                              mapped_ip, 3478, mapped_port, now_ms, 1});
      snap.samples.push_back({snap.socket, snap.generation, "192.0.2.2",
                              mapped_ip, 3478, mapped_port, now_ms, 2});
      agent.punch_snapshots_[std::to_string(agent.stream_id_) + "/1/" +
                             local_ip + ":" + std::to_string(local_port)] =
          std::move(snap);
    });
  }

  static bool ExportInbandPunchKeys(IceAgent& agent, punch::Keys& keys,
                                    punch::Id& gen) {
    bool ok = false;
    InvokeOnIceContext(agent, [&]() { ok = agent.ExportPunchKeys(keys, gen); });
    return ok;
  }

  static void InjectInbandPunchPacket(IceAgent& agent, const punch::Bytes& pkt) {
    InvokeOnIceContext(agent, [&]() {
      const int64_t now_ms = g_get_monotonic_time() / 1000;
      agent.HandlePunchPacket(pkt.data(), pkt.size(),
                              /*standalone_transport=*/false, now_ms);
    });
  }

  static void GetLocalCredentials(IceAgent& agent, std::string& ufrag,
                                  std::string& pwd) {
    InvokeOnIceContext(agent, [&]() {
      gchar *u = nullptr, *p = nullptr;
      assert(nice_agent_get_local_credentials(agent.agent_.load(),
                                              agent.stream_id_, &u, &p) == TRUE);
      ufrag = u;
      pwd = p;
      g_free(u);
      g_free(p);
    });
  }

  static void ForceRelayFallbackField(IceAgent& agent, uint8_t mode) {
    agent.relay_fallback_mode_.store(mode, std::memory_order_release);
  }

  static bool CallNiceRelayFallback(IceAgent& agent, uint8_t mode) {
    bool ok = false;
    InvokeOnIceContext(agent, [&]() {
      ok = nice_agent_set_relay_fallback(agent.agent_.load(), agent.stream_id_,
                                         1, mode) == TRUE;
    });
    return ok;
  }

  static void FinishInitialPunchForSteadyState(IceAgent& agent) {
    InvokeOnIceContext(agent, [&]() { agent.StopPunch(); });
    const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (agent.rebind_probe_in_flight_.load(std::memory_order_acquire) &&
           std::chrono::steady_clock::now() < end) {
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
  }
};

// =============================================================================
// FullStackPeer: mirrors IceTransport's exact production wiring over real
// IceAgent + real DTLS + real AES-128-GCM SRTP/SRTCP + real IOStatistics +
// real RouteQualityMonitor.
// =============================================================================
struct FullStackPeer {
  std::string label;
  bool offer_peer = false;
  std::unique_ptr<IceAgent> ice_agent;
  std::unique_ptr<IOStatistics> io_stats;
  OpenSslGcmSrtp srtp;
  RouteQualityMonitor route_monitor;

  std::string local_ip;
  uint16_t local_port = 0;
  std::string local_foundation;
  std::string local_ufrag;
  std::string local_pwd;

  std::mutex state_mu;
  std::condition_variable state_cv;
  bool gathering_done = false;
  bool ice_ready = false;
  bool dtls_done = false;
  bool selected_is_relay = false;
  uint64_t selected_pair_events = 0;

  // Counters matching IceTransport's production counters.
  std::atomic<uint64_t> video_rtp_tx{0};
  std::atomic<uint64_t> video_rtp_rx{0};
  std::atomic<uint64_t> rtcp_tx{0};
  std::atomic<uint64_t> verified_control_rx_packets{0};
  std::atomic<uint64_t> rejected_srtcp_packets{0};
  std::atomic<uint64_t> silent_blackhole_actions{0};
  std::atomic<uint64_t> switch_relay_udp_actions{0};
  std::atomic<uint64_t> switch_relay_tcptls_actions{0};
  std::atomic<uint64_t> periodic_upgrade_actions{0};
  std::atomic<uint64_t> network_changed_upgrade_actions{0};
  std::atomic<uint64_t> other_upgrade_actions{0};

  // Simulated monotonic clock (ms) synchronized across RouteQualityMonitor
  // ticks so 60s / 25s / 120s cooldown windows run deterministically and fast.
  std::atomic<int64_t> sim_now_ms{10000};

  // Per-interval tracking for BuildRouteQualitySample & IOStatistics snapshots.
  std::mutex stats_mu;
  IOStatistics::NetTrafficStats latest_io_stats{};
  uint64_t io_callbacks = 0;
  uint32_t prev_route_rx = 0;
  uint32_t prev_route_tx = 0;
  uint64_t prev_route_ctrl_rx = 0;
  uint16_t next_video_seq = 1;
  uint32_t video_ssrc = 0x11223344u;
  uint32_t rtcp_ssrc = 0x55667788u;

  FullStackPeer(std::string name, bool is_offer,
                const IceServerConfiguration& ice_cfg,
                RouteQualityConfig rq_cfg = RouteQualityConfig())
      : label(std::move(name)),
        offer_peer(is_offer),
        route_monitor(rq_cfg) {
    video_ssrc = is_offer ? 0x11223344u : 0x22334455u;
    rtcp_ssrc = is_offer ? 0x55667788u : 0x66778899u;
    ice_agent = std::make_unique<IceAgent>(
        offer_peer, /*use_trickle_ice=*/true, /*use_reliable_ice=*/false,
        MiniRtcTurnDisabled, /*enable_srtp=*/true, ice_cfg);
    IceAgentTestPeer::ConfigureSingleVideoStream(*ice_agent);
    io_stats = std::make_unique<IOStatistics>(
        [this](const IOStatistics::NetTrafficStats& st) {
          std::lock_guard<std::mutex> lk(stats_mu);
          latest_io_stats = st;
          ++io_callbacks;
        });

    ice_agent->SetNetworkChangedCallback([this]() {
      route_monitor.OnNetworkChanged(sim_now_ms.load(std::memory_order_acquire));
    });

    const int rc = ice_agent->CreateIceAgent(
        &FullStackPeer::OnStateChangedStatic,
        &FullStackPeer::OnNewCandidateStatic,
        &FullStackPeer::OnGatheringDoneStatic,
        &FullStackPeer::OnNewSelectedPairStatic,
        &FullStackPeer::OnRecvStatic,
        &FullStackPeer::OnDtlsDoneStatic, this);
    assert(rc == 0);
  }

  ~FullStackPeer() { Destroy(); }

  void Destroy() {
    if (ice_agent) {
      ice_agent->SetNetworkChangedCallback(nullptr);
      ice_agent->SetPunchSignalingSender(nullptr);
      ice_agent->StopSending();
      ice_agent->DestroyIceAgent();
      ice_agent.reset();
    }
    if (io_stats) {
      io_stats->Stop();
      io_stats.reset();
    }
  }

  bool WaitGatheringDone(int timeout_ms = 5000) {
    std::unique_lock<std::mutex> lk(state_mu);
    return state_cv.wait_for(lk, std::chrono::milliseconds(timeout_ms),
                             [&]() { return gathering_done; });
  }

  bool WaitDtlsAndReady(int timeout_ms = 8000) {
    std::unique_lock<std::mutex> lk(state_mu);
    return state_cv.wait_for(lk, std::chrono::milliseconds(timeout_ms),
                             [&]() { return dtls_done && ice_ready; });
  }

  bool WaitRouteIsRelay(bool want_relay, int timeout_ms = 6000) {
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
      {
        std::lock_guard<std::mutex> lk(state_mu);
        if (selected_is_relay == want_relay &&
            IceAgentTestPeer::OnDirectP2p(*ice_agent) == !want_relay) {
          return true;
        }
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(15));
    }
    return false;
  }

  // Exact 1:1 mirror of IceTransport::ApplyRouteAction.
  void ApplyRouteAction(const RouteAction& action) {
    if (!ice_agent) return;
    const bool is_manual = (action.reason == "manual");
    if (action.reason == "silent-blackhole") {
      silent_blackhole_actions.fetch_add(1, std::memory_order_relaxed);
    }
    switch (action.type) {
      case RouteActionType::SwitchToRelayUdp:
        switch_relay_udp_actions.fetch_add(1, std::memory_order_relaxed);
        if (!is_manual && !ice_agent->IsControlling()) {
          break;
        }
        ice_agent->SetRelayFallbackMode(1, is_manual);
        break;
      case RouteActionType::SwitchToRelayTcpTls:
        switch_relay_tcptls_actions.fetch_add(1, std::memory_order_relaxed);
        if (!is_manual && !ice_agent->IsControlling()) {
          break;
        }
        ice_agent->SetRelayFallbackMode(2, is_manual);
        break;
      case RouteActionType::ProbeUpgradeToP2P: {
        const bool is_periodic = (action.reason == "periodic-upgrade");
        const bool is_network_changed = (action.reason == "network-changed");
        if (is_periodic) {
          periodic_upgrade_actions.fetch_add(1, std::memory_order_relaxed);
        } else if (is_network_changed) {
          network_changed_upgrade_actions.fetch_add(1, std::memory_order_relaxed);
        } else {
          other_upgrade_actions.fetch_add(1, std::memory_order_relaxed);
        }
        if (!is_periodic) {
          ice_agent->SetRelayFallbackMode(0);
        }
        const int rc = ice_agent->RestartP2pPunch(
            /*force=*/(!is_periodic && !is_network_changed));
        if (is_periodic && rc == 1) {
          route_monitor.OnPeriodicUpgradeSkipped(
              sim_now_ms.load(std::memory_order_acquire), 4000);
        }
        break;
      }
      case RouteActionType::None:
      default:
        break;
    }
  }

  // Exact mirror of IceTransport::SwitchNetworkRoute.
  void SwitchNetworkRoute(MiniRtcRoutePreference pref) {
    const bool force_relay = (pref == MiniRtcRouteForceRelayUdp ||
                              pref == MiniRtcRouteForceRelayTcpTls);
    ice_agent->SetManualForceRelay(force_relay);
    route_monitor.SetAvailableRelays(ice_agent->HasUdpRelayCandidate(),
                                     ice_agent->HasTcpTlsRelayCandidate());
    const auto action = route_monitor.SetManualPreference(
        static_cast<RoutePreference>(pref),
        sim_now_ms.load(std::memory_order_acquire));
    if (action.type != RouteActionType::None) {
      ApplyRouteAction(action);
    } else if (pref == MiniRtcRouteAuto) {
      ice_agent->SetRelayFallbackMode(0);
    }
  }

  // Exact mirror of IceTransport::NotifyNetworkChanged.
  void NotifyNetworkChanged(bool has_active_network) {
    if (has_active_network) {
      route_monitor.OnNetworkChanged(sim_now_ms.load(std::memory_order_acquire));
    }
    ice_agent->OnExternalNetworkChanged(has_active_network,
                                        /*from_transport=*/true);
  }

  // Send a real RFC 7714 AES-128-GCM protected Video RTP packet over IceAgent.
  bool SendVideoSrtp(size_t payload_bytes = 240) {
    const uint16_t seq = next_video_seq++;
    const auto plain = BuildVideoRtpPacket(
        video_ssrc, seq, static_cast<uint32_t>(seq) * 3000u, payload_bytes);
    std::vector<uint8_t> srtp_pkt;
    if (!srtp.ProtectRtp(plain, srtp_pkt)) return false;
    const int sent = ice_agent->Send(
        reinterpret_cast<const char*>(srtp_pkt.data()), srtp_pkt.size());
    if (sent != 0) return false;
    io_stats->UpdateVideoOutboundBytes(static_cast<uint32_t>(srtp_pkt.size()));
    io_stats->IncrementVideoOutboundRtpPacketCount();
    video_rtp_tx.fetch_add(1, std::memory_order_relaxed);
    return true;
  }

  // Send a real RFC 7714 AES-128-GCM protected SRTCP feedback packet over IceAgent.
  bool SendSrtcpFeedback(uint32_t media_ssrc, double rtt_ms,
                         uint32_t seq_echo, bool tamper_tag = false) {
    const auto plain = BuildRtcpFeedbackPacket(
        rtcp_ssrc, media_ssrc, static_cast<uint32_t>(std::llround(rtt_ms * 10.0)),
        seq_echo);
    std::vector<uint8_t> srtcp_pkt;
    if (!srtp.ProtectRtcp(plain, srtcp_pkt)) return false;
    if (tamper_tag && srtcp_pkt.size() > 8) {
      srtcp_pkt[srtcp_pkt.size() - 6] ^= 0x01u;  // Flip 1 bit in GCM auth tag
    }
    const int sent = ice_agent->Send(
        reinterpret_cast<const char*>(srtcp_pkt.data()), srtcp_pkt.size());
    if (sent != 0) return false;
    rtcp_tx.fetch_add(1, std::memory_order_relaxed);
    return true;
  }

  // Feed one 1-second quality sample into RouteQualityMonitor using real
  // BuildRouteQualitySample + real IOStatistics counters + real RTT.
  RouteAction StepRouteQualitySample(int64_t now_ms, float measured_loss_rate,
                                     double fallback_rtt_ms = -1.0) {
    sim_now_ms.store(now_ms, std::memory_order_release);
    auto rtt_opt = io_stats->TakeRttMs();
    const double rtt_ms = rtt_opt.value_or(fallback_rtt_ms);
    const uint32_t cur_rx = static_cast<uint32_t>(
        video_rtp_rx.load(std::memory_order_relaxed));
    const uint32_t cur_tx = static_cast<uint32_t>(
        video_rtp_tx.load(std::memory_order_relaxed));
    const uint64_t cur_ctrl =
        verified_control_rx_packets.load(std::memory_order_relaxed);
    const RouteQualitySample sample = BuildRouteQualitySample(
        now_ms, rtt_ms, measured_loss_rate, measured_loss_rate, cur_rx, cur_tx,
        cur_ctrl, prev_route_rx, prev_route_tx, prev_route_ctrl_rx);
    const RouteAction action = route_monitor.OnSample(sample);
    if (action.type != RouteActionType::None) {
      ApplyRouteAction(action);
    }
    return action;
  }

  // Measure real RTP loss rate directly from IOStatistics::MediaLossTracker
  // by waiting for one real IOStatistics interval or reading observed deltas.
  void ResetRouteTrackingDeltas() {
    prev_route_rx = static_cast<uint32_t>(video_rtp_rx.load(std::memory_order_relaxed));
    prev_route_tx = static_cast<uint32_t>(video_rtp_tx.load(std::memory_order_relaxed));
    prev_route_ctrl_rx = verified_control_rx_packets.load(std::memory_order_relaxed);
  }

 private:
  static void OnStateChangedStatic(NiceAgent*, guint, guint,
                                   NiceComponentState state, gpointer data) {
    auto* self = static_cast<FullStackPeer*>(data);
    if (state == NICE_COMPONENT_STATE_READY ||
        state == NICE_COMPONENT_STATE_CONNECTED) {
      {
        std::lock_guard<std::mutex> lk(self->state_mu);
        if (state == NICE_COMPONENT_STATE_READY) self->ice_ready = true;
      }
      self->state_cv.notify_all();
    }
  }

  static void OnNewCandidateStatic(NiceAgent*, NiceCandidate*, gpointer) {}

  static void OnGatheringDoneStatic(NiceAgent*, guint, gpointer data) {
    auto* self = static_cast<FullStackPeer*>(data);
    {
      std::lock_guard<std::mutex> lk(self->state_mu);
      self->gathering_done = true;
    }
    self->state_cv.notify_all();
  }

  static void OnNewSelectedPairStatic(NiceAgent* agent, guint stream_id,
                                      guint component_id, const char*,
                                      const char*, gpointer data) {
    auto* self = static_cast<FullStackPeer*>(data);
    NiceCandidate *local = nullptr, *remote = nullptr;
    bool relay = false;
    if (nice_agent_get_selected_pair(agent, stream_id, component_id, &local,
                                     &remote) &&
        local && remote) {
      relay = (local->type == NICE_CANDIDATE_TYPE_RELAYED ||
               remote->type == NICE_CANDIDATE_TYPE_RELAYED);
    }
    {
      std::lock_guard<std::mutex> lk(self->state_mu);
      self->selected_is_relay = relay;
      ++self->selected_pair_events;
    }
    self->state_cv.notify_all();
    if (self->ice_agent) {
      const RouteTier tier = relay ? RouteTier::RelayUdp : RouteTier::P2P;
      self->route_monitor.OnRouteChanged(
          tier, self->sim_now_ms.load(std::memory_order_acquire),
          self->ice_agent->HasUdpRelayCandidate(),
          self->ice_agent->HasTcpTlsRelayCandidate());
    }
  }

  static int OnDtlsDoneStatic(gpointer data) {
    auto* self = static_cast<FullStackPeer*>(data);
    std::vector<uint8_t> lk, ls, rk, rs;
    const bool ok = self->ice_agent->ExportSrtpKeys(
        lk, ls, rk, rs, /*local_is_client_sender=*/self->offer_peer);
    if (!ok) return -1;
    self->srtp.Configure(lk, ls, rk, rs);
    {
      std::lock_guard<std::mutex> guard(self->state_mu);
      self->dtls_done = true;
    }
    self->state_cv.notify_all();
    return 0;
  }

  static void OnRecvStatic(NiceAgent*, guint, guint, guint size, gchar* buffer,
                           gpointer data) {
    auto* self = static_cast<FullStackPeer*>(data);
    if (!buffer || size == 0 || !self->srtp.IsActive()) return;
    const auto* raw = reinterpret_cast<const uint8_t*>(buffer);
    if (IsRtcpPacket(raw, size)) {
      std::vector<uint8_t> plain;
      const bool decrypt_ok = self->srtp.UnprotectRtcp(raw, size, plain);
      double rtt_ms = -1.0;
      const bool parse_ok =
          decrypt_ok &&
          ParseRtcpFeedbackPacket(plain.data(), plain.size(), &rtt_ms);
      if (!decrypt_ok) {
        self->rejected_srtcp_packets.fetch_add(1, std::memory_order_relaxed);
      }
      // Production SEC-P1-01 gate from route_quality_monitor.h!
      if (ShouldCountVerifiedRtcpControlPacket(/*enable_srtp=*/true,
                                               self->srtp.IsActive(),
                                               /*srtcp_enabled=*/true,
                                               decrypt_ok, parse_ok)) {
        self->verified_control_rx_packets.fetch_add(1,
                                                    std::memory_order_relaxed);
        if (self->ice_agent) {
          self->ice_agent->NoteInboundControlActivity();
        }
        if (rtt_ms >= 0.0 && self->io_stats) {
          self->io_stats->RecordRtt(rtt_ms);
        }
      }
      return;
    }

    if (size >= 12 + OpenSslGcmSrtp::kGcmTagLen) {
      std::vector<uint8_t> plain;
      if (self->srtp.UnprotectRtp(raw, size, plain) && plain.size() >= 12) {
        const uint16_t seq = ReadBe16(plain.data() + 2);
        const uint32_t ssrc = ReadBe32(plain.data() + 8);
        if (self->io_stats) {
          self->io_stats->UpdateVideoInboundBytes(static_cast<uint32_t>(size));
          self->io_stats->IncrementVideoInboundRtpPacketCount();
          self->io_stats->UpdateVideoPacketLossCount(seq, ssrc);
        }
        self->video_rtp_rx.fetch_add(1, std::memory_order_relaxed);
      }
    }
  }
};

// Complete two-peer real ICE + DTLS + SRTP/SRTCP + ProgrammableUdpRelay +
// LoopbackStunServer session fixture.
struct FullStackSession {
  std::string bind_ip;
  std::unique_ptr<LoopbackStunServer> stun;
  std::unique_ptr<FullStackPeer> controlling;  // Offer (macOS)
  std::unique_ptr<FullStackPeer> controlled;   // Answer (Android)
  std::unique_ptr<ProgrammableUdpRelay> relay;

  explicit FullStackSession(RouteQualityConfig rq_cfg = RouteQualityConfig()) {
    bind_ip = PickTestIpv4Address();
    stun = std::make_unique<LoopbackStunServer>(bind_ip);

    IceServerConfiguration ice_cfg;
    ice_cfg.id = "full-stack-e2e";
    ice_cfg.expires_at = IceUnixTime() + 3600;
    IceServerEndpoint ep;
    ep.host = stun->ip();
    ep.port = stun->port();
    ep.turn = false;
    ice_cfg.servers.push_back(ep);

    controlling = std::make_unique<FullStackPeer>("controlling-macOS", true,
                                                  ice_cfg, rq_cfg);
    controlled = std::make_unique<FullStackPeer>("controlled-Android", false,
                                                 ice_cfg, rq_cfg);

    // Wire real cross-peer punch signaling control channel.
    controlling->ice_agent->SetPunchSignalingSender([this](const std::string& w) {
      if (controlled && controlled->ice_agent) {
        controlled->ice_agent->OnPunchSignalingControl(w);
      }
    });
    controlled->ice_agent->SetPunchSignalingSender([this](const std::string& w) {
      if (controlling && controlling->ice_agent) {
        controlling->ice_agent->OnPunchSignalingControl(w);
      }
    });

    // If the host has no non-loopback IPv4, bind loopback explicitly.
    if (bind_ip == "127.0.0.1") {
      IceAgentTestPeer::EnsureLocalAddressIfEmpty(*controlling->ice_agent,
                                                  "127.0.0.1");
      IceAgentTestPeer::EnsureLocalAddressIfEmpty(*controlled->ice_agent,
                                                  "127.0.0.1");
    }

    // Exchange real local SDPs with DTLS fingerprints + punch capabilities.
    const std::string offer_sdp = controlling->ice_agent->AppendFingerprintLine(
        controlling->ice_agent->GenerateLocalSdp());
    const std::string answer_sdp = controlled->ice_agent->AppendFingerprintLine(
        controlled->ice_agent->GenerateLocalSdp());
    assert(controlling->ice_agent->SetRemoteSdp(answer_sdp) == 0);
    assert(controlled->ice_agent->SetRemoteSdp(offer_sdp) == 0);

    // Gather real local candidates on both IceAgents.
    assert(controlling->ice_agent->GatherCandidates() == 0);
    assert(controlled->ice_agent->GatherCandidates() == 0);
    assert(controlling->WaitGatheringDone(5000));
    assert(controlled->WaitGatheringDone(5000));

    assert(IceAgentTestPeer::ExtractFirstUdpHostCandidate(
        *controlling->ice_agent, controlling->local_ip, controlling->local_port,
        controlling->local_foundation));
    assert(IceAgentTestPeer::ExtractFirstUdpHostCandidate(
        *controlled->ice_agent, controlled->local_ip, controlled->local_port,
        controlled->local_foundation));
    IceAgentTestPeer::GetLocalCredentials(*controlling->ice_agent,
                                          controlling->local_ufrag,
                                          controlling->local_pwd);
    IceAgentTestPeer::GetLocalCredentials(*controlled->ice_agent,
                                          controlled->local_ufrag,
                                          controlled->local_pwd);

    // Stand up programmable local UDP relay on the same IP routing plane.
    relay = std::make_unique<ProgrammableUdpRelay>(
        controlling->local_ip, controlling->local_ip, controlling->local_port,
        controlled->local_ip, controlled->local_port);

    // Advertise relay capability so RouteQualityMonitor & IceAgent see both
    // UDP and TCP/TLS relay tiers as available.
    IceAgentTestPeer::SetRelayAvailability(*controlling->ice_agent, true, true);
    IceAgentTestPeer::SetRelayAvailability(*controlled->ice_agent, true, true);
    controlling->route_monitor.SetAvailableRelays(true, true);
    controlled->route_monitor.SetAvailableRelays(true, true);

    // Inject both Direct HOST and Programmable RELAY remote candidates.
    IceAgentTestPeer::AddRemoteCandidateDirect(
        *controlling->ice_agent, controlled->local_ip, controlled->local_port,
        /*is_relay=*/false, "rem-host-b", controlled->local_ufrag,
        controlled->local_pwd);
    IceAgentTestPeer::AddRemoteCandidateDirect(
        *controlling->ice_agent, relay->ip(), relay->port_for_a(),
        /*is_relay=*/true, "rem-relay-b", controlled->local_ufrag,
        controlled->local_pwd);

    IceAgentTestPeer::AddRemoteCandidateDirect(
        *controlled->ice_agent, controlling->local_ip, controlling->local_port,
        /*is_relay=*/false, "rem-host-a", controlling->local_ufrag,
        controlling->local_pwd);
    IceAgentTestPeer::AddRemoteCandidateDirect(
        *controlled->ice_agent, relay->ip(), relay->port_for_b(),
        /*is_relay=*/true, "rem-relay-a", controlling->local_ufrag,
        controlling->local_pwd);

    assert(controlling->WaitDtlsAndReady(8000));
    assert(controlled->WaitDtlsAndReady(8000));
    assert(controlling->srtp.IsActive() && controlled->srtp.IsActive());
    assert(controlling->WaitRouteIsRelay(false, 5000));
    assert(controlled->WaitRouteIsRelay(false, 5000));

    // Seed STUN endpoints and realistic NAT mapping snapshots for rebind/punch.
    IceAgentTestPeer::SetStunEndpoints(*controlling->ice_agent,
                                       {{stun->ip(), stun->port()}});
    IceAgentTestPeer::SetStunEndpoints(*controlled->ice_agent,
                                       {{stun->ip(), stun->port()}});
    IceAgentTestPeer::SetLastKnownExt(*controlling->ice_agent,
                                      controlling->local_ip, "198.51.100.10",
                                      controlling->local_port);
    IceAgentTestPeer::SetLastKnownExt(*controlled->ice_agent,
                                      controlled->local_ip, "203.0.113.20",
                                      controlled->local_port);
    IceAgentTestPeer::SeedPunchSnapshot(*controlling->ice_agent,
                                        controlling->local_ip,
                                        controlling->local_port, "198.51.100.10",
                                        controlling->local_port);
    IceAgentTestPeer::SeedPunchSnapshot(*controlled->ice_agent,
                                        controlled->local_ip,
                                        controlled->local_port, "203.0.113.20",
                                        controlled->local_port);

    // Start real IOStatistics background reporting threads.
    controlling->io_stats->Start();
    controlled->io_stats->Start();
  }

  ~FullStackSession() {
    if (controlling) controlling->Destroy();
    if (controlled) controlled->Destroy();
    if (relay) relay->Stop();
    if (stun) stun->Stop();
  }

  void VerifyBidirectionalSrtp(int count, int timeout_ms = 4000) {
    const uint64_t a_rx0 = controlling->video_rtp_rx.load();
    const uint64_t b_rx0 = controlled->video_rtp_rx.load();
    for (int i = 0; i < count; ++i) {
      assert(controlling->SendVideoSrtp(200));
      assert(controlled->SendVideoSrtp(200));
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
      if (controlling->video_rtp_rx.load() >= a_rx0 + static_cast<uint64_t>(count) &&
          controlled->video_rtp_rx.load() >= b_rx0 + static_cast<uint64_t>(count)) {
        return;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    assert(controlling->video_rtp_rx.load() >= a_rx0 + static_cast<uint64_t>(count));
    assert(controlled->video_rtp_rx.load() >= b_rx0 + static_cast<uint64_t>(count));
  }
};

// =============================================================================
// Scenario 1: 60s Asymmetric Unidirectional Remote Control — Zero Degradation
// Controlling (macOS) continuously sends Video SRTP; Controlled (Android) sends
// 0 media and 0 mouse/keyboard input, only authenticated SRTCP (XR/RR) + RTT.
// =============================================================================
void TestScenario1_Asymmetric60sZeroDegradation() {
  std::cout << "[Scenario 1] 60s asymmetric unidirectional video SRTP + "
               "authenticated SRTCP only..."
            << std::endl;
  FullStackSession s;
  s.stun->SetMappedIpOverride("198.51.100.10");

  // First prove SEC-P1-01 tamper rejection: a 1-bit corrupted SRTCP packet MUST
  // fail OpenSSL AES-128-GCM auth and MUST NOT increment verified control rx.
  const uint64_t ctrl_before = s.controlling->verified_control_rx_packets.load();
  const uint64_t rej_before = s.controlling->rejected_srtcp_packets.load();
  assert(s.controlled->SendSrtcpFeedback(s.controlling->video_ssrc, 18.0, 0,
                                         /*tamper_tag=*/true));
  const auto tamper_deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(2);
  while (s.controlling->rejected_srtcp_packets.load() == rej_before &&
         std::chrono::steady_clock::now() < tamper_deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  assert(s.controlling->rejected_srtcp_packets.load() == rej_before + 1);
  assert(s.controlling->verified_control_rx_packets.load() == ctrl_before);

  // Run 60 full 1-second intervals (60s simulated monotonic time) over live
  // UDP sockets: Controlling sends 20 Video SRTP packets/sec (1200 total),
  // Controlled sends 0 Video/Audio/Input and only 1 authenticated SRTCP/sec.
  int64_t sim_ms = 20000;
  s.controlling->sim_now_ms.store(sim_ms, std::memory_order_release);
  s.controlled->sim_now_ms.store(sim_ms, std::memory_order_release);
  s.controlling->route_monitor.OnRouteChanged(RouteTier::P2P, sim_ms, true, true);
  s.controlled->route_monitor.OnRouteChanged(RouteTier::P2P, sim_ms, true, true);
  s.controlling->ResetRouteTrackingDeltas();
  s.controlled->ResetRouteTrackingDeltas();

  constexpr int kSeconds = 60;
  constexpr int kVideoPktsPerSec = 20;
  uint64_t total_video_sent = 0;

  for (int sec = 1; sec <= kSeconds; ++sec) {
    const uint64_t b_rx_target =
        s.controlled->video_rtp_rx.load() + kVideoPktsPerSec;
    for (int p = 0; p < kVideoPktsPerSec; ++p) {
      assert(s.controlling->SendVideoSrtp(320));
      ++total_video_sent;
    }
    const uint64_t a_ctrl_target =
        s.controlling->verified_control_rx_packets.load() + 1;
    assert(s.controlled->SendSrtcpFeedback(s.controlling->video_ssrc, 18.5,
                                           static_cast<uint32_t>(sec * kVideoPktsPerSec)));

    const auto wait_end =
        std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while ((s.controlled->video_rtp_rx.load() < b_rx_target ||
            s.controlling->verified_control_rx_packets.load() < a_ctrl_target) &&
           std::chrono::steady_clock::now() < wait_end) {
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    assert(s.controlled->video_rtp_rx.load() >= b_rx_target);
    assert(s.controlling->verified_control_rx_packets.load() >= a_ctrl_target);

    sim_ms += 1000;
    const auto a_act = s.controlling->StepRouteQualitySample(sim_ms, 0.0f);
    const auto b_act = s.controlled->StepRouteQualitySample(sim_ms, 0.0f, 18.5);
    assert(a_act.type == RouteActionType::None);
    assert(b_act.type == RouteActionType::None);

    // Exercise real IceAgent::CheckMidSessionRebind on Controlling's ICE loop.
    IceAgentTestPeer::RunCheckMidSessionRebind(
        *s.controlling->ice_agent, g_get_monotonic_time() / 1000);
    assert(!IceAgentTestPeer::SelectedPairIsRelay(*s.controlling->ice_agent));
    assert(!IceAgentTestPeer::SelectedPairIsRelay(*s.controlled->ice_agent));
  }

  const auto a_snap = s.controlling->route_monitor.Snapshot();
  const auto b_snap = s.controlled->route_monitor.Snapshot();
  assert(a_snap.current_tier == RouteTier::P2P);
  assert(b_snap.current_tier == RouteTier::P2P);
  assert(a_snap.degrade_count == 0 && b_snap.degrade_count == 0);
  assert(s.controlling->silent_blackhole_actions.load() == 0);
  assert(s.controlled->silent_blackhole_actions.load() == 0);
  assert(IceAgentTestPeer::LastRebindRecoveryMs(*s.controlling->ice_agent) == 0);
  assert(!IceAgentTestPeer::RebindProbeInFlight(*s.controlling->ice_agent));
  assert(s.controlling->video_rtp_rx.load() == 0);  // Strictly 0 inbound media!
  assert(s.controlled->video_rtp_rx.load() >= total_video_sent);
  assert(s.controlling->verified_control_rx_packets.load() >= kSeconds);

  std::cout << "[PASS] Scenario 1: 60s asymmetric P2P zero-degrade "
               "(video_srp_rx="
            << s.controlled->video_rtp_rx.load()
            << ", verified_srtcp_rx="
            << s.controlling->verified_control_rx_packets.load()
            << ", tampered_srtcp_rejected="
            << s.controlling->rejected_srtcp_packets.load()
            << ", silent_blackhole=0, rebind_false_triggers=0, tier=P2P)"
            << std::endl;
}

// =============================================================================
// Scenario 2: Android v1.8.5 High-Loss (>=20%) UDP Relay Reproduction (>20s)
// Proves:
//   - Controlled NEVER latches relay_fallback_mode_=2
//   - RelayUdp -> RelayTcpTls NEVER bumps degrade_count_
//   - Periodic P2P upgrade is NOT starved and silently Make-Before-Break
//     upgrades back to Direct P2P with 0% loss verified afterward.
// =============================================================================
void TestScenario2_HighLossUdpRelayPeriodicUpgrade() {
  std::cout << "[Scenario 2] High-loss (>=20%) UDP Relay >20s -> Controlled "
               "non-lockout + decoupled degrade_count + periodic MBB upgrade..."
            << std::endl;
  RouteQualityConfig cfg;
  cfg.grace_period_ms = 5000;
  cfg.bad_samples_threshold = 15;
  cfg.window_size = 20;
  cfg.max_loss_rate = 0.10;
  cfg.relay_periodic_upgrade_ms = 15000;
  cfg.max_relay_periodic_upgrade_ms = 180000;

  FullStackSession s(cfg);
  s.stun->SetMappedIpOverride("198.51.100.10");

  // Move both peers onto real UDP Relay first.
  int64_t sim_ms = 100000;
  s.controlling->sim_now_ms.store(sim_ms, std::memory_order_release);
  s.controlled->sim_now_ms.store(sim_ms, std::memory_order_release);
  assert(s.controlling->ice_agent->SetRelayFallbackMode(1, /*manual_force=*/false) == 0);
  assert(s.controlling->WaitRouteIsRelay(true, 5000));
  assert(s.controlled->WaitRouteIsRelay(true, 5000));
  assert(IceAgentTestPeer::SelectedPairIsRelay(*s.controlling->ice_agent));
  assert(IceAgentTestPeer::SelectedPairIsRelay(*s.controlled->ice_agent));

  // Reset both monitors cleanly on RelayUdp (simulating session that started on
  // RelayUdp with 0 prior P2P degradations, matching the v1.8.5 Android log).
  s.controlling->route_monitor.Reset(sim_ms);
  s.controlled->route_monitor.Reset(sim_ms);
  s.controlling->route_monitor.SetAvailableRelays(true, true);
  s.controlled->route_monitor.SetAvailableRelays(true, true);
  s.controlling->route_monitor.OnRouteChanged(RouteTier::RelayUdp, sim_ms, true, true);
  s.controlled->route_monitor.OnRouteChanged(RouteTier::RelayUdp, sim_ms, true, true);
  s.controlling->ResetRouteTrackingDeltas();
  s.controlled->ResetRouteTrackingDeltas();

  // Inject deterministic 25.0% real UDP media packet loss (drop 1 of every 4
  // RTP packets) inside ProgrammableUdpRelay!
  s.relay->SetMediaDropEveryN(4);

  // Wait one real IOStatistics interval while sending real video SRTP across
  // the lossy relay so IOStatistics::MediaLossTracker itself measures >=20% loss.
  uint64_t io_cb_before = 0;
  {
    std::lock_guard<std::mutex> lk(s.controlled->stats_mu);
    io_cb_before = s.controlled->io_callbacks;
  }
  const auto loss_measure_end =
      std::chrono::steady_clock::now() + std::chrono::milliseconds(1500);
  while (std::chrono::steady_clock::now() < loss_measure_end) {
    assert(s.controlling->SendVideoSrtp(280));
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    std::lock_guard<std::mutex> lk(s.controlled->stats_mu);
    if (s.controlled->io_callbacks >= io_cb_before + 1 &&
        s.controlled->latest_io_stats.video_inbound_stats.loss_rate >= 0.20f) {
      break;
    }
  }
  float real_io_measured_loss = 0.0f;
  {
    std::lock_guard<std::mutex> lk(s.controlled->stats_mu);
    real_io_measured_loss =
        s.controlled->latest_io_stats.video_inbound_stats.loss_rate;
  }
  assert(real_io_measured_loss >= 0.20f);
  assert(s.relay->dropped_media_a_to_b() > 0);

  // Run >20s (25 simulated seconds) under >=20% UDP Relay loss:
  // Controlled sees high loss -> triggers SwitchToRelayTcpTls after 15 bad
  // samples, MUST NOT lock relay_fallback_mode_=2 and MUST NOT bump degrade_count_.
  // Controlling also sees high loss for the first 15 samples and then hits
  // periodic-upgrade at +15s..+22s -> automatically upgrades back to Direct P2P!
  bool controlled_hit_tcptls_action = false;
  bool controlling_hit_periodic_upgrade = false;
  for (int sec = 1; sec <= 25; ++sec) {
    // Send real encrypted video packets across the live relay every interval.
    const uint64_t rx_before = s.controlled->video_rtp_rx.load();
    for (int p = 0; p < 16; ++p) {
      assert(s.controlling->SendVideoSrtp(240));
    }
    // Wait until at least 10 of the 16 non-dropped packets arrive.
    const auto wend =
        std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (s.controlled->video_rtp_rx.load() < rx_before + 10 &&
           std::chrono::steady_clock::now() < wend) {
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    assert(s.controlled->video_rtp_rx.load() >= rx_before + 10);

    sim_ms += 1000;
    const auto b_act =
        s.controlled->StepRouteQualitySample(sim_ms, real_io_measured_loss, 42.0);
    if (b_act.type == RouteActionType::SwitchToRelayTcpTls) {
      controlled_hit_tcptls_action = true;
    }
    // Controlled MUST NEVER latch relay_fallback_mode_ != 0 under auto fallback!
    assert(IceAgentTestPeer::RelayFallbackMode(*s.controlled->ice_agent) == 0);
    assert(s.controlled->route_monitor.Snapshot().degrade_count == 0);

    if (!controlling_hit_periodic_upgrade) {
      // Simulate Controlling also observing RelayUdp degradation before upgrade.
      const uint64_t a_rx_before = s.controlling->video_rtp_rx.load();
      for (int p = 0; p < 8; ++p) {
        assert(s.controlled->SendVideoSrtp(160));
      }
      const auto awend =
          std::chrono::steady_clock::now() + std::chrono::seconds(2);
      while (s.controlling->video_rtp_rx.load() < a_rx_before + 6 &&
             std::chrono::steady_clock::now() < awend) {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
      }
      const auto a_act = s.controlling->StepRouteQualitySample(
          sim_ms, real_io_measured_loss, 42.0);
      assert(s.controlling->route_monitor.Snapshot().degrade_count == 0);
      if (a_act.type == RouteActionType::ProbeUpgradeToP2P &&
          a_act.reason == "periodic-upgrade") {
        controlling_hit_periodic_upgrade = true;
      }
    }
  }

  assert(controlled_hit_tcptls_action);
  assert(controlling_hit_periodic_upgrade);
  assert(s.controlled->route_monitor.Snapshot().degrade_count == 0);
  assert(s.controlling->route_monitor.Snapshot().degrade_count == 0);
  assert(IceAgentTestPeer::RelayFallbackMode(*s.controlled->ice_agent) == 0);

  // Periodic upgrade MUST seamlessly Make-Before-Break both peers back to P2P!
  assert(s.controlling->WaitRouteIsRelay(false, 6000));
  assert(s.controlled->WaitRouteIsRelay(false, 6000));
  assert(!IceAgentTestPeer::SelectedPairIsRelay(*s.controlling->ice_agent));
  assert(!IceAgentTestPeer::SelectedPairIsRelay(*s.controlled->ice_agent));

  // Even while the Relay still has 25% loss configured, Direct P2P traffic must
  // flow cleanly with 0% loss!
  const uint64_t relay_fwd_before = s.relay->forwarded_media_a_to_b();
  s.VerifyBidirectionalSrtp(30);
  assert(s.relay->forwarded_media_a_to_b() == relay_fwd_before);

  std::cout << "[PASS] Scenario 2: High-loss UDP Relay recovered to P2P "
               "(real_io_loss="
            << (real_io_measured_loss * 100.0f)
            << "%, controlled_fallback_mode=0, degrade_count=0, "
               "periodic_upgrade_fired=true, upgraded_to=P2P)"
            << std::endl;
}

// =============================================================================
// Scenario 3: Concurrent STUN Refresh & SetRelayFallbackMode(2) Race
// Reproduces the exact race where a periodic P2P upgrade launches an async
// background STUN refresh (TriggerFreshStunAndRepunch) while a concurrent
// SetRelayFallbackMode(2) arrives mid-flight. Verifies the completion callback
// (formerly ice_agent.cpp:4200) does NOT silently swallow the upgrade and both
// peers upgrade back to Direct P2P.
// =============================================================================
void TestScenario3_StunRefreshConcurrentFallbackMode2Race() {
  std::cout << "[Scenario 3] Concurrent STUN refresh + SetRelayFallbackMode(2) "
               "race -> upgrade NOT swallowed, reaches P2P..."
            << std::endl;
  FullStackSession s;
  s.stun->SetMappedIpOverride("198.51.100.10");

  // Put both peers on real UDP Relay first and ensure initial connect-time
  // punch round has finished so we enter steady-state Relay before the next
  // periodic upgrade triggers TriggerFreshStunAndRepunch.
  assert(s.controlling->ice_agent->SetRelayFallbackMode(1, /*manual_force=*/false) == 0);
  assert(s.controlling->WaitRouteIsRelay(true, 5000));
  assert(s.controlled->WaitRouteIsRelay(true, 5000));
  IceAgentTestPeer::FinishInitialPunchForSteadyState(*s.controlling->ice_agent);

  // Delay local STUN server response by 220ms so TriggerFreshStunAndRepunch's
  // background thread stays genuinely in-flight while we race SetRelayFallbackMode(2).
  s.stun->ResetCount();
  s.stun->SetResponseDelayMs(220);

  const uint64_t epoch_before =
      IceAgentTestPeer::PunchEpoch(*s.controlling->ice_agent);
  const int restart_rc = s.controlling->ice_agent->RestartP2pPunch(/*force=*/false);
  assert(restart_rc == 0);

  // Wait until background STUN refresh thread is actually in flight.
  const auto inflight_deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(3);
  while (!IceAgentTestPeer::RebindProbeInFlight(*s.controlling->ice_agent) &&
         std::chrono::steady_clock::now() < inflight_deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  assert(IceAgentTestPeer::RebindProbeInFlight(*s.controlling->ice_agent));

  // Fire concurrent SetRelayFallbackMode(2) while STUN refresh is mid-flight!
  assert(s.controlling->ice_agent->SetRelayFallbackMode(2, /*manual_force=*/false) == 0);
  // Also prove the completion guard at ice_agent.cpp:4448 survives even if
  // relay_fallback_mode_ was transiently stamped to 2 right before completion.
  IceAgentTestPeer::ForceRelayFallbackField(*s.controlling->ice_agent, 2);

  // Wait for STUN refresh thread to finish and dispatch back to GMainContext.
  const auto done_deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while ((IceAgentTestPeer::RebindProbeInFlight(*s.controlling->ice_agent) ||
          IceAgentTestPeer::PunchEpoch(*s.controlling->ice_agent) <= epoch_before) &&
         std::chrono::steady_clock::now() < done_deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }

  assert(s.stun->request_count() >= 1);
  assert(IceAgentTestPeer::PunchEpoch(*s.controlling->ice_agent) > epoch_before);
  assert(IceAgentTestPeer::RelayFallbackMode(*s.controlling->ice_agent) == 0);
  assert(s.controlling->WaitRouteIsRelay(false, 6000));
  assert(s.controlled->WaitRouteIsRelay(false, 6000));
  s.VerifyBidirectionalSrtp(20);

#ifdef NICE_AGENT_HAS_RELAY_NOMINATION_CLEANUP
  // Also explicitly stress the libnice pruned-direct-pair rebuild fix:
  // switch back to Relay, flip mode=0 (turning direct pair WAITING) then
  // immediately mode=2 (causing relay nomination + priv_prune_pending_checks
  // to prune WAITING direct pairs), then verify mode=0 rebuilds direct pairs
  // from surviving local/remote candidates and recovers P2P cleanly!
  assert(s.controlling->ice_agent->SetRelayFallbackMode(1, false) == 0);
  assert(s.controlling->WaitRouteIsRelay(true, 5000));
  assert(s.controlled->WaitRouteIsRelay(true, 5000));
  IceAgentTestPeer::InvokeOnIceContext(*s.controlling->ice_agent, [&]() {
    assert(nice_agent_set_relay_fallback(
               s.controlling->ice_agent->agent_.load(),
               s.controlling->ice_agent->stream_id_, 1, 0) == TRUE);
    assert(nice_agent_set_relay_fallback(
               s.controlling->ice_agent->agent_.load(),
               s.controlling->ice_agent->stream_id_, 1, 2) == TRUE);
  });
  std::this_thread::sleep_for(std::chrono::milliseconds(120));
  assert(IceAgentTestPeer::CallNiceRelayFallback(*s.controlling->ice_agent, 0));
  assert(s.controlling->WaitRouteIsRelay(false, 6000));
  assert(s.controlled->WaitRouteIsRelay(false, 6000));
  s.VerifyBidirectionalSrtp(10);
#endif

  std::cout << "[PASS] Scenario 3: STUN refresh + SetRelayFallbackMode(2) race "
               "survived (stun_reqs="
            << s.stun->request_count() << ", punch_epoch=" << epoch_before
            << "->" << IceAgentTestPeer::PunchEpoch(*s.controlling->ice_agent)
            << ", fallback_mode=0, upgraded_to=P2P)"
            << std::endl;
}

// =============================================================================
// Scenario 4: Network Change Make-Before-Break Silent Upgrade
// On auto-degraded Relay inside 120s cooldown:
//   - NotifyNetworkChanged(true) clears cooldown immediately and schedules a
//     1500ms debounced upgrade probe
//   - During the MBB transition, existing Relay SRTP traffic flows continuously
//     with zero interruption
//   - Once direct connectivity succeeds, peers switch atomically back to P2P.
// =============================================================================
void TestScenario4_NetworkChangeMakeBeforeBreakUpgrade() {
  std::cout << "[Scenario 4] Auto-degraded Relay + cooldown -> "
               "NotifyNetworkChanged(true) clears cooldown, 1.5s debounce, "
               "continuous MBB flow -> atomic P2P switch..."
            << std::endl;
  RouteQualityConfig cfg;
  cfg.grace_period_ms = 5000;
  cfg.bad_samples_threshold = 5;
  cfg.window_size = 10;
  cfg.max_loss_rate = 0.10;
  cfg.upgrade_cooldown_ms = 120000;
  cfg.max_upgrade_cooldown_ms = 300000;
  cfg.relay_periodic_upgrade_ms = 15000;

  FullStackSession s(cfg);
  s.stun->SetMappedIpOverride("198.51.100.10");

  // Trigger a genuine auto-degradation from P2P -> RelayUdp on Controlling to
  // put RouteQualityMonitor into real 120s cooldown (degrade_count == 1).
  int64_t sim_ms = 50000;
  s.controlling->sim_now_ms.store(sim_ms, std::memory_order_release);
  s.controlling->route_monitor.Reset(sim_ms);
  s.controlling->route_monitor.SetAvailableRelays(true, true);
  s.controlling->route_monitor.OnRouteChanged(RouteTier::P2P, sim_ms, true, true);
  s.controlling->ResetRouteTrackingDeltas();

  // Advance past grace period (5s) then feed 5 high-loss samples.
  sim_ms += 6000;
  bool degraded_to_relay = false;
  for (int i = 0; i < 6; ++i) {
    assert(s.controlled->SendVideoSrtp(120));
    for (int k = 0; k < 5; ++k) assert(s.controlled->SendVideoSrtp(120));
    std::this_thread::sleep_for(std::chrono::milliseconds(15));
    sim_ms += 1000;
    const auto act = s.controlling->StepRouteQualitySample(sim_ms, 0.25f, 35.0);
    if (act.type == RouteActionType::SwitchToRelayUdp) {
      degraded_to_relay = true;
      break;
    }
  }
  assert(degraded_to_relay);
  assert(s.controlling->WaitRouteIsRelay(true, 5000));
  assert(s.controlled->WaitRouteIsRelay(true, 5000));

  const auto snap_before = s.controlling->route_monitor.Snapshot();
  assert(snap_before.current_tier == RouteTier::RelayUdp);
  assert(snap_before.degrade_count == 1);
  assert(snap_before.next_upgrade_probe_ms >= sim_ms + 100000);

  // Add a small STUN delay so the MBB upgrade window visibly spans multiple
  // continuous Relay data packets before atomic P2P switchover.
  s.stun->SetResponseDelayMs(250);

  // Start a continuous background SRTP video stream on Controlling across the
  // MBB transition so we can prove existing Relay flow NEVER interrupts.
  std::atomic<bool> stop_stream{false};
  std::atomic<uint64_t> sent_during_mbb{0};
  const uint64_t relay_fwd_start = s.relay->forwarded_media_a_to_b();
  const uint64_t b_rx_start = s.controlled->video_rtp_rx.load();
  std::thread media_feeder([&]() {
    while (!stop_stream.load(std::memory_order_acquire)) {
      if (s.controlling->SendVideoSrtp(200)) {
        sent_during_mbb.fetch_add(1, std::memory_order_relaxed);
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(15));
    }
  });

  // Allow some initial Relay media to flow before triggering network change.
  std::this_thread::sleep_for(std::chrono::milliseconds(80));
  const uint64_t relay_fwd_pre_change = s.relay->forwarded_media_a_to_b();
  assert(relay_fwd_pre_change > relay_fwd_start);

  // Step 1: Verify RouteQualityMonitor::OnNetworkChanged clears 120s cooldown
  // immediately and fires ProbeUpgradeToP2P strictly after 1500ms debounce!
  IceAgentTestPeer::ClearExternalNetChangeDebounce(*s.controlling->ice_agent);
  s.controlling->route_monitor.OnNetworkChanged(sim_ms);
  const auto snap_after_net = s.controlling->route_monitor.Snapshot();
  assert(snap_after_net.next_upgrade_probe_ms == 0);

  // Before 1500ms debounce (+1400ms): MUST NOT fire yet; Relay continues live.
  sim_ms += 1400;
  const auto act_early = s.controlling->StepRouteQualitySample(sim_ms, 0.0f, 30.0);
  assert(act_early.type == RouteActionType::None);
  assert(IceAgentTestPeer::SelectedPairIsRelay(*s.controlling->ice_agent));

  // At +1500ms debounce boundary (+100ms more): fires network-changed upgrade!
  sim_ms += 100;
  const auto act_debounced =
      s.controlling->StepRouteQualitySample(sim_ms, 0.0f, 30.0);
  assert(act_debounced.type == RouteActionType::ProbeUpgradeToP2P);
  assert(act_debounced.reason == "network-changed");

  // Also notify IceAgent directly via OnExternalNetworkChanged(true) to cover
  // the OS/native network-monitor path concurrently with active Relay traffic.
  s.controlling->ice_agent->OnExternalNetworkChanged(/*has_active_network=*/true,
                                                     /*from_transport=*/true);

  // Verify Relay kept forwarding during the 250ms STUN refresh MBB window, then
  // both peers atomically switch to Direct P2P.
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  const uint64_t relay_fwd_mid_mbb = s.relay->forwarded_media_a_to_b();
  assert(relay_fwd_mid_mbb > relay_fwd_pre_change);

  assert(s.controlling->WaitRouteIsRelay(false, 6000));
  assert(s.controlled->WaitRouteIsRelay(false, 6000));

  // Keep streaming briefly on P2P, then stop feeder and assert continuous RX.
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  stop_stream.store(true, std::memory_order_release);
  media_feeder.join();

  const uint64_t total_rx_during_mbb =
      s.controlled->video_rtp_rx.load() - b_rx_start;
  assert(total_rx_during_mbb >= sent_during_mbb.load() - 2);
  s.VerifyBidirectionalSrtp(20);

  std::cout << "[PASS] Scenario 4: Network-change MBB upgrade "
               "(cooldown_cleared=true, debounce_ms=1500, relay_pkts_during_mbb="
            << (relay_fwd_mid_mbb - relay_fwd_pre_change)
            << ", total_srp_rx=" << total_rx_during_mbb << "/"
            << sent_during_mbb.load() << ", switched_to=P2P)" << std::endl;
}

// =============================================================================
// Scenario 5: Healthy Direct P2P Interference Immunity (4-vector assault)
// While on healthy Direct P2P:
//   (1) External network change notification while active local NIC survives
//   (2) 2.5s inbound micro-jitter triggering CheckMidSessionRebind window
//   (3) Late in-band PunchHello from peer (peer-inband-mbb-bridge guard)
//   (4) Replayed stale relay STUN Binding Request carrying USE-CANDIDATE /
//       NOMINATION toward Controlled (libnice Fix B guard)
// Asserts 100% retention on Direct P2P with 0 relay fallbacks!
// =============================================================================
void TestScenario5_HealthyP2pInterferenceImmunity() {
  std::cout << "[Scenario 5] Healthy P2P 4-vector interference immunity "
               "(ext-net-change + 2.5s jitter + late PunchHello + stale "
               "USE-CANDIDATE replay)..."
            << std::endl;
  FullStackSession s;
  s.stun->SetMappedIpOverride("198.51.100.10");

  // Preparation: capture real Controlling relay STUN Binding Requests carrying
  // USE-CANDIDATE + NOMINATION, then return cleanly to healthy Direct P2P.
  s.relay->ClearCapturedStun();
  s.relay->SetCaptureStunAtoB(true);
  assert(s.controlling->ice_agent->SetRelayFallbackMode(1, false) == 0);
  assert(s.controlling->WaitRouteIsRelay(true, 5000));
  assert(s.controlled->WaitRouteIsRelay(true, 5000));
  s.VerifyBidirectionalSrtp(5);
  s.relay->SetCaptureStunAtoB(false);
  const auto stale_relay_stuns = s.relay->SnapshotCapturedStun();
  assert(!stale_relay_stuns.empty());

  // Return to healthy Direct P2P and exchange fresh media.
  assert(s.controlling->ice_agent->SetRelayFallbackMode(0, false) == 0);
  assert(s.controlling->WaitRouteIsRelay(false, 5000));
  assert(s.controlled->WaitRouteIsRelay(false, 5000));
  s.VerifyBidirectionalSrtp(15);

  const uint64_t a_pairs_before = [&]() {
    std::lock_guard<std::mutex> lk(s.controlling->state_mu);
    return s.controlling->selected_pair_events;
  }();
  const uint64_t b_pairs_before = [&]() {
    std::lock_guard<std::mutex> lk(s.controlled->state_mu);
    return s.controlled->selected_pair_events;
  }();

  // Vector 1: External network change notification while active local NIC is
  // still alive -> must NOT trigger re-punch or leave Direct P2P.
  const uint64_t epoch_before =
      IceAgentTestPeer::PunchEpoch(*s.controlling->ice_agent);
  IceAgentTestPeer::ClearExternalNetChangeDebounce(*s.controlling->ice_agent);
  s.controlling->ice_agent->OnExternalNetworkChanged(/*has_active_network=*/true,
                                                     /*from_transport=*/true);
  std::this_thread::sleep_for(std::chrono::milliseconds(150));
  assert(IceAgentTestPeer::PunchEpoch(*s.controlling->ice_agent) == epoch_before);
  assert(!IceAgentTestPeer::SelectedPairIsRelay(*s.controlling->ice_agent));
  assert(!IceAgentTestPeer::SelectedPairIsRelay(*s.controlled->ice_agent));

  // Vector 2: 2.5s inbound micro-jitter (above legacy 2.0s bug threshold, below
  // new 5.0s kB2RxStallCheckMs threshold) while Controlling actively transmits.
  const int64_t real_now_ms = g_get_monotonic_time() / 1000;
  IceAgentTestPeer::SetLastP2pRxMs(*s.controlling->ice_agent,
                                   real_now_ms - 2500, real_now_ms - 50);
  IceAgentTestPeer::RunCheckMidSessionRebind(*s.controlling->ice_agent,
                                             real_now_ms);
  assert(!IceAgentTestPeer::RebindProbeInFlight(*s.controlling->ice_agent));
  assert(!IceAgentTestPeer::RebindMbbPending(*s.controlling->ice_agent));
  assert(IceAgentTestPeer::LastRebindRecoveryMs(*s.controlling->ice_agent) == 0);
  assert(!IceAgentTestPeer::SelectedPairIsRelay(*s.controlling->ice_agent));

  // Refresh P2P activity so Direct P2P is healthy (<4s) for Vector 3.
  s.VerifyBidirectionalSrtp(5);

  // Vector 3: Inject a valid, authenticated, late in-band PunchHello directly
  // into Controlling & Controlled HandlePunchPacket -> healthy direct guard
  // MUST ignore it without triggering peer-inband-mbb-bridge relay fallback!
  punch::Keys offer_keys{};
  punch::Id offer_gen{};
  assert(IceAgentTestPeer::ExportInbandPunchKeys(*s.controlling->ice_agent,
                                                 offer_keys, offer_gen));
  punch::Id dummy_round{};
  dummy_round.fill(0x33);
  const std::string hello_json =
      "{\"mode\":\"pool-wide-retry\",\"mapping\":\"stable\",\"public_ip\":"
      "\"203.0.113.20\",\"public_port\":44000,\"epoch\":99}";
  const punch::Bytes payload(hello_json.begin(), hello_json.end());
  const punch::Bytes from_answer_hello = punch::Encode(
      {punch::Kind::Hello, offer_gen, dummy_round, /*sequence=*/7, payload},
      offer_keys.answer_control);
  const punch::Bytes from_offer_hello = punch::Encode(
      {punch::Kind::Hello, offer_gen, dummy_round, /*sequence=*/8, payload},
      offer_keys.offer_control);
  IceAgentTestPeer::InjectInbandPunchPacket(*s.controlling->ice_agent,
                                            from_answer_hello);
  IceAgentTestPeer::InjectInbandPunchPacket(*s.controlled->ice_agent,
                                            from_offer_hello);
  std::this_thread::sleep_for(std::chrono::milliseconds(150));
  assert(!IceAgentTestPeer::RebindMbbPending(*s.controlling->ice_agent));
  assert(!IceAgentTestPeer::RebindMbbPending(*s.controlled->ice_agent));
  assert(!IceAgentTestPeer::SelectedPairIsRelay(*s.controlling->ice_agent));
  assert(!IceAgentTestPeer::SelectedPairIsRelay(*s.controlled->ice_agent));

  // Vector 4: Replay all captured stale relay STUN Binding Requests (carrying
  // USE-CANDIDATE + old NOMINATION) toward Controlled's relay peer port!
#ifdef NICE_AGENT_HAS_RELAY_NOMINATION_CLEANUP
  for (const auto& pkt : stale_relay_stuns) {
    s.relay->ReplayToB(pkt);
  }
  std::this_thread::sleep_for(std::chrono::milliseconds(350));
  assert(!IceAgentTestPeer::SelectedPairIsRelay(*s.controlling->ice_agent));
  assert(!IceAgentTestPeer::SelectedPairIsRelay(*s.controlled->ice_agent));
  {
    std::lock_guard<std::mutex> lk(s.controlling->state_mu);
    assert(s.controlling->selected_pair_events == a_pairs_before);
  }
  {
    std::lock_guard<std::mutex> lk(s.controlled->state_mu);
    assert(s.controlled->selected_pair_events == b_pairs_before);
  }
  s.VerifyBidirectionalSrtp(15);
  std::cout << "[PASS] Scenario 5: Healthy P2P immune to all 4 vectors "
               "(ext_net_change=ignored, jitter_2.5s=0_rebind, "
               "late_hello=ignored, stale_stun_replayed="
            << stale_relay_stuns.size()
            << ", relay_switches=0, tier=P2P)" << std::endl;
#else
  (void)a_pairs_before;
  (void)b_pairs_before;
  s.VerifyBidirectionalSrtp(15);
  std::cout << "[PASS] Scenario 5 (legacy cached libnice compat): Vectors 1-3 "
               "verified; Vector 4 strict stale-replay guard requires "
               "NICE_AGENT_HAS_RELAY_NOMINATION_CLEANUP"
            << std::endl;
#endif
}

// =============================================================================
// Scenario 6: ForceRelay Debug Mode Protection & Auto Recovery
// When ForceRelay debug mode is enabled:
//   - NotifyNetworkChanged(true), RestartP2pPunch(false), and >60s periodic
//     sampling MUST trigger 0 unauthorized P2P upgrades
//   - Switching back to Auto restores automatic silent P2P upgrade cleanly!
// =============================================================================
void TestScenario6_ForceRelayProtectionAndAutoRestore() {
  std::cout << "[Scenario 6] ForceRelay debug lock protection -> 0 auto "
               "upgrades under net-change & >60s -> Auto restores P2P..."
            << std::endl;
  RouteQualityConfig cfg;
  cfg.relay_periodic_upgrade_ms = 15000;
  cfg.max_relay_periodic_upgrade_ms = 180000;

  FullStackSession s(cfg);
  s.stun->SetMappedIpOverride("198.51.100.10");

  int64_t sim_ms = 200000;
  s.controlling->sim_now_ms.store(sim_ms, std::memory_order_release);
  s.controlled->sim_now_ms.store(sim_ms, std::memory_order_release);

  // Engage ForceRelay debug mode on Controlling via production SwitchNetworkRoute.
  s.controlling->SwitchNetworkRoute(MiniRtcRouteForceRelayUdp);
  assert(s.controlling->ice_agent->IsForceRelayLocked());
  assert(s.controlling->WaitRouteIsRelay(true, 5000));
  assert(s.controlled->WaitRouteIsRelay(true, 5000));
  s.VerifyBidirectionalSrtp(10);

  const uint64_t epoch_locked =
      IceAgentTestPeer::PunchEpoch(*s.controlling->ice_agent);
  const uint64_t upgrades_before =
      s.controlling->periodic_upgrade_actions.load() +
      s.controlling->network_changed_upgrade_actions.load() +
      s.controlling->other_upgrade_actions.load();

  // Assault ForceRelay with NotifyNetworkChanged(true), RestartP2pPunch(false),
  // and 65 simulated seconds (>4x periodic interval).
  IceAgentTestPeer::ClearExternalNetChangeDebounce(*s.controlling->ice_agent);
  s.controlling->NotifyNetworkChanged(/*has_active_network=*/true);
  assert(s.controlling->ice_agent->RestartP2pPunch(/*force=*/false) == 0);
  for (int sec = 1; sec <= 65; ++sec) {
    sim_ms += 1000;
    const auto act = s.controlling->StepRouteQualitySample(sim_ms, 0.0f, 35.0);
    assert(act.type == RouteActionType::None);
  }
  std::this_thread::sleep_for(std::chrono::milliseconds(200));

  const uint64_t upgrades_after_locked =
      s.controlling->periodic_upgrade_actions.load() +
      s.controlling->network_changed_upgrade_actions.load() +
      s.controlling->other_upgrade_actions.load();
  assert(upgrades_after_locked == upgrades_before);
  assert(s.controlling->ice_agent->IsForceRelayLocked());
  assert(IceAgentTestPeer::PunchEpoch(*s.controlling->ice_agent) == epoch_locked);
  assert(IceAgentTestPeer::SelectedPairIsRelay(*s.controlling->ice_agent));
  assert(IceAgentTestPeer::SelectedPairIsRelay(*s.controlled->ice_agent));

  // Switch back to Auto -> verify ForceRelay lock clears and automatic silent
  // upgrade restores Direct P2P cleanly!
  s.controlling->SwitchNetworkRoute(MiniRtcRouteAuto);
  assert(!s.controlling->ice_agent->IsForceRelayLocked());
  IceAgentTestPeer::ClearExternalNetChangeDebounce(*s.controlling->ice_agent);
  s.controlling->NotifyNetworkChanged(/*has_active_network=*/true);
  sim_ms += 1500;
  const auto restore_act =
      s.controlling->StepRouteQualitySample(sim_ms, 0.0f, 35.0);
  assert(restore_act.type == RouteActionType::ProbeUpgradeToP2P);
  assert(restore_act.reason == "network-changed");

  assert(s.controlling->WaitRouteIsRelay(false, 6000));
  assert(s.controlled->WaitRouteIsRelay(false, 6000));
  assert(!IceAgentTestPeer::SelectedPairIsRelay(*s.controlling->ice_agent));
  assert(!IceAgentTestPeer::SelectedPairIsRelay(*s.controlled->ice_agent));
  s.VerifyBidirectionalSrtp(15);

  std::cout << "[PASS] Scenario 6: ForceRelay locked 65s+net_change with 0 "
               "upgrades; Auto restored silent upgrade to P2P"
            << std::endl;
}

}  // namespace minirtc

int main() {
  // Isolate loopback test from external STUN/firewall/OS-monitor probes.
  setenv("MINIRTC_STUN_FALLBACK", "0", 1);
  setenv("MINIRTC_PUNCH_FIREWALL_PROBE", "0", 1);
  setenv("MINIRTC_DISABLE_OS_NET_MONITOR", "1", 1);
  setenv("MINIRTC_ICE_PATH_HISTORY", "0", 1);
  setenv("MINIRTC_ICE_PATH_CACHE", "0", 1);
  setenv("MINIRTC_AUX_STUN_PROBES", "0", 1);
  setenv("MINIRTC_NAT_PROFILE_CACHE", "0", 1);

  minirtc::TestScenario1_Asymmetric60sZeroDegradation();
  minirtc::TestScenario2_HighLossUdpRelayPeriodicUpgrade();
  minirtc::TestScenario3_StunRefreshConcurrentFallbackMode2Race();
  minirtc::TestScenario4_NetworkChangeMakeBeforeBreakUpgrade();
  minirtc::TestScenario5_HealthyP2pInterferenceImmunity();
  minirtc::TestScenario6_ForceRelayProtectionAndAutoRestore();

  std::cout << "p2p_full_stack_e2e_test: ALL 6 SCENARIOS PASSED" << std::endl;
  return 0;
}
