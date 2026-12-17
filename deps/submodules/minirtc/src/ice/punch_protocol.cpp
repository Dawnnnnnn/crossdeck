#include "punch_protocol.h"

#include <openssl/crypto.h>
#include <openssl/hmac.h>
#include <openssl/sha.h>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#endif

#include <algorithm>
#include <limits>
#include <set>
#include <stdexcept>

#include "ice_utils.h"
#include "nat_traversal.h"

namespace minirtc::punch {
namespace {
constexpr uint8_t magic[] = {0xf3, 0x4d, 0x50, 0x31};
void Put(Bytes& out, uint64_t n, size_t count) {
  for (size_t i = count; i; --i)
    out.push_back(static_cast<uint8_t>(n >> ((i - 1) * 8)));
}
uint64_t Get(const uint8_t* p, size_t count) {
  uint64_t n = 0;
  for (size_t i = 0; i < count; ++i) n = (n << 8) | p[i];
  return n;
}
Key Sha(const Bytes& b) {
  Key out{};
  SHA256(b.data(), b.size(), out.data());
  return out;
}
Key Tag(const uint8_t* data, size_t size, const Key& key) {
  Key out{};
  unsigned n = 0;
  if (!HMAC(EVP_sha256(), key.data(), key.size(), data, size, out.data(), &n) ||
      n != out.size())
    throw std::runtime_error("UDP punch HMAC failed");
  return out;
}
bool Fields(const Json& j, std::initializer_list<const char*> fields,
            const char* optional = nullptr) {
  const size_t optional_count = optional && j.contains(optional) ? 1 : 0;
  if (!j.is_object() || j.size() != fields.size() + optional_count) return false;
  for (auto f : fields)
    if (!j.contains(f)) return false;
  return true;
}
bool FieldsWithOptional(const Json& j,
                        std::initializer_list<const char*> required,
                        std::initializer_list<const char*> optional) {
  if (!j.is_object()) return false;
  for (auto f : required)
    if (!j.contains(f)) return false;
  size_t allowed = required.size();
  for (auto f : optional)
    if (j.contains(f)) ++allowed;
  return j.size() == allowed;
}
bool Number(const Json& j, uint64_t low, uint64_t high) {
  if (!j.is_number_integer() ||
      (!j.is_number_unsigned() && j.get<int64_t>() < 0))
    return false;
  const auto n = j.get<uint64_t>();
  return n >= low && n <= high;
}
bool String(const Json& j, size_t low, size_t high) {
  return j.is_string() && j.get_ref<const std::string&>().size() >= low &&
         j.get_ref<const std::string&>().size() <= high &&
         j.get_ref<const std::string&>().find('\0') == std::string::npos;
}
bool HexDigest(const Json& j) {
  if (!String(j, 64, 64)) return false;
  const auto& s = j.get_ref<const std::string&>();
  return std::all_of(s.begin(), s.end(), [](char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
  });
}
bool Ip(const Json& j) {
  return String(j, 7, 15) && ValidIpv4(j.get<std::string>());
}
bool AnyIp(const Json& j) {
  return String(j, 2, 45) && ValidIp(j.get<std::string>());
}
bool Endpoint(const Json& j) {
  return Fields(j, {"ip", "port"}) && Ip(j["ip"]) &&
         Number(j["port"], 1, 65535);
}
bool AnyEndpoint(const Json& j) {
  return Fields(j, {"ip", "port"}) && AnyIp(j["ip"]) &&
         Number(j["port"], 1, 65535);
}
bool SignedRange(const Json& j, int64_t low, int64_t high) {
  if (!j.is_number_integer()) return false;
  const auto n = j.get<int64_t>();
  return n >= low && n <= high;
}
bool BoolField(const Json& j) { return j.is_boolean(); }
bool Budget(const Json& j) {
  return Fields(j, {"pool_size", "target_port_count", "probe_pps",
                    "burst_packets", "pool_probe_rounds", "round_duration_ms",
                    "ice_finish_reserve_ms", "probe_packet_budget",
                    "control_packet_budget", "promoted_endpoint_limit"}) &&
         Number(j["pool_size"], 1, 128) &&
         Number(j["target_port_count"], 1, 1024) &&
         Number(j["probe_pps"], 1, 200) && Number(j["burst_packets"], 1, 8) &&
         Number(j["pool_probe_rounds"], 1, 3) &&
         Number(j["round_duration_ms"], 1, 15000) &&
         Number(j["ice_finish_reserve_ms"], 3000, 15000) &&
         Number(j["probe_packet_budget"], 1, 1024) &&
         Number(j["control_packet_budget"], 1, 48) &&
         Number(j["promoted_endpoint_limit"], 1, 8);
}
bool V2Budget(const Json& j) {
  return Fields(j, {"pool", "cc_sock", "cc_port", "ll_sock", "sym_port",
                    "ports", "lin", "pps", "dur", "epoch", "rot", "reroll",
                    "fb", "stag", "swap", "ver", "sver", "pkts", "ctrl",
                    "prom"}) &&
         Number(j["pool"], 1, 384) && Number(j["cc_sock"], 1, 384) &&
         Number(j["cc_port"], 1, 1024) && Number(j["ll_sock"], 1, 128) &&
         Number(j["sym_port"], 1, 300) && Number(j["ports"], 1, 1024) &&
         Number(j["lin"], 1, 256) && Number(j["pps"], 1, 400) &&
         Number(j["dur"], 5000, 300000) && Number(j["epoch"], 2000, 60000) &&
         Number(j["rot"], 1000, 60000) && Number(j["reroll"], 5000, 180000) &&
         Number(j["fb"], 1000, 30000) && Number(j["stag"], 0, 10000) &&
         Number(j["swap"], 1, 20) && Number(j["ver"], 1000, 60000) &&
         Number(j["sver"], 2000, 180000) && Number(j["pkts"], 1, 65536) &&
         Number(j["ctrl"], 1, 256) && Number(j["prom"], 1, 16);
}
bool ExtraIpList(const Json& j) {
  if (!j.is_array() || j.size() > 15) return false;
  for (const auto& item : j) {
    if (!AnyIp(item)) return false;
  }
  return true;
}
bool FilterName(const Json& j) {
  static const std::set<std::string> kFilters{
      "full-cone", "restricted", "port-restricted", "unknown"};
  return j.is_string() && kFilters.count(j.get<std::string>()) > 0;
}
bool V2TcpInfo(const Json& t) {
  static const std::set<std::string> kTcpNats{
      "none", "cone", "linear-symmetric", "symmetric", "blocked", "unknown"};
  return FieldsWithOptional(t, {"ip", "port", "nat"}, {"extra_ips", "step"}) &&
         AnyIp(t["ip"]) && Number(t["port"], 1, 65535) &&
         t["nat"].is_string() && kTcpNats.count(t["nat"].get<std::string>()) &&
         (!t.contains("extra_ips") || ExtraIpList(t["extra_ips"])) &&
         (!t.contains("step") || SignedRange(t["step"], -64, 64));
}
bool V2CandidateGroup(const Json& g) {
  return FieldsWithOptional(g,
                            {"ip", "port", "local_ip", "local_port", "socket",
                             "foundation", "nat", "step", "jitter", "family",
                             "cost"},
                            {"extra_ips", "filter"}) &&
         AnyIp(g["ip"]) && Number(g["port"], 1, 65535) &&
         AnyIp(g["local_ip"]) && Number(g["local_port"], 1, 65535) &&
         Number(g["socket"], 1, std::numeric_limits<uint64_t>::max()) &&
         String(g["foundation"], 1, 32) &&
         std::set<std::string>{"none", "cone", "linear-symmetric",
                               "random-symmetric", "unknown"}
             .count(g["nat"].is_string() ? g["nat"].get<std::string>() : "") &&
         SignedRange(g["step"], -1024, 1024) &&
         SignedRange(g["jitter"], 0, 64) &&
         (g["family"] == 4 || g["family"] == 6) &&
         Number(g["cost"], 0, 1000) &&
         (!g.contains("extra_ips") || ExtraIpList(g["extra_ips"])) &&
         (!g.contains("filter") || FilterName(g["filter"]));
}
bool Schema(Kind kind, const Json& j) {
  switch (kind) {
    case Kind::Hello: {
      if (!j.is_object() || !j.contains("mode") || !j["mode"].is_string())
        return false;
      const auto mode = j["mode"].get<std::string>();
      if (mode == "enhanced-v2") {
        if (!FieldsWithOptional(j,
                                {"base", "samples", "budget", "v2_budget",
                                 "remaining_ms", "mode", "candidates"},
                                {"tcp", "udp_blocked"}) ||
            !Budget(j["budget"]) || !V2Budget(j["v2_budget"]) ||
            !Number(j["remaining_ms"], 1, 300000) ||
            (j.contains("tcp") && !V2TcpInfo(j["tcp"])) ||
            (j.contains("udp_blocked") && !BoolField(j["udp_blocked"])))
          return false;
        const auto& base = j["base"];
        if (!Fields(base, {"ip", "port", "socket", "foundation", "component"}) ||
            !AnyIp(base["ip"]) || !Number(base["port"], 1, 65535) ||
            !Number(base["socket"], 1, std::numeric_limits<uint64_t>::max()) ||
            !String(base["foundation"], 1, 32) ||
            !Number(base["component"], 1, 1))
          return false;
        const auto& samples = j["samples"];
        if (!samples.is_array() || samples.size() > 6) return false;
        for (const auto& s : samples)
          if (!Fields(s, {"server", "server_port", "ip", "port", "age_ms",
                          "sequence"}) ||
              !AnyIp(s["server"]) || !Number(s["server_port"], 1, 65535) ||
              !AnyIp(s["ip"]) || !Number(s["port"], 1, 65535) ||
              !Number(s["age_ms"], 0, 60000) ||
              !Number(s["sequence"], 0, UINT32_MAX))
            return false;
        const auto& candidates = j["candidates"];
        if (!candidates.is_array() || candidates.size() > 4) return false;
        if (candidates.empty() && !j.contains("tcp") &&
            !j.value("udp_blocked", false))
          return false;
        for (const auto& c : candidates)
          if (!V2CandidateGroup(c)) return false;
        return true;
      }
      if (!Fields(j, {"base", "samples", "budget", "remaining_ms", "mode"}) ||
          !Budget(j["budget"]) || !Number(j["remaining_ms"], 1, 30000) ||
          (mode != "pool-wide" && mode != "pool-wide-retry"))
        return false;
      const auto& base = j["base"];
      if (!Fields(base, {"ip", "port", "socket", "foundation", "component"}) ||
          !Ip(base["ip"]) || !Number(base["port"], 1, 65535) ||
          !Number(base["socket"], 1, std::numeric_limits<uint64_t>::max()) ||
          !String(base["foundation"], 1, 32) ||
          !Number(base["component"], 1, 1))
        return false;
      const auto& samples = j["samples"];
      if (!samples.is_array() || samples.size() > 3) return false;
      for (const auto& s : samples)
        if (!Fields(s, {"server", "server_port", "ip", "port", "age_ms",
                        "sequence"}) ||
            !Ip(s["server"]) || !Number(s["server_port"], 1, 65535) ||
            !Ip(s["ip"]) || !Number(s["port"], 1, 65535) ||
            !Number(s["age_ms"], 0, 15000) ||
            !Number(s["sequence"], 0, UINT32_MAX))
          return false;
      return true;
    }
    case Kind::Prepare: {
      if (j.is_object() && j.contains("strategy")) {
        static const std::set<std::string> kStrategies{
            "direct-ipv6",   "none-any",      "cone-linear",   "cone-random",
            "cone-cone",     "linear-linear", "linear-random", "random-random"};
        static const std::set<std::string> kRoles{
            "anchor", "pool", "dual-linear", "dual-random", "direct"};
        return FieldsWithOptional(
                   j,
                   {"strategy", "anchor", "anchor_endpoint", "peer_ip",
                    "offer_endpoint", "answer_endpoint", "offer_local",
                    "answer_local", "offer_role", "answer_role", "dual_pool",
                    "allow_new_remote", "offer_port_step", "answer_port_step",
                    "offer_port_jitter", "answer_port_jitter", "pool_size",
                    "target_port_count", "linear_port_count", "probe_pps",
                    "epoch_ms", "pool_rotate_ms", "port_reroll_ms",
                    "linear_fallback_ms", "stagger_ms", "swap_epochs",
                    "verify_timeout_ms", "probe_packet_budget",
                    "promoted_endpoint_limit", "addr_family", "reserve_ms",
                    "burst", "duration_ms", "offer_hello", "answer_hello"},
                   {"offer_extra_ips", "answer_extra_ips", "offer_filter",
                    "answer_filter"}) &&
               j["strategy"].is_string() &&
               kStrategies.count(j["strategy"].get<std::string>()) &&
               (j["anchor"] == "offer" || j["anchor"] == "answer" ||
                j["anchor"] == "dual") &&
               AnyEndpoint(j["anchor_endpoint"]) && AnyIp(j["peer_ip"]) &&
               AnyEndpoint(j["offer_endpoint"]) &&
               AnyEndpoint(j["answer_endpoint"]) &&
               AnyEndpoint(j["offer_local"]) &&
               AnyEndpoint(j["answer_local"]) &&
               j["offer_role"].is_string() &&
               kRoles.count(j["offer_role"].get<std::string>()) &&
               j["answer_role"].is_string() &&
               kRoles.count(j["answer_role"].get<std::string>()) &&
               BoolField(j["dual_pool"]) &&
               BoolField(j["allow_new_remote"]) &&
               SignedRange(j["offer_port_step"], -1024, 1024) &&
               SignedRange(j["answer_port_step"], -1024, 1024) &&
               SignedRange(j["offer_port_jitter"], 0, 64) &&
               SignedRange(j["answer_port_jitter"], 0, 64) &&
               Number(j["pool_size"], 1, 384) &&
               Number(j["target_port_count"], 1, 1024) &&
               Number(j["linear_port_count"], 0, 256) &&
               Number(j["probe_pps"], 1, 400) &&
               Number(j["epoch_ms"], 500, 60000) &&
               Number(j["pool_rotate_ms"], 1000, 60000) &&
               Number(j["port_reroll_ms"], 5000, 180000) &&
               Number(j["linear_fallback_ms"], 1000, 30000) &&
               Number(j["stagger_ms"], 0, 10000) &&
               Number(j["swap_epochs"], 1, 20) &&
               Number(j["verify_timeout_ms"], 1000, 180000) &&
               Number(j["probe_packet_budget"], 1, 65536) &&
               Number(j["promoted_endpoint_limit"], 1, 16) &&
               (j["addr_family"] == 4 || j["addr_family"] == 6) &&
               Number(j["reserve_ms"], 1000, 15000) &&
               Number(j["burst"], 1, 16) &&
               Number(j["duration_ms"], 1, 300000) &&
               HexDigest(j["offer_hello"]) && HexDigest(j["answer_hello"]) &&
               (!j.contains("offer_extra_ips") ||
                ExtraIpList(j["offer_extra_ips"])) &&
               (!j.contains("answer_extra_ips") ||
                ExtraIpList(j["answer_extra_ips"])) &&
               (!j.contains("offer_filter") || FilterName(j["offer_filter"])) &&
               (!j.contains("answer_filter") || FilterName(j["answer_filter"]));
      }
      return Fields(j, {"anchor", "anchor_endpoint", "peer_ip", "budget",
                        "duration_ms", "offer_hello", "answer_hello"},
                    "max_attempts") &&
             (!j.contains("max_attempts") || Number(j["max_attempts"], 1, 1)) &&
             (j["anchor"] == "offer" || j["anchor"] == "answer") &&
             Endpoint(j["anchor_endpoint"]) && Ip(j["peer_ip"]) &&
             Budget(j["budget"]) && Number(j["duration_ms"], 1, 15000) &&
             HexDigest(j["offer_hello"]) && HexDigest(j["answer_hello"]);
    }
    case Kind::Ready:
      return FieldsWithOptional(j, {"digest"}, {"budget", "prep_ms"}) &&
             HexDigest(j["digest"]) &&
             (!j.contains("budget") || Budget(j["budget"])) &&
             (!j.contains("prep_ms") || Number(j["prep_ms"], 0, 60000));
    case Kind::Start:
      return FieldsWithOptional(j, {"digest"}, {"sync_ms"}) &&
             HexDigest(j["digest"]) &&
             (!j.contains("sync_ms") || Number(j["sync_ms"], 0, 1000));
    case Kind::Started:
      return Fields(j, {"digest"}) && HexDigest(j["digest"]);
    case Kind::Cancel:
      return Fields(j, {"reason"}) && String(j["reason"], 1, 32) &&
             std::set<std::string>{
                 "timeout",          "state-change",      "ineligible",
                 "resources",        "conflict",          "disconnect",
                 "interface-change", "generation-change", "budget",
                 "firewall",         "route-degraded",    "superseded"}
                 .count(j["reason"].get<std::string>());
    default:
      return false;
  }
}
bool Known(Kind kind, Domain domain) {
  const auto n = static_cast<uint8_t>(kind);
  return domain == Domain::Probe
             ? (kind == Kind::Probe || kind == Kind::Ack ||
                kind == Kind::ObservedAddr)
             : (n >= 1 && n <= 5) || kind == Kind::Cancel;
}
}  // namespace

void Keys::Clear() { OPENSSL_cleanse(this, sizeof(*this)); }
bool IsMagic(const uint8_t* data, size_t size) {
  return data && size >= sizeof(magic) &&
         std::equal(std::begin(magic), std::end(magic), data);
}
bool IsZero(const Id& id) {
  return std::all_of(id.begin(), id.end(), [](uint8_t n) { return n == 0; });
}
bool ValidIpv4(const std::string& ip) {
  size_t pos = 0;
  for (int i = 0; i < 4; ++i) {
    size_t start = pos;
    unsigned n = 0;
    while (pos < ip.size() && ip[pos] >= '0' && ip[pos] <= '9') {
      n = n * 10 + unsigned(ip[pos++] - '0');
      if (n > 255 || pos - start > 3) return false;
    }
    if (pos == start || (pos - start > 1 && ip[start] == '0')) return false;
    if (i < 3 && (pos == ip.size() || ip[pos++] != '.')) return false;
  }
  return pos == ip.size();
}
bool ValidIp(const std::string& ip) {
  return ValidIpv4(ip) || DetectIpFamily(ip) == 6;
}
bool DeriveStandalonePunchKeys(const std::string& offer_ufrag,
                               const std::string& offer_pwd,
                               const std::string& answer_ufrag,
                               const std::string& answer_pwd, Keys& keys,
                               Id& generation) {
  keys.Clear();
  generation = {};
  const auto ctx = GenerationContext(offer_ufrag, answer_ufrag);
  if (ctx.empty() || offer_pwd.empty() || answer_pwd.empty() ||
      offer_pwd.size() > 256 || answer_pwd.size() > 256)
    return false;
  generation = GenerationId(ctx);
  Bytes ikm;
  for (const auto* s : {&offer_ufrag, &offer_pwd, &answer_ufrag, &answer_pwd}) {
    Put(ikm, s->size(), 2);
    ikm.insert(ikm.end(), s->begin(), s->end());
  }
  static constexpr char kSalt[] = "MiniRTC-Standalone-UDP-Punch-v2";
  Key salt_key{};
  SHA256(reinterpret_cast<const uint8_t*>(kSalt), sizeof(kSalt) - 1,
         salt_key.data());
  const Key prk = Tag(ikm.data(), ikm.size(), salt_key);
  OPENSSL_cleanse(ikm.data(), ikm.size());
  const auto expand = [&](const char* label, uint8_t counter) {
    Bytes info(label, label + std::char_traits<char>::length(label));
    info.insert(info.end(), ctx.begin(), ctx.end());
    info.push_back(counter);
    return Tag(info.data(), info.size(), prk);
  };
  keys.offer_control = expand("offer-ctrl:", 1);
  keys.answer_control = expand("answer-ctrl:", 2);
  keys.offer_probe = expand("offer-probe:", 3);
  keys.answer_probe = expand("answer-probe:", 4);
  return true;
}
std::string EncodeSignalingControlCandidate(const Bytes& control_packet) {
  if (control_packet.empty() || control_packet.size() > kControlMax) return {};
  static constexpr char kAlphabet[] =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
  std::string out = kPunchSignalingCandidatePrefix;
  out.reserve(out.size() + ((control_packet.size() + 2) / 3) * 4);
  size_t i = 0;
  while (i + 2 < control_packet.size()) {
    const uint32_t v = (uint32_t(control_packet[i]) << 16) |
                       (uint32_t(control_packet[i + 1]) << 8) |
                       uint32_t(control_packet[i + 2]);
    out.push_back(kAlphabet[(v >> 18) & 0x3f]);
    out.push_back(kAlphabet[(v >> 12) & 0x3f]);
    out.push_back(kAlphabet[(v >> 6) & 0x3f]);
    out.push_back(kAlphabet[v & 0x3f]);
    i += 3;
  }
  if (i < control_packet.size()) {
    const uint32_t v =
        (uint32_t(control_packet[i]) << 16) |
        (i + 1 < control_packet.size() ? uint32_t(control_packet[i + 1]) << 8
                                       : 0);
    out.push_back(kAlphabet[(v >> 18) & 0x3f]);
    out.push_back(kAlphabet[(v >> 12) & 0x3f]);
    if (i + 1 < control_packet.size())
      out.push_back(kAlphabet[(v >> 6) & 0x3f]);
  }
  return out;
}
std::optional<Bytes> DecodeSignalingControlCandidate(const std::string& wire) {
  std::string trimmed = TrimIceWhitespace(wire);
  if (trimmed.rfind(kPunchSignalingCandidatePrefix, 0) == 0)
    trimmed.erase(0, std::char_traits<char>::length(kPunchSignalingCandidatePrefix));
  else if (trimmed.rfind("x-minirtc-punch-ctrl:", 0) == 0)
    trimmed.erase(0, 21);
  else
    return std::nullopt;
  if (trimmed.empty() || trimmed.size() > (kControlMax * 4) / 3 + 4)
    return std::nullopt;
  auto val = [](char c) -> int {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return 26 + (c - 'a');
    if (c >= '0' && c <= '9') return 52 + (c - '0');
    if (c == '-' || c == '+') return 62;
    if (c == '_' || c == '/') return 63;
    return -1;
  };
  while (!trimmed.empty() && trimmed.back() == '=') trimmed.pop_back();
  if (trimmed.size() % 4 == 1) return std::nullopt;
  Bytes out;
  out.reserve((trimmed.size() * 3) / 4);
  size_t i = 0;
  while (i + 4 <= trimmed.size()) {
    int a = val(trimmed[i]), b = val(trimmed[i + 1]), c = val(trimmed[i + 2]),
        d = val(trimmed[i + 3]);
    if (a < 0 || b < 0 || c < 0 || d < 0) return std::nullopt;
    const uint32_t v = (uint32_t(a) << 18) | (uint32_t(b) << 12) |
                       (uint32_t(c) << 6) | uint32_t(d);
    out.push_back(static_cast<uint8_t>((v >> 16) & 0xff));
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xff));
    out.push_back(static_cast<uint8_t>(v & 0xff));
    i += 4;
  }
  const size_t rem = trimmed.size() - i;
  if (rem == 2) {
    int a = val(trimmed[i]), b = val(trimmed[i + 1]);
    if (a < 0 || b < 0) return std::nullopt;
    out.push_back(static_cast<uint8_t>((a << 2) | (b >> 4)));
  } else if (rem == 3) {
    int a = val(trimmed[i]), b = val(trimmed[i + 1]), c = val(trimmed[i + 2]);
    if (a < 0 || b < 0 || c < 0) return std::nullopt;
    out.push_back(static_cast<uint8_t>((a << 2) | (b >> 4)));
    out.push_back(static_cast<uint8_t>(((b & 0x0f) << 4) | (c >> 2)));
  }
  if (out.empty() || out.size() > kControlMax) return std::nullopt;
  return out;
}
Bytes GenerationContext(const std::string& offer, const std::string& answer) {
  Bytes out;
  for (const auto* u : {&offer, &answer}) {
    if (u->empty() || u->size() > 256 ||
        u->find_first_of(" \t\r\n") != std::string::npos ||
        u->find('\0') != std::string::npos)
      return {};
    Put(out, u->size(), 2);
    out.insert(out.end(), u->begin(), u->end());
  }
  return out;
}
Id GenerationId(const Bytes& context) {
  Id id{};
  if (!context.empty()) {
    const auto hash = Sha(context);
    std::copy_n(hash.begin(), id.size(), id.begin());
  }
  return id;
}
std::string Digest(const Bytes& bytes) {
  const auto hash = Sha(bytes);
  std::string s;
  for (auto c : hash) {
    s += "0123456789abcdef"[c >> 4];
    s += "0123456789abcdef"[c & 15];
  }
  return s;
}
std::optional<Json> ParseControl(Kind kind, const Bytes& payload) {
  if (!Known(kind, Domain::Control) ||
      payload.size() > kControlMax - kHeaderSize - kTagSize)
    return {};
  bool valid = true;
  std::vector<std::set<std::string>> keys;
  auto callback = [&](int depth, Json::parse_event_t event, Json& value) {
    if (depth > 8) valid = false;
    if (event == Json::parse_event_t::object_start) keys.emplace_back();
    if (event == Json::parse_event_t::key &&
        (!keys.size() || !keys.back().insert(value.get<std::string>()).second))
      valid = false;
    if (event == Json::parse_event_t::object_end && keys.size())
      keys.pop_back();
    return true;
  };
  try {
    auto j = Json::parse(payload.begin(), payload.end(), callback, true, false);
    if (valid && Schema(kind, j)) return j;
  } catch (const Json::exception&) {
  }
  return {};
}
Bytes ControlPayload(Kind kind, const Json& j) {
  if (!Schema(kind, j)) return {};
  try {
    const auto s = j.dump();
    if (s.size() <= kControlMax - kHeaderSize - kTagSize)
      return {s.begin(), s.end()};
  } catch (const Json::exception&) {
  }
  return {};
}
Bytes ProbePayload(const Probe& p) {
  if (!p.socket) return {};
  Bytes out;
  Put(out, p.socket, 8);
  out.insert(out.end(), p.nonce.begin(), p.nonce.end());
  return out;
}
std::optional<Probe> ParseProbe(const Bytes& p) {
  if (p.size() != 20) return {};
  Probe result;
  result.socket = Get(p.data(), 8);
  std::copy_n(p.begin() + 8, 12, result.nonce.begin());
  return result.socket ? std::optional<Probe>(result) : std::nullopt;
}
Bytes ObservedAddrPayload(const ObservedAddr& obs) {
  if (!obs.socket || obs.ip.empty() || obs.port == 0) return {};
  uint8_t raw[16] = {};
  uint8_t family = 0;
  size_t ip_len = 0;
  if (ValidIpv4(obs.ip) && inet_pton(AF_INET, obs.ip.c_str(), raw) == 1) {
    family = 4;
    ip_len = 4;
  } else if (DetectIpFamily(obs.ip) == 6 &&
             inet_pton(AF_INET6, obs.ip.c_str(), raw) == 1) {
    family = 6;
    ip_len = 16;
  } else {
    return {};
  }
  Bytes out;
  out.reserve(8 + 1 + ip_len + 2);
  Put(out, obs.socket, 8);
  out.push_back(family);
  out.insert(out.end(), raw, raw + ip_len);
  Put(out, obs.port, 2);
  return out;
}
std::optional<ObservedAddr> ParseObservedAddr(const Bytes& p) {
  if (p.size() != 15 && p.size() != 27) return {};
  const uint64_t sock = Get(p.data(), 8);
  const uint8_t family = p[8];
  if (!sock || (family != 4 && family != 6)) return {};
  const size_t ip_len = (family == 4) ? 4u : 16u;
  if (p.size() != 8 + 1 + ip_len + 2) return {};
  char buf[INET6_ADDRSTRLEN] = {};
  if (!inet_ntop(family == 4 ? AF_INET : AF_INET6, p.data() + 9, buf,
                 sizeof(buf))) {
    return {};
  }
  const uint16_t port = static_cast<uint16_t>(Get(p.data() + 9 + ip_len, 2));
  if (port == 0) return {};
  return ObservedAddr{sock, std::string(buf), port};
}
Bytes ObservedAddrAckPayload(const ObservedAddr& obs) {
  if (!obs.socket || obs.ip.empty() || obs.port == 0 || !ValidIpv4(obs.ip))
    return {};
  uint8_t ip4[4] = {};
  if (inet_pton(AF_INET, obs.ip.c_str(), ip4) != 1) return {};
  const uint16_t hi = static_cast<uint16_t>((static_cast<uint16_t>(ip4[0]) << 8) | ip4[1]);
  const uint16_t lo = static_cast<uint16_t>((static_cast<uint16_t>(ip4[2]) << 8) | ip4[3]);
  const uint16_t tag = static_cast<uint16_t>(0xA55Au ^ hi ^ lo ^ obs.port);
  Bytes out;
  out.reserve(20);
  Put(out, obs.socket, 8);
  out.push_back('O');
  out.push_back('B');
  out.push_back('S');
  out.push_back('4');
  out.insert(out.end(), ip4, ip4 + 4);
  Put(out, obs.port, 2);
  Put(out, tag, 2);
  return out;
}
std::optional<ObservedAddr> ParseObservedAddrAck(const Bytes& p) {
  if (p.size() != 20) return {};
  if (p[8] != 'O' || p[9] != 'B' || p[10] != 'S' || p[11] != '4') return {};
  const uint64_t sock = Get(p.data(), 8);
  const uint16_t port = static_cast<uint16_t>(Get(p.data() + 16, 2));
  const uint16_t tag = static_cast<uint16_t>(Get(p.data() + 18, 2));
  if (!sock || port == 0) return {};
  const uint16_t hi = static_cast<uint16_t>((static_cast<uint16_t>(p[12]) << 8) | p[13]);
  const uint16_t lo = static_cast<uint16_t>((static_cast<uint16_t>(p[14]) << 8) | p[15]);
  const uint16_t expected_tag = static_cast<uint16_t>(0xA55Au ^ hi ^ lo ^ port);
  if (tag != expected_tag) return {};
  char buf[INET_ADDRSTRLEN] = {};
  if (!inet_ntop(AF_INET, p.data() + 12, buf, sizeof(buf))) return {};
  return ObservedAddr{sock, std::string(buf), port};
}
Bytes Encode(const Packet& p, const Key& key) {
  const auto domain =
      (p.kind == Kind::Probe || p.kind == Kind::Ack ||
       p.kind == Kind::ObservedAddr)
          ? Domain::Probe
          : Domain::Control;
  const bool payload_ok =
      (domain == Domain::Control)
          ? ParseControl(p.kind, p.payload).has_value()
          : (p.kind == Kind::ObservedAddr
                 ? ParseObservedAddr(p.payload).has_value()
                 : ParseProbe(p.payload).has_value());
  if (!p.sequence || IsZero(p.generation) ||
      (p.kind == Kind::Hello ? !IsZero(p.round) : IsZero(p.round)) ||
      !payload_ok)
    return {};
  Bytes out(std::begin(magic), std::end(magic));
  out.push_back(1);
  out.push_back(static_cast<uint8_t>(p.kind));
  Put(out, p.payload.size(), 2);
  out.insert(out.end(), p.generation.begin(), p.generation.end());
  out.insert(out.end(), p.round.begin(), p.round.end());
  Put(out, p.sequence, 4);
  out.insert(out.end(), p.payload.begin(), p.payload.end());
  const auto tag = Tag(out.data(), out.size(), key);
  out.insert(out.end(), tag.begin(), tag.begin() + kTagSize);
  return out;
}
std::optional<Packet> Decode(const uint8_t* data, size_t size, const Key& key,
                             Domain domain, const Id& generation) {
  if (!IsMagic(data, size) || size < kHeaderSize + kTagSize ||
      size > kControlMax || data[4] != 1)
    return {};
  const auto kind = static_cast<Kind>(data[5]);
  if (!Known(kind, domain) ||
      size != kHeaderSize + Get(data + 6, 2) + kTagSize ||
      IsZero(generation) ||
      !std::equal(generation.begin(), generation.end(), data + 8))
    return {};
  if (domain == Domain::Probe) {
    if (kind == Kind::ObservedAddr) {
      if (size != kHeaderSize + 15 + kTagSize &&
          size != kHeaderSize + 27 + kTagSize)
        return {};
    } else if (size != kProbeSize) {
      return {};
    }
  }
  const auto tag = Tag(data, size - kTagSize, key);
  if (CRYPTO_memcmp(tag.data(), data + size - kTagSize, kTagSize)) return {};
  Packet p{kind, {}, {}, 0, {}};
  p.generation = generation;
  std::copy_n(data + 24, 16, p.round.begin());
  p.sequence = static_cast<uint32_t>(Get(data + 40, 4));
  if (!p.sequence ||
      (p.kind == Kind::Hello ? !IsZero(p.round) : IsZero(p.round)))
    return {};
  p.payload.assign(data + kHeaderSize, data + size - kTagSize);
  const bool payload_ok =
      (domain == Domain::Control)
          ? ParseControl(p.kind, p.payload).has_value()
          : (p.kind == Kind::ObservedAddr
                 ? ParseObservedAddr(p.payload).has_value()
                 : ParseProbe(p.payload).has_value());
  if (!payload_ok) return {};
  return p;
}
ReplayWindow::Result ReplayWindow::Accept(uint32_t sequence,
                                          const Bytes& bytes) {
  if (!sequence || (sequence <= high_ && high_ - sequence >= kWindowSize))
    return Result::TooOld;
  if (digests_.size() != kWindowSize) digests_.resize(kWindowSize);
  if (sequence > high_) {
    const uint32_t shift = sequence - high_;
    if (shift >= kWindowSize)
      seen_.reset();
    else
      seen_ <<= shift;
    high_ = sequence;
  }
  const auto offset = high_ - sequence;
  const auto hash = Sha(bytes);
  if (seen_[offset])
    return CRYPTO_memcmp(hash.data(), digests_[sequence % kWindowSize].data(),
                         hash.size()) == 0
               ? Result::Duplicate
               : Result::Conflict;
  seen_.set(offset);
  digests_[sequence % kWindowSize] = hash;
  return Result::Fresh;
}
}  // namespace minirtc::punch
