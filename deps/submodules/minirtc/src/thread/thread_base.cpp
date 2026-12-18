#include "thread_base.h"

#include <algorithm>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#elif defined(__APPLE__)
#include <pthread.h>
#include <pthread/qos.h>
#elif defined(__linux__) || defined(__ANDROID__)
#include <cerrno>
#include <sys/resource.h>
#endif

namespace minirtc {
namespace {

void ApplyRealtimeThreadPriority() {
#if defined(__APPLE__)
  (void)pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
#elif defined(_WIN32)
  (void)SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
#elif defined(__linux__) || defined(__ANDROID__)
  const int saved_errno = errno;
  (void)setpriority(PRIO_PROCESS, 0, -8);
  errno = saved_errno;
#endif
}

}  // namespace

ThreadBase::ThreadBase()
    : running_(false),
      pause_(false),
      period_(std::chrono::milliseconds::max()),
      thread_name_("UnnamedThread") {}

ThreadBase::~ThreadBase() { Stop(); }

void ThreadBase::Start() {
  {
    std::lock_guard<std::mutex> lock(cv_mtx_);
    if (running_) {
      return;
    }
    running_ = true;
  }

  std::thread t(&ThreadBase::Run, this);
  thread_ = std::move(t);
}

void ThreadBase::Stop() {
  {
    std::lock_guard<std::mutex> lock(cv_mtx_);
    if (!running_) {
      return;
    }
    running_ = false;
  }

  cv_.notify_all();
  if (thread_.joinable()) {
    thread_.join();
  }
}

void ThreadBase::Pause() { pause_ = true; }

void ThreadBase::Resume() { pause_ = false; }

void ThreadBase::SetPeriod(std::chrono::milliseconds period) {
  std::lock_guard<std::mutex> lock(cv_mtx_);
  period_ = period;
}

void ThreadBase::SetThreadName(const std::string& name) {
  std::lock_guard<std::mutex> lock(cv_mtx_);
  thread_name_ = name;
}

void ThreadBase::SetHighPriority(bool high_priority) {
  high_priority_.store(high_priority, std::memory_order_release);
}

std::string ThreadBase::GetThreadName() {
  std::lock_guard<std::mutex> lock(cv_mtx_);
  return thread_name_;
}

void ThreadBase::RequestProcess(std::chrono::milliseconds delay) {
  const auto deadline = Clock::now() + delay;
  {
    std::lock_guard lock(cv_mtx_);
    if (requested_at_ <= deadline) return;
    requested_at_ = deadline;
  }
  cv_.notify_one();
}

void ThreadBase::Run() {
  if (high_priority_.load(std::memory_order_acquire)) {
    ApplyRealtimeThreadPriority();
  }
  std::unique_lock lock(cv_mtx_);
  while (running_) {
    if (period_ != std::chrono::milliseconds::max())
      requested_at_ = std::min(requested_at_, Clock::now() + period_);
    while (running_ && Clock::now() < requested_at_) {
      if (requested_at_ == Clock::time_point::max()) {
        cv_.wait(lock);
      } else {
        const auto deadline = requested_at_;
        cv_.wait_until(lock, deadline);
      }
    }
    if (!running_) break;
    requested_at_ = Clock::time_point::max();
    lock.unlock();
    Process();
    lock.lock();
  }
}
}  // namespace minirtc
