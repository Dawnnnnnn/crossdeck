/*
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _MAIN_DIRECT_SCANOUT_POLICY_H_
#define _MAIN_DIRECT_SCANOUT_POLICY_H_

#include <chrono>

namespace crossdesk {

struct MainDirectScanoutInput {
  bool connected = false;
  bool visible = false;
  bool waiting_for_peer = false;
  bool native_video_enabled = false;
  bool has_frame = false;
  bool has_status_overlay = false;
  bool fullscreen_enabled = false;
  bool fullscreen_transitioning = false;
  bool video_area_top_zero = false;
  bool window_active = false;
  bool appkit_fullscreen = false;
  bool appkit_active = false;
  bool native_fullscreen = false;
  bool native_active = false;
  bool game_mode_enabled = false;
  bool game_mouse_active = false;
  bool game_exit_requested = false;
  bool control_overlay_active = false;
  bool has_slint_overlay = false;
  bool has_slint_cursor = false;
  bool pointer_in_top_wake_zone = false;
};

// Pure gating policy for macOS and Windows main-screen DirectScanout.
// Unlocks direct scanout for both normal fullscreen (with native hardware
// cursor) and game mode, while ensuring top-edge menu bar access, toolbar
// expansion, overlays, and software-drawn cursors always exit scanout cleanly.
class MainDirectScanoutPolicy {
 public:
  using Clock = std::chrono::steady_clock;
  static constexpr float kTopWakeGuardPoints = 48.0f;
  static constexpr auto kFullscreenIntroDelay = std::chrono::milliseconds(1500);
  static constexpr auto kTopWakeReleaseDelay = std::chrono::milliseconds(500);
  static constexpr auto kControlCollapseClearDelay = std::chrono::milliseconds(200);
  static constexpr auto kGameModeHintClearDelay = std::chrono::milliseconds(3600);
  static constexpr auto kSlintCursorHideDebounce = std::chrono::milliseconds(450);

  void Reset() noexcept {
    was_fullscreen_ = false;
    fullscreen_entered_at_ = {};
    top_wake_until_ = {};
    was_control_overlay_active_ = false;
    control_overlay_cleared_at_ = {};
    was_game_mode_ = false;
    game_mode_enabled_at_ = {};
    saw_slint_cursor_ = false;
    slint_cursor_hidden_at_ = {};
  }

  void OnGameModeEnabled(Clock::time_point now) noexcept {
    was_game_mode_ = true;
    game_mode_enabled_at_ = now;
    slint_cursor_hidden_at_ = {};
  }

  void OnGameModeDisabled() noexcept {
    was_game_mode_ = false;
    game_mode_enabled_at_ = {};
    slint_cursor_hidden_at_ = {};
  }

  bool IsTopWakeActive(Clock::time_point now) const noexcept {
    return top_wake_until_ != Clock::time_point{} && now < top_wake_until_;
  }

  bool Evaluate(const MainDirectScanoutInput& in,
                Clock::time_point now) noexcept {
    const bool platform_fullscreen = in.appkit_fullscreen || in.native_fullscreen;
    const bool platform_active = in.appkit_active || in.native_active;
    const bool fullscreen =
        in.fullscreen_enabled && !in.fullscreen_transitioning && platform_fullscreen;
    if (!fullscreen) {
      was_fullscreen_ = false;
      fullscreen_entered_at_ = {};
      top_wake_until_ = {};
    } else {
      if (!was_fullscreen_) {
        was_fullscreen_ = true;
        fullscreen_entered_at_ = now;
      }
      if (!in.game_mouse_active && in.pointer_in_top_wake_zone) {
        top_wake_until_ = now + kTopWakeReleaseDelay;
      }
    }

    if (in.control_overlay_active) {
      was_control_overlay_active_ = true;
      control_overlay_cleared_at_ = {};
    } else if (was_control_overlay_active_ &&
               control_overlay_cleared_at_ == Clock::time_point{}) {
      control_overlay_cleared_at_ = now;
    }

    if (in.game_mode_enabled) {
      if (!was_game_mode_) {
        was_game_mode_ = true;
        game_mode_enabled_at_ = now;
      }
    } else if (was_game_mode_) {
      was_game_mode_ = false;
      game_mode_enabled_at_ = {};
    }

    if (in.has_slint_cursor) {
      saw_slint_cursor_ = true;
      slint_cursor_hidden_at_ = {};
    } else if (saw_slint_cursor_ &&
               slint_cursor_hidden_at_ == Clock::time_point{}) {
      slint_cursor_hidden_at_ = now;
    }

    const bool fullscreen_intro_cleared =
        fullscreen && fullscreen_entered_at_ != Clock::time_point{} &&
        now - fullscreen_entered_at_ >= kFullscreenIntroDelay;
    const bool top_wake_active = IsTopWakeActive(now);
    const bool control_collapse_cleared =
        !in.control_overlay_active &&
        (!was_control_overlay_active_ ||
         (control_overlay_cleared_at_ != Clock::time_point{} &&
          now - control_overlay_cleared_at_ >= kControlCollapseClearDelay));
    const bool game_hint_cleared =
        !in.game_mode_enabled ||
        (game_mode_enabled_at_ != Clock::time_point{} &&
         now - game_mode_enabled_at_ >= kGameModeHintClearDelay);
    const bool slint_cursor_cleared =
        !in.has_slint_cursor &&
        (!saw_slint_cursor_ ||
         (slint_cursor_hidden_at_ != Clock::time_point{} &&
          now - slint_cursor_hidden_at_ >= kSlintCursorHideDebounce));

    return in.connected &&
           in.visible &&
           !in.waiting_for_peer &&
           in.native_video_enabled &&
           in.has_frame &&
           !in.has_status_overlay &&
           fullscreen &&
           in.video_area_top_zero &&
           in.window_active &&
           platform_active &&
           !in.game_exit_requested &&
           !in.has_slint_overlay &&
           fullscreen_intro_cleared &&
           !top_wake_active &&
           control_collapse_cleared &&
           game_hint_cleared &&
           slint_cursor_cleared;
  }

 private:
  bool was_fullscreen_ = false;
  Clock::time_point fullscreen_entered_at_{};
  Clock::time_point top_wake_until_{};
  bool was_control_overlay_active_ = false;
  Clock::time_point control_overlay_cleared_at_{};
  bool was_game_mode_ = false;
  Clock::time_point game_mode_enabled_at_{};
  bool saw_slint_cursor_ = false;
  Clock::time_point slint_cursor_hidden_at_{};
};

struct DisplayDirectScanoutInput {
  bool display_ready = false;
  bool native_video_enabled = false;
  bool fullscreen_enabled = false;
  bool native_fullscreen = false;
  bool video_area_top_zero = false;
  bool window_active = false;
  bool native_active = false;
  bool has_slint_cursor = false;
  bool pointer_in_top_wake_zone = false;
};

// Pure gating policy for secondary detached DisplayWindow fullscreen scanout
// shared by macOS Metal and Windows D3D11 Flip Model.
class DisplayDirectScanoutPolicy {
 public:
  using Clock = std::chrono::steady_clock;
  static constexpr float kTopWakeGuardPoints = 48.0f;
  static constexpr auto kFullscreenIntroDelay = std::chrono::milliseconds(3400);
  static constexpr auto kTopWakeReleaseDelay = std::chrono::milliseconds(500);

  void Reset() noexcept {
    was_fullscreen_ = false;
    fullscreen_entered_at_ = {};
    top_exit_overlay_until_ = {};
  }

  void TriggerTopWake(Clock::time_point now) noexcept {
    top_exit_overlay_until_ = now + kTopWakeReleaseDelay;
  }

  bool IsTopWakeActive(Clock::time_point now) const noexcept {
    return top_exit_overlay_until_ != Clock::time_point{} &&
           now < top_exit_overlay_until_;
  }

  bool Evaluate(const DisplayDirectScanoutInput& in,
                Clock::time_point now) noexcept {
    const bool fullscreen = in.fullscreen_enabled && in.native_fullscreen;
    if (!fullscreen) {
      Reset();
      return false;
    }
    if (!was_fullscreen_) {
      was_fullscreen_ = true;
      fullscreen_entered_at_ = now;
    }
    if (in.pointer_in_top_wake_zone) {
      TriggerTopWake(now);
    }
    const bool intro_cleared =
        fullscreen_entered_at_ != Clock::time_point{} &&
        now - fullscreen_entered_at_ >= kFullscreenIntroDelay;
    return in.display_ready &&
           in.native_video_enabled &&
           in.video_area_top_zero &&
           in.window_active &&
           in.native_active &&
           intro_cleared &&
           !IsTopWakeActive(now) &&
           !in.has_slint_cursor;
  }

 private:
  bool was_fullscreen_ = false;
  Clock::time_point fullscreen_entered_at_{};
  Clock::time_point top_exit_overlay_until_{};
};

}  // namespace crossdesk

#endif
