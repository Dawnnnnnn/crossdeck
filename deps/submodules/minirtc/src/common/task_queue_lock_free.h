/*
 * @Author: DI JUNKUN
 * @Date: 2025-06-04
 * Copyright (c) 2025 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _TASK_QUEUE_LOCK_FREE_H_
#define _TASK_QUEUE_LOCK_FREE_H_

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#if defined(_WIN32)
#include "rtc_base/win32.h"
#elif defined(__APPLE__)
#include <pthread.h>
#include <pthread/qos.h>
#elif defined(__linux__) || defined(__ANDROID__)
#include <cerrno>
#include <sys/resource.h>
#endif

#include "any_invocable.h"
#include "concurrentqueue.h"  // MoodyCamel's lock-free queue
#include "log.h"

namespace minirtc {

class TaskQueueLockFree {
 public:
  TaskQueueLockFree(std::string task_name, bool log_enabled = false,
                    size_t numThreads = 1, bool high_priority = false)
      : task_name_(std::move(task_name)),
        log_enabled_(log_enabled),
        high_priority_(high_priority),
        stop_flag_(false) {
    workers_.reserve(numThreads);
    for (size_t i = 0; i < numThreads; ++i) {
      workers_.emplace_back([this]() { this->WorkerThread(); });
    }
  }

  ~TaskQueueLockFree() { Stop(); }

  void PostTask(AnyInvocable<void()> task) {
    if (!task) {
      return;
    }

    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (stop_flag_.load(std::memory_order_relaxed)) {
        return;
      }

      TaskItem item;
      item.enqueue_time = std::chrono::steady_clock::now();
      item.task = std::move(task);
      task_queue_.enqueue(std::move(item));
      pending_tasks_.fetch_add(1, std::memory_order_release);
    }

    cond_var_.notify_one();
  }

  void Stop() {
    std::vector<std::thread> workers_to_join;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (stop_flag_.load(std::memory_order_relaxed)) {
        return;
      }
      stop_flag_.store(true, std::memory_order_release);
      workers_to_join.swap(workers_);
      cond_var_.notify_all();
    }

    for (std::thread& worker : workers_to_join) {
      if (worker.joinable()) {
        worker.join();
      }
    }

    // Drain any queued closures so captured frames or native handles are
    // destroyed before Stop() returns.
    TaskItem leftover;
    while (task_queue_.try_dequeue(leftover)) {
      leftover.task = nullptr;
    }
    pending_tasks_.store(0, std::memory_order_release);
  }

  int PendingTasks() const {
    return pending_tasks_.load(std::memory_order_acquire);
  }

  long long CurrentTaskQueueDelayMs() const { return tls_current_delay_ms_; }
  long long LastQueueDelayMs() const {
    return last_delay_ms_.load(std::memory_order_acquire);
  }
  long long MaxQueueDelayMs() const {
    return max_delay_ms_.load(std::memory_order_acquire);
  }
  double AvgQueueDelayMs() const {
    return avg_delay_ms_.load(std::memory_order_acquire);
  }

 private:
  struct TaskItem {
    std::chrono::steady_clock::time_point enqueue_time;
    AnyInvocable<void()> task;
  };

  static void ApplyRealtimeThreadPriority() {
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

  void WorkerThread() {
    if (high_priority_) {
      ApplyRealtimeThreadPriority();
    }
    TaskItem item;
    while (true) {
      while (!stop_flag_.load(std::memory_order_acquire) &&
             task_queue_.try_dequeue(item)) {
        // A successful dequeue must always reduce the pending count.
        pending_tasks_.fetch_sub(1, std::memory_order_acq_rel);

        if (!item.task) {
          LOG_ERROR("[TaskQueue: {}] Dequeued empty task", task_name_);
          continue;
        }

        auto now = std::chrono::steady_clock::now();
        auto delay_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                            now - item.enqueue_time)
                            .count();
        tls_current_delay_ms_ = delay_ms;
        last_delay_ms_.store(delay_ms, std::memory_order_release);
        long long prev_max = max_delay_ms_.load(std::memory_order_relaxed);
        if (delay_ms > prev_max) {
          max_delay_ms_.store(delay_ms, std::memory_order_relaxed);
        }
        double prev_avg = avg_delay_ms_.load(std::memory_order_relaxed);
        if (prev_avg == 0.0) {
          avg_delay_ms_.store(static_cast<double>(delay_ms),
                              std::memory_order_relaxed);
        } else {
          double updated = prev_avg * 0.9 + static_cast<double>(delay_ms) * 0.1;
          avg_delay_ms_.store(updated, std::memory_order_relaxed);
        }

        if (log_enabled_) {
          auto start = std::chrono::steady_clock::now();
          try {
            item.task();
          } catch (const std::exception& e) {
            LOG_ERROR("[TaskQueue: {}] Task threw exception: {}", task_name_,
                      e.what());
          } catch (...) {
            LOG_ERROR("[TaskQueue: {}] Task threw unknown exception",
                      task_name_);
          }
          auto end = std::chrono::steady_clock::now();
          auto duration = std::chrono::duration_cast<std::chrono::milliseconds>(
              end - start);
          LOG_INFO("[TaskQueue: {}] Task executed in {} ms", task_name_,
                   duration.count());
        } else {
          try {
            item.task();
          } catch (const std::exception& e) {
            LOG_ERROR("[TaskQueue: {}] Task threw exception: {}", task_name_,
                      e.what());
          } catch (...) {
            LOG_ERROR("[TaskQueue: {}] Task threw unknown exception",
                      task_name_);
          }
        }
        // Release captured resources immediately rather than retaining them
        // while the worker thread sleeps waiting for the next task.
        item.task = nullptr;
      }

      std::unique_lock<std::mutex> lock(mutex_);
      cond_var_.wait(lock, [this] {
        return stop_flag_.load(std::memory_order_acquire) ||
               pending_tasks_.load(std::memory_order_acquire) > 0;
      });

      if (stop_flag_.load(std::memory_order_acquire)) {
        break;
      }
    }
  }

 private:
  std::string task_name_;
  bool log_enabled_;
  bool high_priority_ = false;

  std::atomic<bool> stop_flag_{false};
  std::atomic<int> pending_tasks_{0};
  moodycamel::ConcurrentQueue<TaskItem> task_queue_;
  std::vector<std::thread> workers_;

  std::mutex mutex_;
  std::condition_variable cond_var_;

  inline static thread_local long long tls_current_delay_ms_ = 0;
  std::atomic<long long> last_delay_ms_{0};
  std::atomic<long long> max_delay_ms_{0};
  std::atomic<double> avg_delay_ms_{0.0};
};
}  // namespace minirtc

#endif