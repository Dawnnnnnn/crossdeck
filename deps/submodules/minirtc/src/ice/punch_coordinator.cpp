#include "punch_coordinator.h"

#include <openssl/crypto.h>

#include <utility>

namespace minirtc {
using namespace punch;

namespace {
constexpr int64_t kStablePairGraceMs = 1250;
// Cap silent stalls in State::Hello under congested TURN so IceAgent can switch
// to signaling control fallback instead of hanging for 60-180s.
constexpr int64_t kHelloNegotiationTimeoutMs = 10000;
constexpr int64_t kHelloPostPeerWaitMs = 7000;
constexpr int64_t kHelloSlowRetryIntervalMs = 2000;
}

PunchNegotiation::PunchNegotiation(bool offer, Id generation, const Keys& keys,
                                   Hooks hooks, uint32_t initial_sequence,
                                   uint32_t min_remote_hello_seq)
    : offer_(offer),
      generation_(generation),
      tx_(offer ? keys.offer_control : keys.answer_control),
      rx_(offer ? keys.answer_control : keys.offer_control),
      hooks_(std::move(hooks)),
      next_sequence_(initial_sequence == 0 ? 1u : initial_sequence),
      min_remote_hello_seq_(min_remote_hello_seq) {}
PunchNegotiation::~PunchNegotiation() {
  OPENSSL_cleanse(tx_.data(), tx_.size());
  OPENSSL_cleanse(rx_.data(), rx_.size());
}
void PunchNegotiation::SetState(State next) {
  static constexpr const char* names[] = {
      "idle", "hello", "stable-grace", "allocating", "await-ready",
      "await-start", "probing", "stopped"};
  state_ = next;
  if (hooks_.stage_changed)
    hooks_.stage_changed(names[static_cast<size_t>(next)]);
}
bool PunchNegotiation::Emit(const Bytes& bytes) {
  if (bytes.empty() || state_ == State::Stopped) return false;
  if (attempts_ >= limit_) {
    Stop("budget", false);
    return false;
  }
  ++attempts_;  // Count failed sends too; network success is not a budget
                // refund.
  if (hooks_.send) hooks_.send(bytes);
  return true;
}
Bytes PunchNegotiation::Make(Kind kind, const Json& value) {
  if (!next_sequence_ || state_ == State::Stopped) return {};
  return Encode({kind, generation_, kind == Kind::Hello ? Id{} : round_,
                 next_sequence_++, ControlPayload(kind, value)},
                tx_);
}
void PunchNegotiation::Pending(Kind kind, const Bytes& bytes, int64_t now) {
  pending_ = bytes;
  pending_kind_ = kind;
  retries_ = 0;
  retry_at_ = now + 150;
  Emit(bytes);
}
bool PunchNegotiation::Begin(const Json& hello, int64_t now, int64_t deadline) {
  const int64_t max_window = IsV2Hello(hello) ? 300000 : 30000;
  if (state_ != State::Idle || deadline <= now || deadline - now > max_window ||
      !hooks_.plan || !hooks_.prepare || !hooks_.random_round ||
      ControlPayload(Kind::Hello, hello).empty())
    return false;
  SetState(State::Hello);
  deadline_ = deadline;
  stable_prepare_after_ms_ = now + kStablePairGraceMs;
  hello_timeout_at_ms_ = std::min(deadline, now + kHelloNegotiationTimeoutMs);
  remote_hello_rx_ms_ = -1;
  local_hello_ = hello;
  limit_ = IsV2Hello(hello)
               ? hello["v2_budget"]["ctrl"].get<uint32_t>()
               : hello["budget"]["control_packet_budget"].get<uint32_t>();
  hello_ = Make(Kind::Hello, hello);
  hello_sent_ms_ = now;
  Pending(Kind::Hello, hello_, now);
  return state_ != State::Stopped;
}
void PunchNegotiation::Stop(const std::string& reason, bool notify) {
  if (state_ == State::Stopped) return;
  // Wire Cancel payload strictly enforces protocol-known reasons; map local
  // diagnostic reasons (e.g. "negotiation-timeout") to "timeout" on wire for
  // full backwards compatibility with legacy peers.
  const std::string wire_reason =
      (reason == "negotiation-timeout") ? "timeout" : reason;
  if (notify && !IsZero(round_) && attempts_ < limit_)
    Emit(Make(Kind::Cancel, {{"reason", wire_reason}}));
  SetState(State::Stopped);
  pending_.clear();
  OPENSSL_cleanse(tx_.data(), tx_.size());
  OPENSSL_cleanse(rx_.data(), rx_.size());
  if (hooks_.stop) hooks_.stop(reason);
}
void PunchNegotiation::Tick(int64_t now) {
  if (state_ == State::Idle || state_ == State::Stopped) return;
  if (now >= deadline_) {
    Stop("timeout");
    return;
  }
  if (state_ == State::Hello && hello_timeout_at_ms_ > 0 &&
      now >= hello_timeout_at_ms_) {
    Stop("negotiation-timeout");
    return;
  }
  if (state_ == State::StableGrace) {
    if (now >= stable_prepare_after_ms_) BeginPreparation(now);
    return;
  }
  if (state_ == State::Allocating) {
    const auto result = hooks_.poll_prepare();
    if (state_ == State::Stopped) return;
    if (result == Preparation::Failed)
      Stop("resources");
    else if (result == Preparation::Ready)
      FinishPreparation(now);
    return;
  }
  if (pending_.empty() || now < retry_at_) return;
  // Accelerated early retransmit ladder (150ms initial -> 250/400/700/1100/1600ms)
  // so transient TURN packet loss recovers within <1s instead of stalling 8.5s.
  constexpr int waits[] = {250, 400, 700, 1100, 1600};
  constexpr uint32_t kMaxRetries =
      static_cast<uint32_t>(sizeof(waits) / sizeof(waits[0])) + 1u;
  if (retries_ >= kMaxRetries) {
    // After the fast early ladder (~4.2s), keep emitting bounded slow HELLO
    // keepalives until hello_timeout_at_ms_ so a late-starting peer or a
    // momentarily congested TURN path still converges; once hello_timeout_at_ms_
    // expires, terminate with "negotiation-timeout" so the caller can engage
    // signaling control fallback rather than stalling silently for 60-180s.
    if (pending_kind_ == Kind::Hello) {
      if (hello_timeout_at_ms_ > 0 && now >= hello_timeout_at_ms_) {
        Stop("negotiation-timeout");
        return;
      }
      if (attempts_ + 2u < limit_) {
        Emit(hello_);
        retry_at_ = now + kHelloSlowRetryIntervalMs;
      } else {
        pending_.clear();
      }
    } else {
      Stop(entered_probing_ ? "timeout" : "negotiation-timeout");
    }
    return;
  }
  // Retransmit the original HELLO with PREPARE: otherwise a lost first HELLO
  // can strand the responder without the snapshot whose digest PREPARE names.
  if (pending_kind_ == Kind::Prepare && !Emit(hello_)) return;
  if (!Emit(pending_)) return;
  const uint32_t idx =
      std::min<uint32_t>(retries_, static_cast<uint32_t>(sizeof(waits) / sizeof(waits[0])) - 1u);
  retry_at_ = now + waits[idx];
  ++retries_;
}
void PunchNegotiation::Start(int64_t now) {
  if (state_ == State::Probing || state_ == State::Stopped) return;
  entered_probing_ = true;
  SetState(State::Probing);
  if (hooks_.start) hooks_.start(round_, plan_, now);
}
void PunchNegotiation::BeginPreparation(int64_t now) {
  SetState(State::Allocating);
  pending_.clear();
  if (!hooks_.prepare(plan_)) {
    Stop("resources");
    return;
  }
  if (!hooks_.poll_prepare) FinishPreparation(now);
}
void PunchNegotiation::FinishPreparation(int64_t now) {
  if (state_ != State::Allocating) return;
  digest_ = Digest(ControlPayload(Kind::Prepare, plan_));
  if (offer_) {
    prepare_ = Make(Kind::Prepare, plan_);
    prepare_sent_ms_ = now;
    SetState(State::Preparing);
    Emit(hello_);
    Pending(Kind::Prepare, prepare_, now);
  } else {
    Json ready_payload = {{"digest", digest_}};
    if (plan_.contains("budget")) {
      ready_payload["budget"] = plan_["budget"];
    }
    ready_ = Make(Kind::Ready, ready_payload);
    ready_sent_ms_ = now;
    SetState(State::Ready);
    Pending(Kind::Ready, ready_, now);
  }
}
void PunchNegotiation::Receive(const uint8_t* data, size_t size, int64_t now) {
  if (state_ == State::Idle || state_ == State::Stopped) return;
  if (now >= deadline_) {
    Stop("timeout");
    return;
  }
  auto packet = Decode(data, size, rx_, Domain::Control, generation_);
  if (!packet) return;
  const auto kind = packet->kind;
  // Drop delayed or replayed HELLO packets from superseded rounds before they
  // can consume ReplayWindow state or poison remote_hello_. Uses strict `<` so
  // legacy peers stuck at seq=1 and peer-initiated rounds remain accepted.
  if (kind == Kind::Hello && packet->sequence < min_remote_hello_seq_) return;
  // Only the original offer may propose the one accepted round. Never let an
  // old/unrelated round consume sequence space or cancel this one.
  if (kind != Kind::Hello && packet->round != round_ &&
      !(kind == Kind::Prepare && !offer_ && IsZero(round_) &&
        state_ == State::Hello))
    return;
  const auto replay =
      replay_.Accept(packet->sequence, Bytes(data, data + size));
  if (replay == ReplayWindow::Result::TooOld) return;
  if (replay == ReplayWindow::Result::Conflict) {
    Stop("conflict");
    return;
  }
  const auto value = *ParseControl(kind, packet->payload);
  const bool duplicate = replay == ReplayWindow::Result::Duplicate;
  if (kind == Kind::Hello) {
    if (!remote_hello_.is_null()) {
      if (remote_hello_ != value || remote_hello_payload_ != packet->payload) {
        Stop("conflict");
        return;
      }
      // PREPARE already retransmits together with our HELLO on a bounded
      // timer. An echo must not cause another pair of packets over TURN.
      return;
    }
    remote_hello_ = value;
    remote_hello_payload_ = packet->payload;
    remote_hello_sequence_ = packet->sequence;
    remote_hello_digest_ = Digest(Bytes(data, data + size));
    if (offer_ && control_rtt_ms_.load(std::memory_order_relaxed) == 0 &&
        hello_sent_ms_ >= 0 && now >= hello_sent_ms_) {
      const uint32_t rtt = static_cast<uint32_t>(
          std::min<int64_t>(2000, now - hello_sent_ms_));
      control_rtt_ms_.store(rtt, std::memory_order_release);
    }
    if (hooks_.remote_hello) hooks_.remote_hello(value, now);
    if (!offer_) {
      // Both endpoints send HELLO on entry. Avoid reflecting a simultaneous
      // first packet over TURN. A late peer may have missed all our sends.
      remote_hello_rx_ms_ = now;
      hello_timeout_at_ms_ = std::min(
          deadline_, std::max(hello_timeout_at_ms_, now + kHelloPostPeerWaitMs));
      const bool both_tcp_only_fallback =
          local_hello_.contains("tcp") && remote_hello_.contains("tcp") &&
          !hooks_.plan(local_hello_, remote_hello_).has_value();
      if (both_tcp_only_fallback) {
        Emit(hello_);
        Stop("tcp-fallback", false);
        return;
      }
      if (pending_.empty() || retries_ || now >= retry_at_) Emit(hello_);
      if (pending_.empty() && state_ == State::Hello && !hello_.empty()) {
        pending_ = hello_;
        pending_kind_ = Kind::Hello;
        retry_at_ = now + kHelloSlowRetryIntervalMs;
      }
      return;
    }
    auto proposal = hooks_.plan(local_hello_, remote_hello_);
    if (proposal) {
      (*proposal)["offer_hello"] =
          Digest(ControlPayload(Kind::Hello, local_hello_));
      (*proposal)["answer_hello"] = Digest(remote_hello_payload_);
    }
    if (!proposal || ControlPayload(Kind::Prepare, *proposal).empty()) {
      const bool tcp_fallback =
          local_hello_.contains("tcp") && remote_hello_.contains("tcp");
      if (tcp_fallback) {
        Emit(hello_);
        Stop("tcp-fallback", false);
      } else {
        Stop("ineligible", false);
      }
      return;
    }
    plan_ = *proposal;
    if (!hooks_.random_round(round_) || IsZero(round_)) {
      Stop("resources", false);
      return;
    }
    // Defer PREPARE on the offerer so neither peer opens sockets during grace.
    if (IsStablePairPlan(plan_) && now < stable_prepare_after_ms_) {
      pending_.clear();
      SetState(State::StableGrace);
      return;
    }
    BeginPreparation(now);
    return;
  }
  if (kind == Kind::Prepare && !offer_) {
    if (!plan_.is_null()) {
      if (plan_ != value) {
        Stop("conflict");
        return;
      }
      if (!ready_.empty()) Emit(ready_);
      return;
    }
    if (state_ != State::Hello || remote_hello_.is_null()) return;
    auto expected = hooks_.plan(local_hello_, remote_hello_);
    if (expected) {
      (*expected)["offer_hello"] = Digest(remote_hello_payload_);
      (*expected)["answer_hello"] =
          Digest(ControlPayload(Kind::Hello, local_hello_));
    }
    if (!expected || *expected != value)
      return;  // No peer-authorized arbitrary IP/budget.
    round_ = packet->round;
    plan_ = value;
    BeginPreparation(now);
    return;
  }
  if (kind == Kind::Ready && offer_) {
    if (value["digest"] != digest_) return;
    if (plan_.contains("budget")) {
      if (!value.contains("budget") || value["budget"] != plan_["budget"])
        return;
    } else if (value.contains("budget")) {
      return;
    }
    if (state_ == State::Preparing) {
      if (prepare_sent_ms_ >= 0 && now >= prepare_sent_ms_) {
        int64_t elapsed = now - prepare_sent_ms_;
        if (value.contains("prep_ms") && value["prep_ms"].is_number_integer()) {
          const int64_t remote_prep =
              std::max<int64_t>(0, value["prep_ms"].get<int64_t>());
          if (elapsed > remote_prep) elapsed -= remote_prep;
        }
        const uint32_t rtt = static_cast<uint32_t>(
            std::min<int64_t>(2000, std::max<int64_t>(0, elapsed)));
        control_rtt_ms_.store(rtt, std::memory_order_release);
      }
      const uint32_t rtt = control_rtt_ms_.load(std::memory_order_relaxed);
      Json start_payload = {{"digest", digest_}};
      if (rtt >= 4) {
        start_payload["sync_ms"] = std::min<uint32_t>(rtt / 2u, 500u);
      }
      start_ = Make(Kind::Start, start_payload);
      start_sent_ms_ = now;
      Start(now);
      Pending(Kind::Start, start_, now);
    } else if (state_ == State::Probing && !start_.empty())
      Emit(start_);
    return;
  }
  if (kind == Kind::Start && !offer_) {
    if (value["digest"] != digest_) return;
    if (state_ == State::Ready) {
      if (ready_sent_ms_ >= 0 && now >= ready_sent_ms_) {
        const uint32_t rtt = static_cast<uint32_t>(
            std::min<int64_t>(2000, now - ready_sent_ms_));
        control_rtt_ms_.store(rtt, std::memory_order_release);
      } else if (value.contains("sync_ms") &&
                 value["sync_ms"].is_number_integer()) {
        const uint32_t rtt = std::min<uint32_t>(
            value["sync_ms"].get<uint32_t>() * 2u, 2000u);
        control_rtt_ms_.store(rtt, std::memory_order_release);
      }
      pending_.clear();
      started_ = Make(Kind::Started, {{"digest", digest_}});
      Start(now);
      Emit(started_);
    } else if (state_ == State::Probing)
      Emit(started_);
    return;
  }
  if (kind == Kind::Started && offer_ && state_ == State::Probing &&
      value["digest"] == digest_) {
    if (start_sent_ms_ >= 0 && now >= start_sent_ms_ && retries_ == 0) {
      const uint32_t pure_rtt =
          static_cast<uint32_t>(std::min<int64_t>(2000, now - start_sent_ms_));
      const uint32_t prev = control_rtt_ms_.load(std::memory_order_relaxed);
      if (prev == 0 || pure_rtt < prev) {
        control_rtt_ms_.store(pure_rtt, std::memory_order_release);
      }
    }
    pending_.clear();
    return;
  }
  if (kind == Kind::Cancel && !duplicate) {
    Stop(value["reason"].get<std::string>(), false);
    return;
  }
}
}  // namespace minirtc
