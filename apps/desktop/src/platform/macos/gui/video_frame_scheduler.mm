#include "platform/macos/gui/video_frame_scheduler.h"

#import <Foundation/Foundation.h>
#import <QuartzCore/QuartzCore.h>
#include <dispatch/dispatch.h>
#include <pthread.h>
#include <pthread/qos.h>

#if defined(__MAC_OS_X_VERSION_MAX_ALLOWED) && \
    __MAC_OS_X_VERSION_MAX_ALLOWED >= 140000 && \
    defined(__has_include)
#if __has_include(<QuartzCore/CAMetalDisplayLink.h>)
#define CROSSDESK_HAS_METAL_DISPLAY_LINK_SDK 1
#import <QuartzCore/CAMetalDisplayLink.h>
#endif
#endif
#ifndef CROSSDESK_HAS_METAL_DISPLAY_LINK_SDK
#define CROSSDESK_HAS_METAL_DISPLAY_LINK_SDK 0
#endif

#include <atomic>
#include <cassert>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <mutex>
#include <string_view>
#include <thread>
#include <utility>

#include "platform/macos/gui/metal_display_link_policy.h"
#include "rd_log.h"

// Runtime-safe protocol shims for macOS 14+ CAMetalDisplayLink so builds on
// macOS 13/14/15/26 SDKs compile with zero errors or availability warnings.
@protocol CrossDeskMetalDisplayLinkUpdateLike <NSObject>
@optional
@property(nonatomic, readonly) id<CAMetalDrawable> drawable;
@property(nonatomic, readonly) CFTimeInterval targetTimestamp;
@property(nonatomic, readonly) CFTimeInterval targetPresentationTimestamp;
@end

@protocol CrossDeskMetalDisplayLinkLike <NSObject>
@optional
- (instancetype)initWithMetalLayer:(CAMetalLayer*)layer;
@property(nonatomic, weak) id delegate;
@property(nonatomic) float preferredFrameLatency;
@property(nonatomic) CAFrameRateRange preferredFrameRateRange;
@property(nonatomic, getter=isPaused) BOOL paused;
- (void)addToRunLoop:(NSRunLoop*)runloop forMode:(NSRunLoopMode)mode;
- (void)removeFromRunLoop:(NSRunLoop*)runloop forMode:(NSRunLoopMode)mode;
- (void)invalidate;
@end

namespace crossdesk {

struct MacVideoFrameScheduler::State {
  std::atomic<bool> enabled{false};
  std::atomic<bool> queued{false};
  // Only the main thread reads or changes the callback.
  std::function<void(double)> callback;
};

MacVideoFrameScheduler::MacVideoFrameScheduler() = default;
MacVideoFrameScheduler::~MacVideoFrameScheduler() { Stop(); }

void MacVideoFrameScheduler::Start(std::function<void(double)> callback) {
  assert(NSThread.isMainThread);
  Stop();
  state_ = std::make_shared<State>();
  state_->callback = std::move(callback);
}

void MacVideoFrameScheduler::SetEnabled(bool enabled) {
  assert(NSThread.isMainThread);
  if (state_) state_->enabled.store(enabled, std::memory_order_release);
}

void MacVideoFrameScheduler::Stop() {
  assert(NSThread.isMainThread);
  if (!state_) return;
  state_->enabled.store(false, std::memory_order_release);
  state_->callback = {};
  state_.reset();
}

bool MacVideoFrameScheduler::IsRunning() const {
  assert(NSThread.isMainThread);
  return state_ && bool(state_->callback);
}

std::function<void()> MacVideoFrameScheduler::Notifier() const {
  assert(NSThread.isMainThread);
  return [state = state_] { Request(state); };
}

void MacVideoFrameScheduler::Request() const {
  assert(NSThread.isMainThread);
  Request(state_);
}

void MacVideoFrameScheduler::Request(std::shared_ptr<State> state) {
  if (!state || !state->enabled.load(std::memory_order_acquire) ||
      state->queued.exchange(true, std::memory_order_acq_rel)) return;
  const auto queued_at = std::chrono::steady_clock::now();
  // The block owns the state even if the notifier is destroyed before it runs.
  // Stop clears its callback so an old wakeup cannot present after teardown.
  // Enforce user-interactive QoS so decoder-thread wakeups do not inherit lower
  // priority on the main queue.
  dispatch_block_t block = dispatch_block_create_with_qos_class(
      DISPATCH_BLOCK_ENFORCE_QOS_CLASS, QOS_CLASS_USER_INTERACTIVE, 0, ^{
        // Clear before rendering so arrival during rendering can queue one more
        // wakeup. Clearing afterwards would lose that last dirty notification.
        state->queued.store(false, std::memory_order_release);
        if (!state->enabled.load(std::memory_order_acquire)) return;
        auto callback = state->callback;
        if (callback) callback(std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - queued_at).count());
      });
  dispatch_async(dispatch_get_main_queue(), block);
}

struct MacMetalDisplayLinkScheduler::Impl {
  std::mutex mutex;
  std::condition_variable startup_cv;
  bool startup_done = false;
  bool startup_ok = false;

  std::atomic<bool> active{false};
  bool stop_requested = false;
  bool work_signaled = false;
  bool config_dirty = false;
  float display_max_hz = 60.0f;
  bool direct_scanout = false;

  UpdateCallback callback;
  CFRunLoopRef run_loop = nullptr;
  CFRunLoopSourceRef wake_source = nullptr;
  std::thread thread;

  // Accessed strictly on the dedicated presentation thread.
  double last_work_host_time = 0.0;
  id<CrossDeskMetalDisplayLinkLike> __strong display_link = nil;
  id __strong delegate_proxy = nil;

  void HandleWakeOnPresentationThread();
  void HandleNeedsUpdateOnPresentationThread(id update_obj);
  void ApplyDisplayLinkConfigOnPresentationThread();
};

}  // namespace crossdesk

#if CROSSDESK_HAS_METAL_DISPLAY_LINK_SDK
API_AVAILABLE(macos(14.0))
@interface CrossDeskMetalDisplayLinkProxy : NSObject <CAMetalDisplayLinkDelegate>
- (instancetype)initWithImpl:
    (std::weak_ptr<crossdesk::MacMetalDisplayLinkScheduler::Impl>)impl;
@end
#else
@interface CrossDeskMetalDisplayLinkProxy : NSObject
- (instancetype)initWithImpl:
    (std::weak_ptr<crossdesk::MacMetalDisplayLinkScheduler::Impl>)impl;
- (void)metalDisplayLink:(id)link needsUpdate:(id)update;
@end
#endif

@implementation CrossDeskMetalDisplayLinkProxy {
  std::weak_ptr<crossdesk::MacMetalDisplayLinkScheduler::Impl> _impl;
}

- (instancetype)initWithImpl:
    (std::weak_ptr<crossdesk::MacMetalDisplayLinkScheduler::Impl>)impl {
  self = [super init];
  if (self != nil) {
    _impl = std::move(impl);
  }
  return self;
}

#if CROSSDESK_HAS_METAL_DISPLAY_LINK_SDK
- (void)metalDisplayLink:(CAMetalDisplayLink*)link
             needsUpdate:(CAMetalDisplayLinkUpdate*)update {
  (void)link;
  @autoreleasepool {
    if (auto impl = _impl.lock()) {
      impl->HandleNeedsUpdateOnPresentationThread(update);
    }
  }
}
#else
- (void)metalDisplayLink:(id)link needsUpdate:(id)update {
  (void)link;
  @autoreleasepool {
    if (auto impl = _impl.lock()) {
      impl->HandleNeedsUpdateOnPresentationThread(update);
    }
  }
}
#endif

@end

namespace crossdesk {
namespace {

bool IsMetalDisplayLinkEnvDisabled() {
  const char* env = std::getenv("CROSSDESK_MACOS_METAL_DISPLAY_LINK");
  if (!env || env[0] == '\0') return false;
  const std::string_view val(env);
  return val == "0" || val == "false" || val == "off" || val == "no";
}

void DisplayLinkWakePerform(void* info) {
  auto* raw_weak =
      static_cast<std::weak_ptr<MacMetalDisplayLinkScheduler::Impl>*>(info);
  if (!raw_weak) return;
  if (auto impl = raw_weak->lock()) {
    impl->HandleWakeOnPresentationThread();
  }
}

}  // namespace

void MacMetalDisplayLinkScheduler::Impl::
    ApplyDisplayLinkConfigOnPresentationThread() {
  if (display_link == nil) return;
  float max_hz = 60.0f;
  bool scanout = false;
  {
    std::lock_guard<std::mutex> lock(mutex);
    max_hz = display_max_hz;
    scanout = direct_scanout;
    config_dirty = false;
  }
  const auto range = ComputeMetalDisplayLinkFrameRateRange(max_hz, scanout);
  if ([display_link respondsToSelector:@selector(setPreferredFrameRateRange:)]) {
    display_link.preferredFrameRateRange =
        CAFrameRateRangeMake(range.minimum, range.maximum, range.preferred);
  }
  if ([display_link respondsToSelector:@selector(setPreferredFrameLatency:)]) {
    display_link.preferredFrameLatency = kMetalDisplayLinkPreferredFrameLatency;
  }
}

void MacMetalDisplayLinkScheduler::Impl::HandleWakeOnPresentationThread() {
  bool should_stop = false;
  bool should_reconfig = false;
  bool has_work = false;
  {
    std::lock_guard<std::mutex> lock(mutex);
    should_stop = stop_requested;
    should_reconfig = config_dirty;
    has_work = work_signaled;
    work_signaled = false;
  }
  if (should_stop) {
    if (display_link != nil) {
      if ([display_link respondsToSelector:@selector(setPaused:)]) {
        display_link.paused = YES;
      }
      if ([display_link respondsToSelector:@selector(invalidate)]) {
        [display_link invalidate];
      }
      if ([display_link respondsToSelector:@selector(setDelegate:)]) {
        display_link.delegate = nil;
      }
      display_link = nil;
    }
    CFRunLoopStop(CFRunLoopGetCurrent());
    return;
  }
  if (should_reconfig) {
    ApplyDisplayLinkConfigOnPresentationThread();
  }
  if (has_work && display_link != nil) {
    last_work_host_time = CACurrentMediaTime();
    if ([display_link respondsToSelector:@selector(setPaused:)] &&
        [display_link respondsToSelector:@selector(isPaused)] &&
        display_link.isPaused) {
      display_link.paused = NO;
    }
  }
}

void MacMetalDisplayLinkScheduler::Impl::HandleNeedsUpdateOnPresentationThread(
    id update_obj) {
  UpdateCallback cb;
  bool should_stop = false;
  bool should_reconfig = false;
  {
    std::lock_guard<std::mutex> lock(mutex);
    should_stop = stop_requested;
    should_reconfig = config_dirty;
    if (!should_stop) {
      cb = callback;
    }
  }
  if (should_stop) {
    HandleWakeOnPresentationThread();
    return;
  }
  if (should_reconfig) {
    ApplyDisplayLinkConfigOnPresentationThread();
  }

  Update info{};
  id<CAMetalDrawable> __strong retained_drawable = nil;
  if (update_obj != nil) {
    id<CrossDeskMetalDisplayLinkUpdateLike> typed =
        (id<CrossDeskMetalDisplayLinkUpdateLike>)update_obj;
    if ([typed respondsToSelector:@selector(drawable)]) {
      retained_drawable = typed.drawable;
      info.drawable = (__bridge void*)retained_drawable;
    }
    if ([typed respondsToSelector:@selector(targetTimestamp)]) {
      info.target_timestamp = static_cast<double>(typed.targetTimestamp);
    }
    if ([typed respondsToSelector:@selector(targetPresentationTimestamp)]) {
      info.target_presentation_timestamp =
          static_cast<double>(typed.targetPresentationTimestamp);
    }
  }

  bool rendered_or_pending = false;
  if (cb) {
    rendered_or_pending = cb(info);
  }
  retained_drawable = nil;

  const double now_host = CACurrentMediaTime();
  bool work_arrived = false;
  bool stopping_now = false;
  {
    std::lock_guard<std::mutex> lock(mutex);
    stopping_now = stop_requested;
    work_arrived = work_signaled;
    if (rendered_or_pending) {
      work_signaled = false;
    }
  }
  if (stopping_now) {
    HandleWakeOnPresentationThread();
    return;
  }
  if (rendered_or_pending || work_arrived) {
    last_work_host_time = now_host;
  } else if (display_link != nil &&
             ShouldPauseMetalDisplayLinkForIdle(
                 false, now_host - last_work_host_time)) {
    if ([display_link respondsToSelector:@selector(setPaused:)]) {
      display_link.paused = YES;
    }
  }
}

MacMetalDisplayLinkScheduler::MacMetalDisplayLinkScheduler() = default;
MacMetalDisplayLinkScheduler::~MacMetalDisplayLinkScheduler() { Stop(); }

bool MacMetalDisplayLinkScheduler::IsRuntimeSupported() {
  bool os_ok = false;
  if (@available(macOS 14.0, *)) {
    os_ok = true;
  }
  Class link_cls = os_ok ? NSClassFromString(@"CAMetalDisplayLink") : Nil;
  const bool class_ok =
      link_cls != Nil &&
      [link_cls instancesRespondToSelector:@selector(initWithMetalLayer:)] &&
      [link_cls instancesRespondToSelector:@selector(addToRunLoop:forMode:)] &&
      [link_cls instancesRespondToSelector:@selector(invalidate)];
  return ShouldUseMetalDisplayLink(os_ok, class_ok,
                                   IsMetalDisplayLinkEnvDisabled());
}

bool MacMetalDisplayLinkScheduler::Start(void* opaque_metal_layer,
                                         UpdateCallback callback,
                                         float display_max_hz,
                                         bool direct_scanout) {
  Stop();
  if (opaque_metal_layer == nullptr || !callback || !IsRuntimeSupported()) {
    return false;
  }

  auto state = std::make_shared<Impl>();
  state->callback = std::move(callback);
  state->display_max_hz = display_max_hz;
  state->direct_scanout = direct_scanout;
  state->work_signaled = true;

  // Retain CAMetalLayer in an exception-safe RAII CF owner across thread startup.
  std::shared_ptr<const void> retained_layer(
      CFBridgingRetain((__bridge id)opaque_metal_layer),
      [](const void* p) {
        if (p) CFRelease(p);
      });

  state->thread = std::thread([state, retained_layer = std::move(retained_layer)]() mutable {
    pthread_setname_np("CrossDeck.MetalDisplayLink");
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);

    @autoreleasepool {
      Class link_cls = NSClassFromString(@"CAMetalDisplayLink");
      id<CrossDeskMetalDisplayLinkLike> link = nil;
      CAMetalLayer* layer =
          retained_layer ? (__bridge CAMetalLayer*)retained_layer.get() : nil;
      if (link_cls != Nil && layer != nil) {
        @try {
          link = [(id<CrossDeskMetalDisplayLinkLike>)[link_cls alloc]
              initWithMetalLayer:layer];
        } @catch (NSException* exception) {
          LOG_WARN("CAMetalDisplayLink initWithMetalLayer failed: {}",
                   exception.name ? exception.name.UTF8String : "unknown");
          link = nil;
        }
      }
      layer = nil;
      retained_layer.reset();

      if (link == nil) {
        std::lock_guard<std::mutex> lock(state->mutex);
        state->startup_ok = false;
        state->startup_done = true;
        state->startup_cv.notify_all();
        return;
      }

      CFRunLoopRef rl = CFRunLoopGetCurrent();
      CFRetain(rl);

      auto* weak_ctx =
          new std::weak_ptr<MacMetalDisplayLinkScheduler::Impl>(state);
      CFRunLoopSourceContext source_ctx{};
      source_ctx.version = 0;
      source_ctx.info = weak_ctx;
      source_ctx.perform = &DisplayLinkWakePerform;
      CFRunLoopSourceRef wake_src =
          CFRunLoopSourceCreate(kCFAllocatorDefault, 0, &source_ctx);

      if (!wake_src) {
        delete weak_ctx;
        if ([link respondsToSelector:@selector(invalidate)]) {
          [link invalidate];
        }
        CFRelease(rl);
        std::lock_guard<std::mutex> lock(state->mutex);
        state->startup_ok = false;
        state->startup_done = true;
        state->startup_cv.notify_all();
        return;
      }

      CFRunLoopAddSource(rl, wake_src, kCFRunLoopCommonModes);

      id proxy = nil;
      if (@available(macOS 14.0, *)) {
        proxy = [[CrossDeskMetalDisplayLinkProxy alloc] initWithImpl:state];
      }
      if (proxy == nil) {
        if ([link respondsToSelector:@selector(invalidate)]) {
          [link invalidate];
        }
        CFRunLoopRemoveSource(rl, wake_src, kCFRunLoopCommonModes);
        CFRunLoopSourceInvalidate(wake_src);
        CFRelease(wake_src);
        delete weak_ctx;
        CFRelease(rl);
        std::lock_guard<std::mutex> lock(state->mutex);
        state->startup_ok = false;
        state->startup_done = true;
        state->startup_cv.notify_all();
        return;
      }
      state->delegate_proxy = proxy;
      state->display_link = link;
      state->last_work_host_time = CACurrentMediaTime();

      if ([link respondsToSelector:@selector(setDelegate:)]) {
        link.delegate = proxy;
      }
      state->ApplyDisplayLinkConfigOnPresentationThread();
      if ([link respondsToSelector:@selector(setPaused:)]) {
        link.paused = NO;
      }
      [link addToRunLoop:[NSRunLoop currentRunLoop]
                 forMode:NSRunLoopCommonModes];

      {
        std::lock_guard<std::mutex> lock(state->mutex);
        state->run_loop = rl;
        state->wake_source = wake_src;
        state->active.store(true, std::memory_order_release);
        state->startup_ok = true;
        state->startup_done = true;
        state->startup_cv.notify_all();
      }

      // Run each event in its own autoreleasepool so CAMetalDrawable objects
      // from CAMetalDisplayLinkUpdate return immediately to CAMetalLayer's pool.
      for (;;) {
        @autoreleasepool {
          bool stopping = false;
          {
            std::lock_guard<std::mutex> lock(state->mutex);
            stopping = state->stop_requested;
          }
          if (stopping) break;
          CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.25, true);
        }
      }

      // Guaranteed cleanup on the exact RunLoop thread that registered the link.
      if (state->display_link != nil) {
        if ([state->display_link respondsToSelector:@selector(setPaused:)]) {
          state->display_link.paused = YES;
        }
        if ([state->display_link respondsToSelector:@selector(invalidate)]) {
          [state->display_link invalidate];
        }
        if ([state->display_link respondsToSelector:@selector(setDelegate:)]) {
          state->display_link.delegate = nil;
        }
        state->display_link = nil;
      }
      state->delegate_proxy = nil;

      {
        std::lock_guard<std::mutex> lock(state->mutex);
        state->active.store(false, std::memory_order_release);
        state->run_loop = nullptr;
        state->wake_source = nullptr;
      }

      CFRunLoopRemoveSource(rl, wake_src, kCFRunLoopCommonModes);
      CFRunLoopSourceInvalidate(wake_src);
      CFRelease(wake_src);
      delete weak_ctx;
      CFRelease(rl);
    }
  });

  bool started = false;
  {
    std::unique_lock<std::mutex> lock(state->mutex);
    state->startup_cv.wait(lock, [&] { return state->startup_done; });
    started = state->startup_ok;
  }
  if (!started) {
    if (state->thread.joinable()) {
      state->thread.join();
    }
    return false;
  }
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    impl_ = std::move(state);
  }
  return true;
}

std::shared_ptr<MacMetalDisplayLinkScheduler::Impl>
MacMetalDisplayLinkScheduler::SnapshotImpl() const {
  std::lock_guard<std::mutex> lock(state_mutex_);
  return impl_;
}

void MacMetalDisplayLinkScheduler::SetDisplayRefreshRate(float display_max_hz,
                                                         bool direct_scanout) {
  auto state = SnapshotImpl();
  if (!state) return;
  CFRunLoopRef rl = nullptr;
  CFRunLoopSourceRef src = nullptr;
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    if (state->stop_requested) return;
    if (std::abs(state->display_max_hz - display_max_hz) < 0.5f &&
        state->direct_scanout == direct_scanout) {
      return;
    }
    state->display_max_hz = display_max_hz;
    state->direct_scanout = direct_scanout;
    state->config_dirty = true;
    rl = state->run_loop;
    src = state->wake_source;
    if (rl) CFRetain(rl);
    if (src) CFRetain(src);
  }
  if (src && rl) {
    CFRunLoopSourceSignal(src);
    CFRunLoopWakeUp(rl);
  }
  if (src) CFRelease(src);
  if (rl) CFRelease(rl);
}

void MacMetalDisplayLinkScheduler::SignalWork() {
  auto state = SnapshotImpl();
  if (!state) return;
  CFRunLoopRef rl = nullptr;
  CFRunLoopSourceRef src = nullptr;
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    if (state->stop_requested || !state->run_loop || !state->wake_source) {
      return;
    }
    state->work_signaled = true;
    rl = state->run_loop;
    src = state->wake_source;
    CFRetain(rl);
    CFRetain(src);
  }
  CFRunLoopSourceSignal(src);
  CFRunLoopWakeUp(rl);
  CFRelease(src);
  CFRelease(rl);
}

void MacMetalDisplayLinkScheduler::Stop() {
  std::shared_ptr<Impl> state;
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    state = std::move(impl_);
  }
  if (!state) return;

  CFRunLoopRef rl = nullptr;
  CFRunLoopSourceRef src = nullptr;
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    state->stop_requested = true;
    state->active.store(false, std::memory_order_release);
    state->callback = {};
    rl = state->run_loop;
    src = state->wake_source;
    if (rl) CFRetain(rl);
    if (src) CFRetain(src);
  }
  if (src && rl) {
    CFRunLoopSourceSignal(src);
    CFRunLoopWakeUp(rl);
    CFRunLoopStop(rl);
  } else if (rl) {
    CFRunLoopStop(rl);
  }
  if (src) CFRelease(src);
  if (rl) CFRelease(rl);

  if (state->thread.joinable()) {
    assert(std::this_thread::get_id() != state->thread.get_id());
    state->thread.join();
  }
}

bool MacMetalDisplayLinkScheduler::IsActive() const {
  auto state = SnapshotImpl();
  return state && state->active.load(std::memory_order_acquire);
}

}  // namespace crossdesk
