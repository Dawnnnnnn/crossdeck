/*
 * Hardware Long-Term Reference (LTR) + Reference Picture Invalidation (RPI)
 * state machine for NVENC and AMD AMF encoders.
 *
 * Pure C++17, zero external dependencies, deterministic and unit-testable.
 * Maintains rotating LTR slots (default 2) so at least one client-acknowledged
 * LTR anchor remains intact while a newer candidate LTR is in flight. When
 * unrecoverable packet loss / RTCP NACK / PLI / FIR occurs, plans RPI recovery
 * referencing the latest ACKed LTR slot and invalidating corrupted frames
 * encoded after that anchor—falling back gracefully to ForceIdr() if LTR is
 * unsupported, no LTR has been ACKed yet, or consecutive RPI attempts fail.
 */

#ifndef _LTR_RPI_CONTROLLER_H_
#define _LTR_RPI_CONTROLLER_H_

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <optional>
#include <vector>

namespace minirtc {

struct LtrRpiConfig {
  uint32_t max_ltr_slots = 2;             // Dual rotating LTR slots [0, 1]
  uint32_t mark_interval_frames = 30;     // Mark candidate LTR every ~30 frames
  int64_t mark_min_interval_ms = 350;     // Minimum wall interval between marks
  int64_t rpi_cooldown_ms = 80;           // Coalesce duplicate PLI/FIR bursts
  uint32_t max_consecutive_rpi_no_ack = 2;  // Escalate to IDR after repeated unACKed RPIs
  size_t max_tracked_frames = 128;        // Recent frame history for RPI invalidation
};

struct LtrFramePlan {
  uint64_t frame_id = 0;
  bool force_idr = false;
  bool mark_as_ltr = false;
  uint32_t ltr_mark_slot = 0;
  bool use_ltr_recovery = false;
  uint32_t ltr_use_slot = 0;
  uint64_t ltr_use_frame_id = 0;
  std::vector<uint64_t> invalidate_frame_ids;
};

struct LtrRpiStats {
  uint64_t ltr_frames_marked = 0;
  uint64_t ltr_frames_acked = 0;
  uint64_t rpi_recoveries = 0;
  uint64_t idr_fallbacks = 0;
};

class LtrRpiController {
 public:
  explicit LtrRpiController(LtrRpiConfig config = {}) : config_(config) {
    if (config_.max_ltr_slots == 0) config_.max_ltr_slots = 1;
    if (config_.max_ltr_slots > kMaxSupportedSlots) {
      config_.max_ltr_slots = kMaxSupportedSlots;
    }
    if (config_.mark_interval_frames == 0) config_.mark_interval_frames = 1;
    if (config_.max_consecutive_rpi_no_ack == 0) {
      config_.max_consecutive_rpi_no_ack = 1;
    }
  }

  void SetEnabled(bool enabled) {
    enabled_ = enabled;
    if (!enabled_) Reset();
  }

  bool Enabled() const { return enabled_; }

  void Reset() {
    slots_ = {};
    recent_frame_ids_.clear();
    last_acked_frame_id_ = 0;
    last_ltr_mark_frame_id_ = 0;
    last_ltr_mark_ms_ = -1;
    last_rpi_ms_ = -1;
    last_rpi_frame_id_ = 0;
    frames_since_ltr_mark_ = 0;
    consecutive_rpi_without_ack_ = 0;
    pending_recovery_ = false;
    pending_damaged_frame_id_ = 0;
    pending_force_idr_ = false;
  }

  // Called when the receiver acknowledges complete delivery of `frame_id`
  // (e.g., all RTP packets of that frame confirmed via RFC 8888 CCFB).
  void OnFrameAcknowledged(uint64_t frame_id) {
    if (!enabled_ || frame_id == 0) return;
    if (frame_id > last_acked_frame_id_) {
      last_acked_frame_id_ = frame_id;
    }
    if (last_rpi_frame_id_ > 0 && frame_id >= last_rpi_frame_id_) {
      consecutive_rpi_without_ack_ = 0;
    }
    for (uint32_t i = 0; i < config_.max_ltr_slots; ++i) {
      auto& slot = slots_[i];
      if (slot.valid && slot.frame_id == frame_id && !slot.acked) {
        slot.acked = true;
        ++stats_.ltr_frames_acked;
      }
    }
  }

  // Returns true if LTR+RPI can service this recovery request without forcing
  // an IDR. Returns false when the caller must fall back to ForceIdr().
  bool RequestRecovery(uint64_t damaged_frame_id, int64_t now_ms) {
    if (!enabled_) {
      pending_force_idr_ = true;
      ++stats_.idr_fallbacks;
      return false;
    }
    if (!LatestAckedLtrSlot().has_value() ||
        consecutive_rpi_without_ack_ >= config_.max_consecutive_rpi_no_ack) {
      pending_force_idr_ = true;
      pending_recovery_ = false;
      ++stats_.idr_fallbacks;
      return false;
    }
    if (last_rpi_ms_ >= 0 && now_ms >= last_rpi_ms_ &&
        now_ms - last_rpi_ms_ < config_.rpi_cooldown_ms) {
      // An RPI recovery frame is already in flight within the cooldown window.
      return true;
    }
    pending_recovery_ = true;
    pending_damaged_frame_id_ = damaged_frame_id;
    return true;
  }

  bool HasAckedLtr() const {
    return enabled_ && LatestAckedLtrSlot().has_value();
  }

  std::optional<uint64_t> LatestAckedLtrFrameId() const {
    auto slot_idx = LatestAckedLtrSlot();
    if (!slot_idx) return std::nullopt;
    return slots_[*slot_idx].frame_id;
  }

  LtrFramePlan PlanNextFrame(bool requested_idr, int64_t now_ms) {
    LtrFramePlan plan;
    const uint64_t frame_id = ++next_frame_id_;
    plan.frame_id = frame_id;

    const bool do_idr = requested_idr || pending_force_idr_ ||
                        recent_frame_ids_.empty();
    if (do_idr) {
      plan.force_idr = true;
      pending_force_idr_ = false;
      pending_recovery_ = false;
      pending_damaged_frame_id_ = 0;
      consecutive_rpi_without_ack_ = 0;
      last_rpi_frame_id_ = 0;
      slots_ = {};
      recent_frame_ids_.clear();
      recent_frame_ids_.push_back(frame_id);
      if (enabled_) {
        plan.mark_as_ltr = true;
        plan.ltr_mark_slot = 0;
        slots_[0] = SlotState{true, false, frame_id};
        last_ltr_mark_frame_id_ = frame_id;
        last_ltr_mark_ms_ = now_ms;
        frames_since_ltr_mark_ = 0;
        ++stats_.ltr_frames_marked;
      }
      return plan;
    }

    if (enabled_ && pending_recovery_) {
      pending_recovery_ = false;
      const auto anchor = LatestAckedLtrSlot();
      if (anchor &&
          consecutive_rpi_without_ack_ < config_.max_consecutive_rpi_no_ack) {
        const uint32_t anchor_slot = *anchor;
        const uint64_t anchor_frame_id = slots_[anchor_slot].frame_id;
        plan.use_ltr_recovery = true;
        plan.ltr_use_slot = anchor_slot;
        plan.ltr_use_frame_id = anchor_frame_id;
        // Invalidate every frame strictly newer than the confirmed LTR anchor
        // (or starting from damaged_frame_id if strictly after anchor).
        const uint64_t invalid_from =
            (pending_damaged_frame_id_ > anchor_frame_id)
                ? pending_damaged_frame_id_
                : (anchor_frame_id + 1);
        for (uint64_t tracked : recent_frame_ids_) {
          if (tracked >= invalid_from) {
            plan.invalidate_frame_ids.push_back(tracked);
          }
        }
        // Invalidate any unACKed candidate LTR slots newer than the anchor.
        for (uint32_t i = 0; i < config_.max_ltr_slots; ++i) {
          if (i != anchor_slot && slots_[i].valid &&
              slots_[i].frame_id > anchor_frame_id) {
            slots_[i] = {};
          }
        }
        // Prune invalidated short-term references from local history so a
        // subsequent RPI does not repeatedly invalidate the same timestamps.
        while (!recent_frame_ids_.empty() &&
               recent_frame_ids_.back() >= invalid_from) {
          recent_frame_ids_.pop_back();
        }
        last_rpi_ms_ = now_ms;
        last_rpi_frame_id_ = frame_id;
        ++consecutive_rpi_without_ack_;
        ++stats_.rpi_recoveries;

        // Also refresh the alternate LTR slot with this clean recovery frame
        // when dual slots are configured, preserving the confirmed anchor slot.
        if (config_.max_ltr_slots >= 2) {
          const uint32_t next_slot = (anchor_slot + 1) % config_.max_ltr_slots;
          plan.mark_as_ltr = true;
          plan.ltr_mark_slot = next_slot;
          slots_[next_slot] = SlotState{true, false, frame_id};
          last_ltr_mark_frame_id_ = frame_id;
          last_ltr_mark_ms_ = now_ms;
          frames_since_ltr_mark_ = 0;
          ++stats_.ltr_frames_marked;
        }
        RecordFrameId(frame_id);
        return plan;
      }

      // No valid ACKed LTR anchor or consecutive RPI budget exhausted -> IDR.
      plan.force_idr = true;
      ++stats_.idr_fallbacks;
      consecutive_rpi_without_ack_ = 0;
      last_rpi_frame_id_ = 0;
      slots_ = {};
      recent_frame_ids_.clear();
      recent_frame_ids_.push_back(frame_id);
      plan.mark_as_ltr = true;
      plan.ltr_mark_slot = 0;
      slots_[0] = SlotState{true, false, frame_id};
      last_ltr_mark_frame_id_ = frame_id;
      last_ltr_mark_ms_ = now_ms;
      frames_since_ltr_mark_ = 0;
      ++stats_.ltr_frames_marked;
      return plan;
    }

    ++frames_since_ltr_mark_;
    if (enabled_) {
      const bool frame_due =
          frames_since_ltr_mark_ >= config_.mark_interval_frames;
      const bool time_due =
          last_ltr_mark_ms_ < 0 || now_ms < last_ltr_mark_ms_ ||
          (now_ms - last_ltr_mark_ms_) >= config_.mark_min_interval_ms;
      if (frame_due && time_due) {
        const auto next_slot = ChooseNextMarkSlot();
        if (next_slot) {
          plan.mark_as_ltr = true;
          plan.ltr_mark_slot = *next_slot;
          slots_[*next_slot] = SlotState{true, false, frame_id};
          last_ltr_mark_frame_id_ = frame_id;
          last_ltr_mark_ms_ = now_ms;
          frames_since_ltr_mark_ = 0;
          ++stats_.ltr_frames_marked;
        }
      }
    }

    RecordFrameId(frame_id);
    return plan;
  }

  const LtrRpiStats& Stats() const { return stats_; }

 private:
  static constexpr uint32_t kMaxSupportedSlots = 4;

  struct SlotState {
    bool valid = false;
    bool acked = false;
    uint64_t frame_id = 0;
  };

  std::optional<uint32_t> LatestAckedLtrSlot() const {
    std::optional<uint32_t> best;
    uint64_t best_id = 0;
    for (uint32_t i = 0; i < config_.max_ltr_slots; ++i) {
      if (slots_[i].valid && slots_[i].acked && slots_[i].frame_id >= best_id) {
        best_id = slots_[i].frame_id;
        best = i;
      }
    }
    return best;
  }

  // Never overwrite the sole confirmed ACKed LTR slot! Pick an unused slot, an
  // older unACKed slot, or the oldest ACKed slot when >=2 slots are ACKed.
  std::optional<uint32_t> ChooseNextMarkSlot() const {
    if (config_.max_ltr_slots == 1) {
      if (!slots_[0].valid) return 0u;
      // With only 1 slot, avoid overwriting an ACKed anchor unless needed.
      return slots_[0].acked ? std::nullopt : std::optional<uint32_t>(0u);
    }
    const auto latest_acked = LatestAckedLtrSlot();
    // 1. Prefer any empty slot.
    for (uint32_t i = 0; i < config_.max_ltr_slots; ++i) {
      if (!slots_[i].valid) return i;
    }
    // 2. Otherwise pick the oldest slot that is NOT the latest ACKed anchor.
    std::optional<uint32_t> victim;
    uint64_t oldest_id = UINT64_MAX;
    for (uint32_t i = 0; i < config_.max_ltr_slots; ++i) {
      if (latest_acked && i == *latest_acked) continue;
      if (slots_[i].frame_id < oldest_id) {
        oldest_id = slots_[i].frame_id;
        victim = i;
      }
    }
    return victim;
  }

  void RecordFrameId(uint64_t frame_id) {
    recent_frame_ids_.push_back(frame_id);
    while (recent_frame_ids_.size() > config_.max_tracked_frames) {
      recent_frame_ids_.pop_front();
    }
  }

  LtrRpiConfig config_;
  bool enabled_ = false;
  uint64_t next_frame_id_ = 0;
  std::array<SlotState, kMaxSupportedSlots> slots_{};
  std::deque<uint64_t> recent_frame_ids_;
  uint64_t last_acked_frame_id_ = 0;
  uint64_t last_ltr_mark_frame_id_ = 0;
  int64_t last_ltr_mark_ms_ = -1;
  int64_t last_rpi_ms_ = -1;
  uint64_t last_rpi_frame_id_ = 0;
  uint32_t frames_since_ltr_mark_ = 0;
  uint32_t consecutive_rpi_without_ack_ = 0;
  bool pending_recovery_ = false;
  uint64_t pending_damaged_frame_id_ = 0;
  bool pending_force_idr_ = false;
  LtrRpiStats stats_;
};

}  // namespace minirtc

#endif
