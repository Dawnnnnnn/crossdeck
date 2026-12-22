/*
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _GAMEPAD_CONTROL_POLICY_H_
#define _GAMEPAD_CONTROL_POLICY_H_

#include <string>
#include <string_view>

namespace crossdesk {

struct GamepadControlInput {
  bool connected = false;
  bool window_visible = false;
  bool window_focused = false;
  bool local_input_active = false;
  bool file_transfer_overlay_open = false;
  bool view_only = false;
  bool control_enabled = false;
  bool wall_managed = false;
  bool no_screen_only = false;
  bool passthrough_enabled = false;
  bool remote_supports_gamepad = false;
  int remote_max_slots = 0;
  std::string remote_driver_status;
};

inline bool IsGamepadDriverReady(std::string_view status) noexcept {
  return status.empty() || status == "ready";
}

inline bool CanForwardGamepadInput(const GamepadControlInput& in) noexcept {
  return in.connected &&
         in.window_visible &&
         in.window_focused &&
         !in.local_input_active &&
         !in.file_transfer_overlay_open &&
         !in.view_only &&
         in.control_enabled &&
         !in.wall_managed &&
         !in.no_screen_only &&
         in.passthrough_enabled &&
         in.remote_supports_gamepad &&
         in.remote_max_slots > 0 &&
         IsGamepadDriverReady(in.remote_driver_status);
}

inline bool CanApplyGamepadRumble(const GamepadControlInput& in,
                                  bool rumble_enabled,
                                  bool is_stop_command) noexcept {
  if (is_stop_command) {
    return true;
  }
  return rumble_enabled && CanForwardGamepadInput(in);
}

// Tracks which remote session (if any) currently owns local physical gamepad
// forwarding so focus loss, modal dialogs, view-only switches, config toggles,
// target switches, and disconnects always emit neutral reset frames and stop
// local vibration cleanly.
class GamepadControlGate {
 public:
  struct Decision {
    bool active = false;
    bool became_active = false;
    bool release_previous = false;
    bool stop_local_rumble = false;
    std::string previous_remote_id;
    std::string active_remote_id;
  };

  Decision Evaluate(std::string_view candidate_remote_id,
                    const GamepadControlInput& in) {
    Decision d{};
    const bool allow =
        !candidate_remote_id.empty() && CanForwardGamepadInput(in);

    if (allow) {
      if (active_ && active_remote_id_ != candidate_remote_id) {
        d.release_previous = true;
        d.stop_local_rumble = true;
        d.previous_remote_id = active_remote_id_;
        active_remote_id_ = std::string(candidate_remote_id);
        d.became_active = true;
      } else if (!active_) {
        active_ = true;
        active_remote_id_ = std::string(candidate_remote_id);
        d.became_active = true;
      }
      d.active = true;
      d.active_remote_id = active_remote_id_;
      return d;
    }

    if (active_) {
      d.release_previous = true;
      d.stop_local_rumble = true;
      d.previous_remote_id = active_remote_id_;
      active_ = false;
      active_remote_id_.clear();
    }
    return d;
  }

  Decision OnSessionClosed(std::string_view remote_id) {
    Decision d{};
    if (active_ && active_remote_id_ == remote_id) {
      d.release_previous = true;
      d.stop_local_rumble = true;
      d.previous_remote_id = active_remote_id_;
      active_ = false;
      active_remote_id_.clear();
    }
    return d;
  }

  Decision Reset() {
    Decision d{};
    if (active_) {
      d.release_previous = true;
      d.stop_local_rumble = true;
      d.previous_remote_id = active_remote_id_;
      active_ = false;
      active_remote_id_.clear();
    }
    return d;
  }

  bool active() const noexcept { return active_; }
  const std::string& active_remote_id() const noexcept {
    return active_remote_id_;
  }

 private:
  bool active_ = false;
  std::string active_remote_id_;
};

}  // namespace crossdesk

#endif
