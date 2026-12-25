/*
 * @Author: DI JUNKUN
 * @Date: 2026-09-07
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _ICE_UTILS_H_
#define _ICE_UTILS_H_

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

namespace minirtc {

inline constexpr char kRelayRetryAttribute[] = "a=x-minirtc-relay-retry:1";
inline constexpr char kRelayUpgradeAttribute[] = "a=x-minirtc-relay-upgrade:1";
inline constexpr char kP2pEnhancementAttribute[] =
    "a=x-minirtc-p2p-enhancement:1";
// Advertise rfc5764 support; legacy or an absent attribute uses the old layout.
inline constexpr char kSrtpKeyLayoutAttribute[] =
    "a=x-minirtc-srtp-key-layout:rfc5764";
// Older peers advertise SRTP for video only. Audio/data (including KCP ACKs)
// require this separate capability in both the offer and the answer.
inline constexpr char kAudioDataSrtpAttribute[] =
    "a=x-minirtc-audio-data-srtp:1";
// Enables mandatory AES-128-GCM SRTCP protection for all RTCP feedback and
// reports (SR, RR, XR, CCFB, NACK, FIR). Negotiated between upgraded peers
// while remaining wire-compatible with unupgraded clients after DTLS-SRTP
// activation.
inline constexpr char kSrtcpAttribute[] = "a=x-minirtc-srtcp:1";
// Enables HMAC-SHA256 authentication for in-band PMTU and NAT keepalive
// probes/acks. Unupgraded peers without this attribute stay on the safe default
// MTU (1132 B) with unauthenticated PMTU packets dropped (fail-closed).
inline constexpr char kPmtuAuthAttribute[] = "a=x-minirtc-pmtu-auth:1";
inline constexpr char kUdpPunchAttribute[] = "a=x-minirtc-udp-punch:1";
// Enables the authenticated pool-wide-retry mode: at most two attempts on
// the same sockets, sharing the original ICE deadline and replay state.
inline constexpr char kUdpPunchRetryAttribute[] =
    "a=x-minirtc-udp-punch-retry:1";
// Allows one offer-anchored attempt when both peers observe stable mappings.
inline constexpr char kUdpPunchStablePairAttribute[] =
    "a=x-minirtc-udp-punch-stable-pair:1";
// Enables Enhanced v2 UDP punching: all 9 NAT pairs (including symmetric-to-symmetric),
// linear-to-random fallback, periodic socket rotation, multi-epoch recovery, IPv6 punching.
inline constexpr char kUdpPunchV2Attribute[] = "a=x-minirtc-udp-punch-v2:1";
// Allows standalone UDP punching coordinated over signaling without an active TURN relay.
inline constexpr char kUdpPunchStandaloneAttribute[] =
    "a=x-minirtc-udp-punch-standalone:1";
// Prefix for signaling-carried authenticated punch control messages over new_candidate.
inline constexpr char kPunchSignalingCandidatePrefix[] =
    "a=x-minirtc-punch-ctrl:";
// Short, synchronized ICE checks on original direct pairs only.
inline constexpr char kLateCheckAttribute[] = "a=x-minirtc-late-check:1";
// A separate fingerprint advertises DTLS authentication without requesting
// SRTP from peers that use the standard fingerprint as their media switch.
inline constexpr char kUdpPunchFingerprintAttribute[] =
    "a=x-minirtc-udp-punch-fingerprint:";

// The entire SDP is the authority. Duplicates and unknown versions disable
// this extension, including a conflicting declaration in a discarded section.
inline bool SupportsUniqueIceAttribute(const std::string& sdp,
                                       const std::string& prefix,
                                       const std::string& expected) {
  std::istringstream lines(sdp);
  std::string line;
  unsigned count = 0;
  bool supported = false;
  while (std::getline(lines, line)) {
    if (!line.empty() && line.back() == '\r') line.pop_back();
    if (line.rfind(prefix, 0) == 0) {
      ++count;
      supported = line == expected;
    }
  }
  return count == 1 && supported;
}

inline bool SupportsRelayRetry(const std::string& sdp) {
  return SupportsUniqueIceAttribute(
      sdp, "a=x-minirtc-relay-retry:", kRelayRetryAttribute);
}

inline bool SupportsUdpPunch(const std::string& sdp) {
  return SupportsUniqueIceAttribute(
      sdp, "a=x-minirtc-udp-punch:", kUdpPunchAttribute);
}

// Absence selects the legacy wire format. Malformed, duplicate, or unknown
// declarations reject negotiation instead of silently selecting plaintext.
inline std::optional<bool> ParseAudioDataSrtpCapability(const std::string& sdp) {
  std::istringstream lines(sdp);
  std::string line;
  bool found = false;
  while (std::getline(lines, line)) {
    if (!line.empty() && line.back() == '\r') line.pop_back();
    if (line == "a=x-minirtc-audio-data-srtp" ||
        line.rfind("a=x-minirtc-audio-data-srtp:", 0) == 0) {
      if (found || line != kAudioDataSrtpAttribute) return std::nullopt;
      found = true;
    }
  }
  return found;
}

// Absence selects legacy post-DTLS RTCP interoperability. Malformed, duplicate,
// or unknown declarations reject negotiation instead of silently downgrading.
inline std::optional<bool> ParseSrtcpCapability(const std::string& sdp) {
  std::istringstream lines(sdp);
  std::string line;
  bool found = false;
  while (std::getline(lines, line)) {
    if (!line.empty() && line.back() == '\r') line.pop_back();
    if (line == "a=x-minirtc-srtcp" ||
        line.rfind("a=x-minirtc-srtcp:", 0) == 0) {
      if (found || line != kSrtcpAttribute) return std::nullopt;
      found = true;
    }
  }
  return found;
}

inline bool SupportsPmtuAuth(const std::string& sdp) {
  return SupportsUniqueIceAttribute(
      sdp, "a=x-minirtc-pmtu-auth:", kPmtuAuthAttribute);
}

struct SrtpNegotiationOutcome {
  bool accepted = false;
  bool enable_srtp = false;
  bool audio_data_srtp = false;
  bool srtcp = false;
  bool direct_crypto_error = false;
};

inline bool AllowLegacyPlaintextAudioDataFromEnv() {
#ifdef _WIN32
  char* raw = nullptr;
  size_t len = 0;
  if (_dupenv_s(&raw, &len, "MINIRTC_ALLOW_LEGACY_PLAINTEXT_AUDIO_DATA") != 0 ||
      raw == nullptr) {
    return false;
  }
  const bool allowed = (std::string(raw) == "1");
  std::free(raw);
  return allowed;
#else
  const char* value =
      std::getenv("MINIRTC_ALLOW_LEGACY_PLAINTEXT_AUDIO_DATA");
  return value != nullptr && std::string(value) == "1";
#endif
}

inline SrtpNegotiationOutcome EvaluateSrtpNegotiation(
    bool local_enable_srtp, bool remote_has_fingerprint,
    const std::string& remote_sdp, bool direct_mode,
    bool allow_legacy_plaintext_audio_data =
        AllowLegacyPlaintextAudioDataFromEnv()) {
  SrtpNegotiationOutcome out;
  const auto capability = ParseAudioDataSrtpCapability(remote_sdp);
  const auto srtcp_capability = ParseSrtcpCapability(remote_sdp);
  if (!capability.has_value() || !srtcp_capability.has_value()) {
    return out;
  }
  // Never silently downgrade an SRTP-enabled session to plaintext RTP when the
  // remote SDP omits a DTLS media fingerprint (applies in both cloud and direct
  // modes).
  if (local_enable_srtp && !remote_has_fingerprint) {
    out.direct_crypto_error = direct_mode;
    return out;
  }
  const bool enable_srtp = local_enable_srtp && remote_has_fingerprint;
  const bool audio_data_srtp = enable_srtp && *capability;
  const bool srtcp = enable_srtp && *srtcp_capability;
  if (enable_srtp && !audio_data_srtp) {
    if (direct_mode) {
      out.direct_crypto_error = true;
      return out;
    }
    if (!allow_legacy_plaintext_audio_data) {
      return out;
    }
  }
  out.accepted = true;
  out.enable_srtp = enable_srtp;
  out.audio_data_srtp = audio_data_srtp;
  out.srtcp = srtcp;
  return out;
}
inline bool SupportsUdpPunchRetry(const std::string& sdp) {
  return SupportsUdpPunch(sdp) &&
         SupportsUniqueIceAttribute(
             sdp, "a=x-minirtc-udp-punch-retry:", kUdpPunchRetryAttribute);
}

inline bool SupportsUdpPunchStablePair(const std::string& sdp) {
  return SupportsUdpPunchRetry(sdp) &&
         SupportsUniqueIceAttribute(sdp, "a=x-minirtc-udp-punch-stable-pair:",
                                    kUdpPunchStablePairAttribute);
}

inline bool SupportsUdpPunchV2(const std::string& sdp) {
  return SupportsUdpPunch(sdp) &&
         SupportsUniqueIceAttribute(sdp, "a=x-minirtc-udp-punch-v2:",
                                    kUdpPunchV2Attribute);
}

inline bool SupportsUdpPunchStandalone(const std::string& sdp) {
  return SupportsUdpPunchV2(sdp) &&
         SupportsUniqueIceAttribute(sdp, "a=x-minirtc-udp-punch-standalone:",
                                    kUdpPunchStandaloneAttribute);
}

inline std::string TrimIceWhitespace(const std::string& value) {
  const auto start = value.find_first_not_of(" \t\r\n");
  if (start == std::string::npos) return {};
  const auto end = value.find_last_not_of(" \t\r\n");
  return value.substr(start, end - start + 1);
}

inline bool IsPunchSignalingCandidate(const std::string& candidate_sdp) {
  const std::string trimmed = TrimIceWhitespace(candidate_sdp);
  return trimmed.rfind(kPunchSignalingCandidatePrefix, 0) == 0 ||
         trimmed.rfind("x-minirtc-punch-ctrl:", 0) == 0;
}

inline bool SupportsLateCheck(const std::string& sdp) {
  return SupportsUdpPunch(sdp) &&
         SupportsUniqueIceAttribute(sdp, "a=x-minirtc-late-check:",
                                    kLateCheckAttribute);
}

inline std::string PreserveUdpPunchCapability(const std::string& full,
                                              const std::string& extracted) {
  if (full.find("a=x-minirtc-relay-retry:") == std::string::npos &&
      extracted.find("a=x-minirtc-relay-retry:") == std::string::npos &&
      full.find("a=x-minirtc-udp-punch:") == std::string::npos &&
      extracted.find("a=x-minirtc-udp-punch:") == std::string::npos &&
      full.find("a=x-minirtc-udp-punch-retry:") == std::string::npos &&
      extracted.find("a=x-minirtc-udp-punch-retry:") == std::string::npos &&
      full.find("a=x-minirtc-udp-punch-stable-pair:") == std::string::npos &&
      extracted.find("a=x-minirtc-udp-punch-stable-pair:") == std::string::npos &&
      full.find("a=x-minirtc-udp-punch-v2:") == std::string::npos &&
      extracted.find("a=x-minirtc-udp-punch-v2:") == std::string::npos &&
      full.find("a=x-minirtc-udp-punch-standalone:") == std::string::npos &&
      extracted.find("a=x-minirtc-udp-punch-standalone:") == std::string::npos &&
      full.find("a=x-minirtc-late-check:") == std::string::npos &&
      extracted.find("a=x-minirtc-late-check:") == std::string::npos)
    return extracted;
  std::istringstream lines(extracted);
  std::string line, result;
  while (std::getline(lines, line)) {
    if (!line.empty() && line.back() == '\r') line.pop_back();
    if (line.rfind("a=x-minirtc-relay-retry:", 0) != 0 &&
        line.rfind("a=x-minirtc-udp-punch:", 0) != 0 &&
        line.rfind("a=x-minirtc-udp-punch-retry:", 0) != 0 &&
        line.rfind("a=x-minirtc-udp-punch-stable-pair:", 0) != 0 &&
        line.rfind("a=x-minirtc-udp-punch-v2:", 0) != 0 &&
        line.rfind("a=x-minirtc-udp-punch-standalone:", 0) != 0 &&
        line.rfind("a=x-minirtc-late-check:", 0) != 0)
      result += line + "\n";
  }
  if (SupportsRelayRetry(full))
    result += std::string(kRelayRetryAttribute) + "\n";
  if (SupportsUdpPunch(full)) result += std::string(kUdpPunchAttribute) + "\n";
  if (SupportsUdpPunchRetry(full))
    result += std::string(kUdpPunchRetryAttribute) + "\n";
  if (SupportsUdpPunchStablePair(full))
    result += std::string(kUdpPunchStablePairAttribute) + "\n";
  if (SupportsUdpPunchV2(full))
    result += std::string(kUdpPunchV2Attribute) + "\n";
  if (SupportsUdpPunchStandalone(full))
    result += std::string(kUdpPunchStandaloneAttribute) + "\n";
  if (SupportsLateCheck(full)) result += std::string(kLateCheckAttribute) + "\n";
  return result;
}

inline bool HasIceAttribute(const std::string& sdp,
                            const std::string& attribute) {
  std::istringstream lines(sdp);
  std::string line;
  while (std::getline(lines, line)) {
    if (!line.empty() && line.back() == '\r') line.pop_back();
    if (line == attribute) return true;
  }
  return false;
}

inline bool SupportsRelayUpgrade(const std::string& sdp) {
  return HasIceAttribute(sdp, kRelayUpgradeAttribute);
}

inline bool SupportsP2pEnhancement(const std::string& sdp) {
  return HasIceAttribute(sdp, kP2pEnhancementAttribute);
}

inline std::string GetIceUsername(const std::string& sdp) {
  const std::string prefix = "a=ice-ufrag:";
  std::istringstream lines(sdp);
  std::string line;
  while (std::getline(lines, line)) {
    if (line.compare(0, prefix.size(), prefix) == 0) {
      return TrimIceWhitespace(line.substr(prefix.size()));
    }
  }
  return {};
}

inline std::string GetIcePassword(const std::string& sdp) {
  const std::string prefix = "a=ice-pwd:";
  std::istringstream lines(sdp);
  std::string line;
  while (std::getline(lines, line)) {
    if (line.compare(0, prefix.size(), prefix) == 0) {
      return TrimIceWhitespace(line.substr(prefix.size()));
    }
  }
  return {};
}

struct IceFingerprintSdp {
  std::string sdp, fingerprint, punch_fingerprint;
};
inline std::optional<IceFingerprintSdp> SplitIceFingerprint(
    const std::string& sdp) {
  IceFingerprintSdp result;
  std::istringstream lines(sdp);
  std::string line;
  while (std::getline(lines, line)) {
    if (!line.empty() && line.back() == '\r') line.pop_back();
    const bool punch = line.rfind(kUdpPunchFingerprintAttribute, 0) == 0;
    if (!punch && line.rfind("a=fingerprint:", 0) != 0) {
      result.sdp += line + "\n";
      continue;
    }
    const std::string prefix =
        std::string(punch ? kUdpPunchFingerprintAttribute : "a=fingerprint:") +
        "sha-256 ";
    if (line.rfind(prefix, 0) != 0) return {};
    std::string value = line.substr(prefix.size());
    if (value.size() != 95) return {};
    for (size_t i = 0; i < value.size(); ++i) {
      if (i % 3 == 2) {
        if (value[i] != ':') return {};
      } else {
        const auto c = static_cast<unsigned char>(value[i]);
        if (!std::isxdigit(c)) return {};
        value[i] = static_cast<char>(std::toupper(c));
      }
    }
    auto& fingerprint = punch ? result.punch_fingerprint : result.fingerprint;
    if (!fingerprint.empty() && fingerprint != value) return {};
    fingerprint = std::move(value);
  }
  if (!result.fingerprint.empty() && !result.punch_fingerprint.empty() &&
      result.fingerprint != result.punch_fingerprint)
    return {};
  return result;
}

struct StunEndpoint {
  std::string host;
  uint16_t port = 0;
  std::string ToString() const {
    return (host.find(':') == std::string::npos ? host : "[" + host + "]") +
           ":" + std::to_string(port);
  }
};

struct IceCandidateSignal {
  std::string sdp;
  std::string ufrag;
  bool complete() const { return sdp.empty(); }
};

// Accept one candidate or one completion marker, never arbitrary SDP or a
// substring that merely happens to contain "end-of-candidates".
inline std::optional<IceCandidateSignal> ParseIceCandidateSignal(
    const std::string& candidate_sdp, const std::string& ufrag = {}) {
  if (candidate_sdp.size() > 4096 || ufrag.size() > 256 ||
      candidate_sdp.find('\0') != std::string::npos ||
      ufrag.find('\0') != std::string::npos ||
      ufrag.find_first_of(" \t\r\n") != std::string::npos)
    return std::nullopt;
  std::string sdp = TrimIceWhitespace(candidate_sdp);
  if (sdp.empty() || sdp == "a=end-of-candidates" || sdp == "end-of-candidates")
    return IceCandidateSignal{{}, ufrag};
  if (sdp.find_first_of("\r\n") != std::string::npos) return std::nullopt;
  if (sdp.compare(0, 2, "a=") == 0) sdp.erase(0, 2);
  if (sdp.compare(0, 10, "candidate:") != 0) return std::nullopt;

  IceCandidateSignal signal{"a=" + sdp, ufrag};
  std::istringstream fields(sdp);
  std::string token;
  // candidate foundation, component, transport, priority, address, port,
  // "typ", and candidate type precede all optional extension pairs.
  for (int i = 0; i < 8; ++i) {
    if (!(fields >> token)) return std::nullopt;
  }
  std::string value;
  while (fields >> token) {
    if (!(fields >> value)) return std::nullopt;
    if (token == "ufrag") {
      if (value.size() > 256 ||
          (!signal.ufrag.empty() && signal.ufrag != value))
        return std::nullopt;
      signal.ufrag = value;
    }
  }
  return signal;
}

// Validate and normalize an authenticated punch control message carried over
// the candidate signaling channel (a=x-minirtc-punch-ctrl:<base64url>).
inline std::optional<IceCandidateSignal> ParsePunchSignalingCandidate(
    const std::string& candidate_sdp, const std::string& ufrag = {}) {
  if (candidate_sdp.size() > 4096 || ufrag.size() > 256 ||
      candidate_sdp.find('\0') != std::string::npos ||
      ufrag.find('\0') != std::string::npos ||
      ufrag.find_first_of(" \t\r\n") != std::string::npos)
    return std::nullopt;
  std::string sdp = TrimIceWhitespace(candidate_sdp);
  if (sdp.find_first_of("\r\n") != std::string::npos) return std::nullopt;
  std::string payload;
  if (sdp.rfind(kPunchSignalingCandidatePrefix, 0) == 0) {
    payload = sdp.substr(
        std::char_traits<char>::length(kPunchSignalingCandidatePrefix));
  } else if (sdp.rfind("x-minirtc-punch-ctrl:", 0) == 0) {
    payload = sdp.substr(21);
  } else {
    return std::nullopt;
  }
  if (payload.empty() || payload.size() > 2048) return std::nullopt;
  for (char c : payload) {
    const bool valid = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                       (c >= '0' && c <= '9') || c == '-' || c == '_' ||
                       c == '+' || c == '/' || c == '=';
    if (!valid) return std::nullopt;
  }
  return IceCandidateSignal{
      std::string(kPunchSignalingCandidatePrefix) + payload, ufrag};
}

}  // namespace minirtc

#endif
