/*
 * @Author: DI JUNKUN
 * @Date: 2026-11-15
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _VIDEO_FRAME_SCHEDULER_H_
#define _VIDEO_FRAME_SCHEDULER_H_

#include <functional>
#include <memory>
#include <mutex>

namespace crossdesk {

// Coalesces decoded-frame notifications onto the AppKit main thread. There is
// at most one queued wakeup, carrying no pixels or session identity. The Metal
// compositor selects pending frames and synchronizes them to the display.
class MacVideoFrameScheduler {
 public:
  MacVideoFrameScheduler();
  ~MacVideoFrameScheduler();
  MacVideoFrameScheduler(const MacVideoFrameScheduler&) = delete;
  MacVideoFrameScheduler& operator=(const MacVideoFrameScheduler&) = delete;

  // All object methods are main-thread-only. Only the returned notifier may
  // be called from any thread; it is harmless after Stop or destruction.
  void Start(std::function<void(double)> callback);
  void SetEnabled(bool enabled);
  void Stop();
  bool IsRunning() const;
  std::function<void()> Notifier() const;
  void Request() const;

 private:
  struct State;
  static void Request(std::shared_ptr<State> state);
  std::shared_ptr<State> state_;
};

// macOS 14+ CAMetalDisplayLink driver running on a dedicated high-priority
// presentation thread/RunLoop completely decoupled from the AppKit main queue.
// Aligns Metal rendering with ProMotion 120Hz VSync targetTimestamp and auto-
// pauses during static desktop periods. On macOS 13 or when CAMetalDisplayLink
// is unavailable, Start() returns false so callers fall back seamlessly.
class MacMetalDisplayLinkScheduler {
 public:
  struct Update {
    // Opaque id<CAMetalDrawable> valid only for the duration of the callback.
    void* drawable = nullptr;
    double target_timestamp = 0.0;
    double target_presentation_timestamp = 0.0;
  };

  // Runs on the dedicated presentation thread. Return true if a frame was
  // rendered or work remains pending; return false when idle.
  using UpdateCallback = std::function<bool(const Update&)>;

  MacMetalDisplayLinkScheduler();
  ~MacMetalDisplayLinkScheduler();
  MacMetalDisplayLinkScheduler(const MacMetalDisplayLinkScheduler&) = delete;
  MacMetalDisplayLinkScheduler& operator=(
      const MacMetalDisplayLinkScheduler&) = delete;

  static bool IsRuntimeSupported();

  // |opaque_metal_layer| is a CAMetalLayer* kept opaque for C++ callers.
  bool Start(void* opaque_metal_layer, UpdateCallback callback,
             float display_max_hz = 60.0f, bool direct_scanout = false);
  void SetDisplayRefreshRate(float display_max_hz, bool direct_scanout = false);
  // Thread-safe wakeup callable from decoder, GPU completion, or main thread.
  void SignalWork();
  // Synchronously invalidates CAMetalDisplayLink on its RunLoop thread and
  // joins the presentation thread so zero callbacks can fire after return.
  void Stop();
  bool IsActive() const;

  // Opaque implementation state forward-declared publicly so ObjC delegate
  // proxies and RunLoop callbacks in the .mm unit can hold weak_ptr<Impl>.
  struct Impl;

 private:
  std::shared_ptr<Impl> SnapshotImpl() const;
  mutable std::mutex state_mutex_;
  std::shared_ptr<Impl> impl_;
};

}  // namespace crossdesk

#endif
