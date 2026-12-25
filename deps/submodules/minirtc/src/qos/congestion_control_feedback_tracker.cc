
/*
 *  Copyright (c) 2024 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree. An additional intellectual property rights grant can be found
 *  in the file PATENTS.  All contributing project authors may
 *  be found in the AUTHORS file in the root of the source tree.
 */

#include "congestion_control_feedback_tracker.h"

#include <algorithm>
#include <cstdint>
#include <tuple>
#include <vector>

#include "api/units/time_delta.h"
#include "api/units/timestamp.h"
#include "congestion_control_feedback.h"
#include "rtp_packet_received.h"

namespace minirtc {
namespace webrtc {
namespace {
// Bound how far back a late/reordered packet may rewind RFC 8888 feedback.
// Unbounded rewind triggers mass "Failed to lookup send time" errors and
// synthetic packet loss when a single stale packet arrives hundreds of
// sequence numbers behind the frontier.
constexpr int64_t kMaxFeedbackReorderRewind = 64;
}  // namespace

void CongestionControlFeedbackTracker::ReceivedPacket(
    const RtpPacketReceived& packet) {
  const int64_t unwrapped_sequence_number =
      unwrapper_.PeekUnwrap(packet.SequenceNumber());
  if (last_sequence_number_in_feedback_) {
    int64_t min_allowed_seq =
        *last_sequence_number_in_feedback_ - kMaxFeedbackReorderRewind + 1;
    if (!history_order_.empty()) {
      min_allowed_seq = (std::max)(min_allowed_seq, history_order_.front());
    }
    if (unwrapped_sequence_number < min_allowed_seq) {
      return;
    }
  }
  (void)unwrapper_.Unwrap(packet.SequenceNumber());
  auto it = history_.find(unwrapped_sequence_number);
  if (it == history_.end()) {
    history_.emplace(unwrapped_sequence_number,
                     PacketInfo{packet.Ssrc(), unwrapped_sequence_number,
                                packet.arrival_time(), packet.ecn()});
    history_order_.push_back(unwrapped_sequence_number);
    if (history_order_.size() > kMaxHistorySize) {
      int64_t seq_to_remove = history_order_.front();
      history_order_.pop_front();
      history_.erase(seq_to_remove);
    }
  } else {
    if (packet.arrival_time() < it->second.arrival_time) {
      it->second.arrival_time = packet.arrival_time();
      if (it->second.ecn != EcnMarking::kCe) it->second.ecn = packet.ecn();
    }
    if (packet.ecn() == EcnMarking::kCe) {
      it->second.ecn = EcnMarking::kCe;
    }
  }
  packets_.push_back({packet.Ssrc(), unwrapped_sequence_number,
                      packet.arrival_time(), packet.ecn()});
}

void CongestionControlFeedbackTracker::AddPacketsToFeedback(
    Timestamp feedback_time,
    std::vector<rtcp::CongestionControlFeedback::PacketInfo>& packet_feedback) {
  if (packets_.empty()) {
    return;
  }
  std::sort(packets_.begin(), packets_.end(),
            [](const PacketInfo& a, const PacketInfo& b) {
              return std::tie(a.unwrapped_sequence_number, a.arrival_time) <
                     std::tie(b.unwrapped_sequence_number, b.arrival_time);
            });
  if (!last_sequence_number_in_feedback_) {
    last_sequence_number_in_feedback_ =
        packets_.front().unwrapped_sequence_number - 1;
  }

  int64_t start_sequence_number = *last_sequence_number_in_feedback_ + 1;
  if (packets_.front().unwrapped_sequence_number < start_sequence_number) {
    int64_t min_allowed_seq =
        *last_sequence_number_in_feedback_ - kMaxFeedbackReorderRewind + 1;
    if (!history_order_.empty()) {
      min_allowed_seq = (std::max)(min_allowed_seq, history_order_.front());
    }
    start_sequence_number =
        (std::max)(packets_.front().unwrapped_sequence_number, min_allowed_seq);
  }

  auto packet_it = packets_.begin();
  while (packet_it != packets_.end() &&
         packet_it->unwrapped_sequence_number < start_sequence_number) {
    ++packet_it;
  }
  if (packet_it == packets_.end()) {
    packets_.clear();
    return;
  }
  uint32_t ssrc = packet_it->ssrc;
  const int64_t end_sequence_number = packets_.back().unwrapped_sequence_number;
  for (int64_t sequence_number = start_sequence_number;
       sequence_number <= end_sequence_number; ++sequence_number) {
    // RFC 8888: report the earliest copy, even across overlapping reports.
    // A CE mark on any copy takes precedence over the first copy's ECN.
    auto hist = history_.find(sequence_number);
    const PacketInfo* first = hist == history_.end() ? nullptr : &hist->second;
    bool ce = first && first->ecn == EcnMarking::kCe;
    while (packet_it != packets_.end() &&
           packet_it->unwrapped_sequence_number == sequence_number) {
      if (!first || packet_it->arrival_time < first->arrival_time)
        first = &*packet_it;
      ce |= packet_it->ecn == EcnMarking::kCe;
      ++packet_it;
    }
    const auto seq = static_cast<uint16_t>(sequence_number);
    if (!first) {
      packet_feedback.push_back({ssrc, seq, false});
      continue;
    }
    const TimeDelta offset = first->arrival_time.IsFinite()
                                 ? feedback_time - first->arrival_time
                                 : TimeDelta::MinusInfinity();
    packet_feedback.push_back(
        {ssrc, seq, true, offset, ce ? EcnMarking::kCe : first->ecn});
  }
  last_sequence_number_in_feedback_ =
      (std::max)(*last_sequence_number_in_feedback_, end_sequence_number);
  packets_.clear();
}

}  // namespace webrtc
}  // namespace minirtc
