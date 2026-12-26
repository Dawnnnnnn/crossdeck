#ifndef _MINIRTC_NETWORK_CHANGE_MONITOR_H_
#define _MINIRTC_NETWORK_CHANGE_MONITOR_H_

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <mutex>
#include <thread>
#include <utility>

#if defined(__APPLE__)
#include <TargetConditionals.h>
#if !TARGET_OS_IPHONE
#define MINIRTC_NETMON_MACOS 1
#include <CoreFoundation/CoreFoundation.h>
#include <SystemConfiguration/SystemConfiguration.h>
#include <dispatch/dispatch.h>
#endif
#elif defined(_WIN32)
#define MINIRTC_NETMON_WINDOWS 1
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#elif defined(__linux__) && !defined(__ANDROID__)
#define MINIRTC_NETMON_LINUX 1
#include <cerrno>
#include <fcntl.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace minirtc {

// Cross-platform OS-native network/route change monitor with coalescing
// debounce (default 1200 ms). Header-only so no build-system changes are needed.
//
// - macOS:   SCDynamicStore (SystemConfiguration + CoreFoundation) on a
//            dedicated serial dispatch queue with dispatch_sync_f teardown
//            barrier to prevent UAF.
// - Windows: Dynamically loaded iphlpapi.dll (NotifyIpInterfaceChange +
//            NotifyRouteChange2 + CancelMibChangeNotify2), zero extra .lib
//            dependencies, lock-free cancellation to prevent deadlock/UAF.
// - Linux:   Pure POSIX AF_NETLINK (NETLINK_ROUTE) + self-pipe wakeup, zero
//            extra libraries, <1 ms teardown.
// - Android/iOS: No-op stub driven externally via MiniRtcNotifyNetworkChanged.
class NetworkChangeMonitor {
 public:
  using Callback = std::function<void()>;

  explicit NetworkChangeMonitor(int64_t debounce_ms = 1200)
      : debounce_ms_(debounce_ms > 0 ? debounce_ms : 1) {}

  ~NetworkChangeMonitor() { Stop(); }

  NetworkChangeMonitor(const NetworkChangeMonitor&) = delete;
  NetworkChangeMonitor& operator=(const NetworkChangeMonitor&) = delete;

  static bool IsDisabledByEnv() {
#if defined(_WIN32)
    char* raw = nullptr;
    size_t len = 0;
    if (_dupenv_s(&raw, &len, "MINIRTC_DISABLE_OS_NET_MONITOR") != 0 ||
        raw == nullptr) {
      return false;
    }
    const bool disabled = (raw[0] == '1');
    std::free(raw);
    return disabled;
#else
    const char* raw = std::getenv("MINIRTC_DISABLE_OS_NET_MONITOR");
    return raw != nullptr && raw[0] == '1';
#endif
  }

  bool Start(Callback on_change) {
    if (!on_change || IsDisabledByEnv()) {
      return false;
    }
    std::lock_guard<std::mutex> lock(lifecycle_mutex_);
    if (running_.load(std::memory_order_acquire)) {
      return true;
    }
    stopping_.store(false, std::memory_order_release);
    callback_ = std::move(on_change);
    if (!StartPlatformLocked()) {
      callback_ = nullptr;
      stopping_.store(true, std::memory_order_release);
      return false;
    }
    running_.store(true, std::memory_order_release);
    return true;
  }

  void Stop() {
    std::lock_guard<std::mutex> lock(lifecycle_mutex_);
    stopping_.store(true, std::memory_order_release);
    if (!running_.exchange(false, std::memory_order_acq_rel)) {
      CleanupPlatformLocked();
      callback_ = nullptr;
      return;
    }
    StopPlatformLocked();
    callback_ = nullptr;
  }

  bool IsRunning() const { return running_.load(std::memory_order_acquire); }

  // Inject a synthetic raw OS event for deterministic unit testing of debounce
  // coalescing and callback delivery without requiring root/network mutations.
  void NotifyRawEventForTesting() {
    if (!running_.load(std::memory_order_acquire) ||
        stopping_.load(std::memory_order_acquire)) {
      return;
    }
#if defined(MINIRTC_NETMON_LINUX)
    SignalWakePipe('E');
#elif defined(MINIRTC_NETMON_MACOS) || defined(MINIRTC_NETMON_WINDOWS)
    ScheduleDebouncedEvent();
#endif
  }

 private:
#if defined(MINIRTC_NETMON_MACOS) || defined(MINIRTC_NETMON_WINDOWS)
  void StartDebounceThreadLocked() {
    {
      std::lock_guard<std::mutex> dlock(debounce_mutex_);
      debounce_pending_ = false;
    }
    debounce_thread_ = std::thread([this]() { DebounceWorkerLoop(); });
  }

  void StopDebounceThreadLocked() {
    stopping_.store(true, std::memory_order_release);
    {
      std::lock_guard<std::mutex> dlock(debounce_mutex_);
      debounce_pending_ = false;
    }
    debounce_cv_.notify_all();
    if (debounce_thread_.joinable()) {
      debounce_thread_.join();
    }
  }

  void ScheduleDebouncedEvent() {
    if (stopping_.load(std::memory_order_acquire)) {
      return;
    }
    const auto now = std::chrono::steady_clock::now();
    const auto delay = std::chrono::milliseconds(debounce_ms_);
    const auto max_wait = std::chrono::milliseconds(debounce_ms_ * 3);
    {
      std::lock_guard<std::mutex> dlock(debounce_mutex_);
      if (!debounce_pending_) {
        debounce_pending_ = true;
        debounce_first_event_ = now;
      }
      const auto trailing = now + delay;
      const auto cap = debounce_first_event_ + max_wait;
      debounce_deadline_ = (trailing < cap) ? trailing : cap;
    }
    debounce_cv_.notify_one();
  }

  void DebounceWorkerLoop() {
    for (;;) {
      std::unique_lock<std::mutex> dlock(debounce_mutex_);
      if (stopping_.load(std::memory_order_acquire)) {
        return;
      }
      if (!debounce_pending_) {
        debounce_cv_.wait(dlock, [this]() {
          return stopping_.load(std::memory_order_acquire) || debounce_pending_;
        });
        continue;
      }
      const auto deadline = debounce_deadline_;
      debounce_cv_.wait_until(dlock, deadline, [this, deadline]() {
        return stopping_.load(std::memory_order_acquire) ||
               !debounce_pending_ || debounce_deadline_ != deadline;
      });
      if (stopping_.load(std::memory_order_acquire)) {
        return;
      }
      if (!debounce_pending_) {
        continue;
      }
      if (std::chrono::steady_clock::now() < debounce_deadline_) {
        continue;
      }
      debounce_pending_ = false;
      dlock.unlock();
      if (!stopping_.load(std::memory_order_acquire) && callback_) {
        callback_();
      }
    }
  }

  std::mutex debounce_mutex_;
  std::condition_variable debounce_cv_;
  bool debounce_pending_ = false;
  std::chrono::steady_clock::time_point debounce_first_event_{};
  std::chrono::steady_clock::time_point debounce_deadline_{};
  std::thread debounce_thread_;
#endif

#if defined(MINIRTC_NETMON_MACOS)
  static void NoopDispatchBarrier(void*) {}

  static void OnScDynamicStoreChanged(SCDynamicStoreRef /*store*/,
                                      CFArrayRef /*changed_keys*/,
                                      void* info) {
    auto* self = static_cast<NetworkChangeMonitor*>(info);
    if (!self || self->stopping_.load(std::memory_order_acquire)) {
      return;
    }
    self->ScheduleDebouncedEvent();
  }

  bool StartPlatformLocked() {
    queue_ = dispatch_queue_create("com.minirtc.netchange",
                                   DISPATCH_QUEUE_SERIAL);
    if (!queue_) {
      return false;
    }
    SCDynamicStoreContext ctx{};
    ctx.version = 0;
    ctx.info = this;
    store_ = SCDynamicStoreCreate(kCFAllocatorDefault,
                                  CFSTR("minirtc-netchange"),
                                  &NetworkChangeMonitor::OnScDynamicStoreChanged,
                                  &ctx);
    if (!store_) {
      CleanupPlatformLocked();
      return false;
    }

    CFMutableArrayRef keys =
        CFArrayCreateMutable(kCFAllocatorDefault, 2, &kCFTypeArrayCallBacks);
    CFMutableArrayRef patterns =
        CFArrayCreateMutable(kCFAllocatorDefault, 2, &kCFTypeArrayCallBacks);
    if (!keys || !patterns) {
      if (keys) CFRelease(keys);
      if (patterns) CFRelease(patterns);
      CleanupPlatformLocked();
      return false;
    }
    CFArrayAppendValue(keys, CFSTR("State:/Network/Global/IPv4"));
    CFArrayAppendValue(keys, CFSTR("State:/Network/Global/IPv6"));
    CFArrayAppendValue(patterns, CFSTR("State:/Network/Interface/.*/IPv4"));
    CFArrayAppendValue(patterns, CFSTR("State:/Network/Interface/.*/IPv6"));
    const Boolean keys_ok =
        SCDynamicStoreSetNotificationKeys(store_, keys, patterns);
    CFRelease(keys);
    CFRelease(patterns);
    if (!keys_ok) {
      CleanupPlatformLocked();
      return false;
    }

    StartDebounceThreadLocked();
    if (!SCDynamicStoreSetDispatchQueue(store_, queue_)) {
      StopDebounceThreadLocked();
      CleanupPlatformLocked();
      return false;
    }
    return true;
  }

  void StopPlatformLocked() {
    if (store_) {
      // Unregister from dispatch queue first, then run a synchronous barrier
      // on the serial queue so any in-flight callback finishes before teardown.
      SCDynamicStoreSetDispatchQueue(store_, nullptr);
    }
    if (queue_) {
      dispatch_sync_f(queue_, nullptr,
                      &NetworkChangeMonitor::NoopDispatchBarrier);
    }
    StopDebounceThreadLocked();
    CleanupPlatformLocked();
  }

  void CleanupPlatformLocked() {
    if (store_) {
      CFRelease(store_);
      store_ = nullptr;
    }
    if (queue_) {
#if !defined(__OBJC__) || !__has_feature(objc_arc)
      dispatch_release(queue_);
#endif
      queue_ = nullptr;
    }
  }

  SCDynamicStoreRef store_ = nullptr;
  dispatch_queue_t queue_ = nullptr;

#elif defined(MINIRTC_NETMON_WINDOWS)
  using FnMibChangeCallback = VOID(WINAPI*)(PVOID caller_context, PVOID row,
                                            ULONG notification_type);
  using FnNotifyIpInterfaceChange = ULONG(WINAPI*)(ADDRESS_FAMILY family,
                                                   FnMibChangeCallback callback,
                                                   PVOID caller_context,
                                                   BOOLEAN initial_notification,
                                                   PHANDLE notification_handle);
  using FnNotifyRouteChange2 = ULONG(WINAPI*)(ADDRESS_FAMILY family,
                                              FnMibChangeCallback callback,
                                              PVOID caller_context,
                                              BOOLEAN initial_notification,
                                              PHANDLE notification_handle);
  using FnCancelMibChangeNotify2 = ULONG(WINAPI*)(HANDLE notification_handle);

  static VOID WINAPI OnWindowsNetChanged(PVOID caller_context, PVOID /*row*/,
                                         ULONG /*notification_type*/) {
    auto* self = static_cast<NetworkChangeMonitor*>(caller_context);
    if (!self || self->stopping_.load(std::memory_order_acquire)) {
      return;
    }
    self->ScheduleDebouncedEvent();
  }

  bool StartPlatformLocked() {
    iphlpapi_mod_ = ::LoadLibraryExW(L"iphlpapi.dll", nullptr,
                                     LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!iphlpapi_mod_) {
      return false;
    }
    FnNotifyIpInterfaceChange notify_ip = nullptr;
    FnNotifyRouteChange2 notify_route = nullptr;
    if (FARPROC proc =
            ::GetProcAddress(iphlpapi_mod_, "NotifyIpInterfaceChange")) {
      std::memcpy(&notify_ip, &proc, sizeof(notify_ip));
    }
    if (FARPROC proc = ::GetProcAddress(iphlpapi_mod_, "NotifyRouteChange2")) {
      std::memcpy(&notify_route, &proc, sizeof(notify_route));
    }
    if (FARPROC proc =
            ::GetProcAddress(iphlpapi_mod_, "CancelMibChangeNotify2")) {
      std::memcpy(&cancel_notify_fn_, &proc, sizeof(cancel_notify_fn_));
    }
    if (!cancel_notify_fn_ || (!notify_ip && !notify_route)) {
      CleanupPlatformLocked();
      return false;
    }

    StartDebounceThreadLocked();

    bool registered_any = false;
    if (notify_ip) {
      HANDLE handle = nullptr;
      if (notify_ip(AF_UNSPEC, &NetworkChangeMonitor::OnWindowsNetChanged, this,
                    FALSE, &handle) == static_cast<ULONG>(NO_ERROR) &&
          handle != nullptr) {
        ip_notify_handle_ = handle;
        registered_any = true;
      }
    }
    if (notify_route) {
      HANDLE handle = nullptr;
      if (notify_route(AF_UNSPEC, &NetworkChangeMonitor::OnWindowsNetChanged,
                       this, FALSE, &handle) == static_cast<ULONG>(NO_ERROR) &&
          handle != nullptr) {
        route_notify_handle_ = handle;
        registered_any = true;
      }
    }
    if (!registered_any) {
      StopDebounceThreadLocked();
      CleanupPlatformLocked();
      return false;
    }
    return true;
  }

  void StopPlatformLocked() {
    // CancelMibChangeNotify2 blocks until any in-flight OS callback returns.
    // Callbacks only acquire debounce_mutex_ (never lifecycle_mutex_), so
    // cancelling here is deadlock-free and prevents any UAF before unloading.
    if (cancel_notify_fn_) {
      if (ip_notify_handle_) {
        cancel_notify_fn_(ip_notify_handle_);
        ip_notify_handle_ = nullptr;
      }
      if (route_notify_handle_) {
        cancel_notify_fn_(route_notify_handle_);
        route_notify_handle_ = nullptr;
      }
    }
    StopDebounceThreadLocked();
    CleanupPlatformLocked();
  }

  void CleanupPlatformLocked() {
    ip_notify_handle_ = nullptr;
    route_notify_handle_ = nullptr;
    cancel_notify_fn_ = nullptr;
    if (iphlpapi_mod_) {
      ::FreeLibrary(iphlpapi_mod_);
      iphlpapi_mod_ = nullptr;
    }
  }

  HMODULE iphlpapi_mod_ = nullptr;
  FnCancelMibChangeNotify2 cancel_notify_fn_ = nullptr;
  HANDLE ip_notify_handle_ = nullptr;
  HANDLE route_notify_handle_ = nullptr;

#elif defined(MINIRTC_NETMON_LINUX)
  static bool SetNonBlockCloexec(int fd) {
    const int flags = ::fcntl(fd, F_GETFL, 0);
    if (flags < 0 || ::fcntl(fd, F_SETFL, flags | O_NONBLOCK) != 0) {
      return false;
    }
    const int fd_flags = ::fcntl(fd, F_GETFD, 0);
    if (fd_flags < 0 || ::fcntl(fd, F_SETFD, fd_flags | FD_CLOEXEC) != 0) {
      return false;
    }
    return true;
  }

  void SignalWakePipe(char byte) {
    const int wfd = wake_pipe_write_fd_.load(std::memory_order_acquire);
    if (wfd >= 0) {
      const ssize_t n = ::write(wfd, &byte, 1);
      (void)n;
    }
  }

  bool StartPlatformLocked() {
    int pipe_fds[2] = {-1, -1};
    if (::pipe(pipe_fds) != 0) {
      return false;
    }
    if (!SetNonBlockCloexec(pipe_fds[0]) || !SetNonBlockCloexec(pipe_fds[1])) {
      ::close(pipe_fds[0]);
      ::close(pipe_fds[1]);
      return false;
    }

    int nl_fd = ::socket(AF_NETLINK, SOCK_RAW, NETLINK_ROUTE);
    if (nl_fd < 0) {
      ::close(pipe_fds[0]);
      ::close(pipe_fds[1]);
      return false;
    }
    if (!SetNonBlockCloexec(nl_fd)) {
      ::close(nl_fd);
      ::close(pipe_fds[0]);
      ::close(pipe_fds[1]);
      return false;
    }

    sockaddr_nl addr{};
    addr.nl_family = AF_NETLINK;
    addr.nl_groups = RTMGRP_IPV4_IFADDR | RTMGRP_IPV6_IFADDR |
                     RTMGRP_IPV4_ROUTE | RTMGRP_IPV6_ROUTE;
    if (::bind(nl_fd, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) !=
        0) {
      ::close(nl_fd);
      ::close(pipe_fds[0]);
      ::close(pipe_fds[1]);
      return false;
    }

    netlink_fd_ = nl_fd;
    wake_pipe_read_fd_ = pipe_fds[0];
    wake_pipe_write_fd_.store(pipe_fds[1], std::memory_order_release);
    worker_thread_ = std::thread([this]() { NetlinkWorkerLoop(); });
    return true;
  }

  void StopPlatformLocked() {
    SignalWakePipe('Q');
    if (worker_thread_.joinable()) {
      worker_thread_.join();
    }
    CleanupPlatformLocked();
  }

  void CleanupPlatformLocked() {
    if (netlink_fd_ >= 0) {
      ::close(netlink_fd_);
      netlink_fd_ = -1;
    }
    if (wake_pipe_read_fd_ >= 0) {
      ::close(wake_pipe_read_fd_);
      wake_pipe_read_fd_ = -1;
    }
    const int wfd = wake_pipe_write_fd_.exchange(-1, std::memory_order_acq_rel);
    if (wfd >= 0) {
      ::close(wfd);
    }
  }

  bool DrainNetlinkEvents() {
    bool relevant = false;
    alignas(nlmsghdr) char buf[8192];
    for (;;) {
      const ssize_t len = ::recv(netlink_fd_, buf, sizeof(buf), 0);
      if (len < 0) {
        if (errno == EINTR) continue;
        if (errno == ENOBUFS) {
          // Kernel queue overflow during heavy route churn still signals change.
          relevant = true;
          continue;
        }
        break;
      }
      if (len == 0) {
        break;
      }
      size_t remaining = static_cast<size_t>(len);
      for (const auto* nlh = reinterpret_cast<const nlmsghdr*>(buf);
           NLMSG_OK(nlh, remaining); nlh = NLMSG_NEXT(nlh, remaining)) {
        if (nlh->nlmsg_type == NLMSG_DONE) {
          break;
        }
        if (nlh->nlmsg_type == RTM_NEWADDR || nlh->nlmsg_type == RTM_DELADDR ||
            nlh->nlmsg_type == RTM_NEWROUTE ||
            nlh->nlmsg_type == RTM_DELROUTE) {
          relevant = true;
        }
      }
    }
    return relevant;
  }

  void NetlinkWorkerLoop() {
    using Clock = std::chrono::steady_clock;
    bool pending = false;
    Clock::time_point first_event{};
    Clock::time_point deadline{};
    const auto delay = std::chrono::milliseconds(debounce_ms_);
    const auto max_wait = std::chrono::milliseconds(debounce_ms_ * 3);

    auto arm_debounce = [&]() {
      const auto now = Clock::now();
      if (!pending) {
        pending = true;
        first_event = now;
      }
      const auto trailing = now + delay;
      const auto cap = first_event + max_wait;
      deadline = (trailing < cap) ? trailing : cap;
    };

    while (!stopping_.load(std::memory_order_acquire)) {
      int timeout_ms = -1;
      if (pending) {
        const auto now = Clock::now();
        if (now >= deadline) {
          pending = false;
          if (!stopping_.load(std::memory_order_acquire) && callback_) {
            callback_();
          }
          continue;
        }
        const auto rem = std::chrono::duration_cast<std::chrono::milliseconds>(
                             deadline - now)
                             .count();
        timeout_ms = (rem <= 0) ? 1 : static_cast<int>(rem);
      }

      pollfd fds[2]{};
      fds[0].fd = wake_pipe_read_fd_;
      fds[0].events = POLLIN;
      fds[1].fd = netlink_fd_;
      fds[1].events = POLLIN;

      const int ready = ::poll(fds, 2, timeout_ms);
      if (ready < 0) {
        if (errno == EINTR) continue;
        break;
      }
      if (stopping_.load(std::memory_order_acquire)) {
        break;
      }
      if (fds[0].revents & POLLIN) {
        char cmd_buf[32];
        bool quit = false;
        bool injected = false;
        for (;;) {
          const ssize_t n = ::read(wake_pipe_read_fd_, cmd_buf, sizeof(cmd_buf));
          if (n <= 0) break;
          for (ssize_t i = 0; i < n; ++i) {
            if (cmd_buf[i] == 'Q') {
              quit = true;
            } else if (cmd_buf[i] == 'E') {
              injected = true;
            }
          }
        }
        if (quit) {
          break;
        }
        if (injected) {
          arm_debounce();
        }
      }
      if (fds[1].revents & (POLLHUP | POLLNVAL)) {
        break;
      }
      if (fds[1].revents & (POLLIN | POLLERR)) {
        if (DrainNetlinkEvents()) {
          arm_debounce();
        }
      }
      if (pending && Clock::now() >= deadline) {
        pending = false;
        if (!stopping_.load(std::memory_order_acquire) && callback_) {
          callback_();
        }
      }
    }
  }

  int netlink_fd_ = -1;
  int wake_pipe_read_fd_ = -1;
  std::atomic<int> wake_pipe_write_fd_{-1};
  std::thread worker_thread_;

#else
  // Android / iOS: external MiniRtcNotifyNetworkChanged drives notifications.
  bool StartPlatformLocked() {
    (void)debounce_ms_;
    return false;
  }
  void StopPlatformLocked() {}
  void CleanupPlatformLocked() {}
#endif

  const int64_t debounce_ms_;
  std::mutex lifecycle_mutex_;
  std::atomic<bool> running_{false};
  std::atomic<bool> stopping_{true};
  Callback callback_;
};

}  // namespace minirtc

#undef MINIRTC_NETMON_MACOS
#undef MINIRTC_NETMON_WINDOWS
#undef MINIRTC_NETMON_LINUX

#endif  // _MINIRTC_NETWORK_CHANGE_MONITOR_H_
