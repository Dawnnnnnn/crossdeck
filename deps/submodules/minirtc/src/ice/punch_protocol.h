/*
 * @Author: DI JUNKUN
 * @Date: 2026-09-14
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _PUNCH_PROTOCOL_H_
#define _PUNCH_PROTOCOL_H_

#include <array>
#include <bitset>
#include <cstdint>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <vector>

namespace minirtc::punch {
using Id = std::array<uint8_t, 16>;
using Key = std::array<uint8_t, 32>;
using Bytes = std::vector<uint8_t>;
using Json = nlohmann::json;
constexpr size_t kHeaderSize = 44, kTagSize = 16, kControlMax = 1400,
                 kProbeSize = 80;
enum class Kind : uint8_t {
  Hello = 1,
  Prepare = 2,
  Ready = 3,
  Start = 4,
  Started = 5,
  Cancel = 7,
  Probe = 0x20,
  Ack = 0x21,
  ObservedAddr = 0x22
};
enum class Domain { Control, Probe };
struct Keys {
  Key offer_control{}, answer_control{}, offer_probe{}, answer_probe{};
  void Clear();
  ~Keys() { Clear(); }
};
struct Packet {
  Kind kind;
  Id generation{}, round{};
  uint32_t sequence = 0;
  Bytes payload;
};
struct Probe {
  uint64_t socket = 0;
  std::array<uint8_t, 12> nonce{};
};
struct ObservedAddr {
  uint64_t socket = 0;
  std::string ip;
  uint16_t port = 0;
};
bool IsMagic(const uint8_t* data, size_t size);
bool IsZero(const Id& id);
Bytes GenerationContext(const std::string& offer, const std::string& answer);
Id GenerationId(const Bytes& context);
Bytes Encode(const Packet& packet, const Key& key);
std::optional<Packet> Decode(const uint8_t* data, size_t size, const Key& key,
                             Domain domain, const Id& generation);
std::optional<Json> ParseControl(Kind kind, const Bytes& payload);
Bytes ControlPayload(Kind kind, const Json& value);
// A negotiated stable/stable pair uses a single punch attempt in v1.
inline bool IsStablePairPlan(const Json& plan) {
  return plan.value("max_attempts", 0u) == 1;
}
inline bool IsV2Plan(const Json& plan) {
  return plan.is_object() && plan.contains("strategy") &&
         plan["strategy"].is_string();
}
inline bool IsV2Hello(const Json& hello) {
  return hello.is_object() && hello.value("mode", "") == "enhanced-v2";
}
inline bool IsPeerUdpBlocked(const Json& hello) {
  return hello.is_object() && hello.value("udp_blocked", false);
}
Bytes ProbePayload(const Probe& probe);
std::optional<Probe> ParseProbe(const Bytes& payload);
Bytes ObservedAddrPayload(const ObservedAddr& obs);
std::optional<ObservedAddr> ParseObservedAddr(const Bytes& payload);
// Compact 20-byte IPv4 observed-address payload carried inside an optional
// 80-byte Kind::Ack packet so it traverses unmodified libnice probe_shape()
// filters while older peers safely ignore the non-matching nonce.
Bytes ObservedAddrAckPayload(const ObservedAddr& obs);
std::optional<ObservedAddr> ParseObservedAddrAck(const Bytes& payload);
std::string Digest(const Bytes& bytes);
bool ValidIpv4(const std::string& ip);
bool ValidIp(const std::string& ip);
// Derive authenticated punch keys from ICE credentials for standalone (no-TURN/pre-DTLS) mode.
bool DeriveStandalonePunchKeys(const std::string& offer_ufrag,
                               const std::string& offer_pwd,
                               const std::string& answer_ufrag,
                               const std::string& answer_pwd, Keys& keys,
                               Id& generation);
// Encode/decode an authenticated control packet for transparent relay via signaling candidates.
std::string EncodeSignalingControlCandidate(const Bytes& control_packet);
std::optional<Bytes> DecodeSignalingControlCandidate(const std::string& wire);

// Keep authenticated packet digests too: reuse of one sequence with different
// contents is a conflict, not an idempotent retransmission. No sequence wrap.
class ReplayWindow {
 public:
  static constexpr uint32_t kWindowSize = 2048;
  enum class Result { Fresh, Duplicate, TooOld, Conflict };
  Result Accept(uint32_t sequence, const Bytes& authenticated_packet);

 private:
  uint32_t high_ = 0;
  std::bitset<kWindowSize> seen_;
  std::vector<Key> digests_{kWindowSize};
};
}  // namespace minirtc::punch

#endif
