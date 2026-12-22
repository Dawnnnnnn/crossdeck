/*
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _SMART_GAME_MOUSE_H_
#define _SMART_GAME_MOUSE_H_

#include <chrono>
#include <cstdint>
#include <optional>

#include <remote_action.h>

namespace crossdesk {

enum class SmartGameCursorVisibility : uint8_t {
  Unknown = 0,
  Visible,
  Hidden,
};

// Classifies remote cursor telemetry for Smart Game Mouse auto-switching.
// Visible cursors keep native hardware pointer control; hidden/locked cursors
// (excluding hosts with no pointing device or transient sampling gaps) trigger
// relative mouse capture.
inline SmartGameCursorVisibility ClassifySmartGameCursor(
    bool cursor_state_received, const CursorState& state) noexcept {
  if (!cursor_state_received) return SmartGameCursorVisibility::Unknown;
  if (state.render_mode == CursorRenderMode::unknown) {
    return SmartGameCursorVisibility::Unknown;
  }
  if (state.hidden_reason == CursorHiddenReason::sampling_failed ||
      state.hidden_reason == CursorHiddenReason::secure_desktop_pending) {
    return SmartGameCursorVisibility::Unknown;
  }
  if (state.render_mode == CursorRenderMode::hidden) {
    if (state.hidden_reason == CursorHiddenReason::no_pointing_device) {
      return SmartGameCursorVisibility::Visible;
    }
    return SmartGameCursorVisibility::Hidden;
  }
  if (state.render_mode == CursorRenderMode::separate ||
      state.render_mode == CursorRenderMode::legacy) {
    if (state.visible) return SmartGameCursorVisibility::Visible;
    if (state.hidden_reason == CursorHiddenReason::no_pointing_device) {
      return SmartGameCursorVisibility::Visible;
    }
    return SmartGameCursorVisibility::Hidden;
  }
  // Embedded cursors are visible inside the captured video frame.
  return SmartGameCursorVisibility::Visible;
}

struct SmartGameMouseInput {
  bool game_mode_enabled = false;
  bool always_lock = false;
  bool eligible = false;
  bool pointer_in_video = false;
  bool currently_locked = false;
  SmartGameCursorVisibility cursor = SmartGameCursorVisibility::Unknown;
};

enum class SmartGameMouseAction : uint8_t {
  None = 0,
  EnterRelativeLock,
  ReleaseToHardware,
};

// Hysteresis controller for switching between native hardware cursor (visible
// remote pointer in desktop/menu/2D/MOBA) and relative capture (hidden/locked
// remote pointer in 3D/FPS).
class SmartGameMouseStateMachine {
 public:
  using Clock = std::chrono::steady_clock;
  static constexpr auto kEnterLockDebounce = std::chrono::milliseconds(40);
  static constexpr auto kExitLockDebounce = std::chrono::milliseconds(120);

  void Reset() noexcept {
    pending_lock_.reset();
    pending_since_ = {};
  }

  SmartGameMouseAction Update(const SmartGameMouseInput& input,
                              Clock::time_point now) noexcept {
    if (!input.game_mode_enabled || !input.eligible) {
      Reset();
      return input.currently_locked ? SmartGameMouseAction::ReleaseToHardware
                                    : SmartGameMouseAction::None;
    }
    if (input.always_lock) {
      Reset();
      return SmartGameMouseAction::None;
    }
    if (input.cursor == SmartGameCursorVisibility::Unknown) {
      Reset();
      return SmartGameMouseAction::None;
    }

    const bool want_lock = (input.cursor == SmartGameCursorVisibility::Hidden);
    if (want_lock == input.currently_locked) {
      Reset();
      return SmartGameMouseAction::None;
    }

    if (want_lock) {
      if (!input.pointer_in_video) {
        Reset();
        return SmartGameMouseAction::None;
      }
      if (pending_lock_ != true) {
        pending_lock_ = true;
        pending_since_ = now;
        return SmartGameMouseAction::None;
      }
      if (now - pending_since_ >= kEnterLockDebounce) {
        Reset();
        return SmartGameMouseAction::EnterRelativeLock;
      }
      return SmartGameMouseAction::None;
    }

    if (pending_lock_ != false) {
      pending_lock_ = false;
      pending_since_ = now;
      return SmartGameMouseAction::None;
    }
    if (now - pending_since_ >= kExitLockDebounce) {
      Reset();
      return SmartGameMouseAction::ReleaseToHardware;
    }
    return SmartGameMouseAction::None;
  }

  bool HasPendingTransition() const noexcept {
    return pending_lock_.has_value();
  }

 private:
  std::optional<bool> pending_lock_;
  Clock::time_point pending_since_{};
};

}  // namespace crossdesk

#endif
