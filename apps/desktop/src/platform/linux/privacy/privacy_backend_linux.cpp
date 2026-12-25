/*
 * @Author: DI JUNKUN
 * @Date: 2026-09-13
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _PRIVACY_BACKEND_LINUX_H_
#define _PRIVACY_BACKEND_LINUX_H_

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <thread>

#include "privacy_backend.h"
#include "privacy_guard.h"

extern char** environ;

namespace crossdesk {
namespace {
using Clock = std::chrono::steady_clock;

// Async-signal-safe descriptor cleanup after fork() so third-party sockets or
// files lacking FD_CLOEXEC are never inherited by the privacy guard process.
struct LinuxDirent64 {
  uint64_t d_ino;
  int64_t d_off;
  unsigned short d_reclen;
  unsigned char d_type;
  char d_name[];
};

bool ParseNonNegativeFd(const char* name, int& out_fd) noexcept {
  if (!name || !*name) return false;
  int value = 0;
  for (const char* p = name; *p; ++p) {
    if (*p < '0' || *p > '9') return false;
    if (value > 10000000) return false;
    value = value * 10 + (*p - '0');
  }
  out_fd = value;
  return true;
}

void CloseInheritedDescriptorsAfterFork(int keep_fd) noexcept {
  const int dir_fd = open("/proc/self/fd", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (dir_fd >= 0) {
    alignas(8) char buffer[4096];
    for (;;) {
      const long bytes =
          syscall(SYS_getdents64, dir_fd, buffer, sizeof(buffer));
      if (bytes <= 0) break;
      long offset = 0;
      while (offset < bytes) {
        const auto* entry =
            reinterpret_cast<const LinuxDirent64*>(buffer + offset);
        if (entry->d_reclen == 0) break;
        int fd = -1;
        if (ParseNonNegativeFd(entry->d_name, fd) && fd > STDERR_FILENO &&
            fd != keep_fd && fd != dir_fd) {
          close(fd);
        }
        offset += entry->d_reclen;
      }
    }
    close(dir_fd);
    return;
  }

  long max_fd = sysconf(_SC_OPEN_MAX);
  if (max_fd < 0 || max_fd > 65536) max_fd = 65536;
  for (int fd = STDERR_FILENO + 1; fd < static_cast<int>(max_fd); ++fd) {
    if (fd != keep_fd) close(fd);
  }
}

class LinuxPrivacyBackend final : public PrivacyBackend {
 public:
  LinuxPrivacyBackend() : wake_(eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK)) {}
  ~LinuxPrivacyBackend() override {
    // EOF also recovers after a crash, SIGKILL, or a normal shutdown. Never
    // terminate the guard: it must finish restoring the saved display ramps.
    if (socket_ >= 0) close(socket_);
    if (wake_ >= 0) close(wake_);
    if (child_ > 0) {
      const pid_t child = child_;
      std::thread([child] {
        while (waitpid(child, nullptr, 0) < 0 && errno == EINTR) {
        }
      }).detach();
    }
  }

  PrivacyCapabilities Query() override { return QueryForMode(prefer_display_off_); }

  PrivacyCapabilities QueryForMode(bool display_off) override {
    if (wake_ < 0)
      return {false, false, "Cannot create Linux privacy wake event"};
    if (!StartGuard()) return {false, false, failure_};
    // Drain any queued replies before issuing a mode-switched query so an
    // older reply cannot prematurely satisfy the new query.
    ReadReplies();
    if (socket_ < 0) return {false, false, failure_};
    if (prefer_display_off_ != display_off) {
      discovered_ = false;
    }
    prefer_display_off_ = display_off;
    if (!Send(display_off ? LinuxPrivacyCommand::query_display_off
                          : LinuxPrivacyCommand::query_overlay)) {
      return {false, false, failure_};
    }
    // The first query also serves automatic privacy on the first connection.
    // Bound process startup so an unavailable helper cannot stall the GUI.
    ReadReplies();
    const auto deadline = Clock::now() + std::chrono::seconds(1);
    while (socket_ >= 0 && !discovered_) {
      const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
          deadline - Clock::now()).count();
      pollfd fd{socket_, POLLIN, 0};
      if (remaining <= 0 || poll(&fd, 1, static_cast<int>(remaining)) <= 0)
        return {false, false, "Checking Linux privacy support"};
      ReadReplies();
    }
    return {reply_.supported, reply_.input_supported,
            reply_.capability_reason[0] ? reply_.capability_reason
                                        : "Checking Linux privacy support"};
  }

  bool Enable(bool block_input, const PrivacyScreenText& text,
              std::string& error) override {
    failure_.clear();
    emergency_ = false;
    prefer_display_off_ = text.display_off;
    if (socket_ >= 0 &&
        !Send(text.display_off ? LinuxPrivacyCommand::prefer_display_off
                               : LinuxPrivacyCommand::prefer_overlay)) {
      error = failure_;
      return false;
    }
    UpdateText(text);
    if (!failure_.empty()) { error = failure_; return false; }
    const auto command = block_input ? LinuxPrivacyCommand::enable_blocking
                                     : LinuxPrivacyCommand::enable;
    if (!Send(command)) {
      error = failure_;
      return false;
    }
    engaged_ = true;
    ++generation_;
    last_reply_ = Clock::now();
    recovered_ = false;
    fallback_recovery_attempts_ = 0;
    next_fallback_retry_ = {};
    reply_.active = false;
    return true;
  }

  void UpdateText(const PrivacyScreenText& text) override {
    if (socket_ >= 0 && !Send(text.allow_local_unlock ? LinuxPrivacyCommand::allow_local_unlock
                                                    : LinuxPrivacyCommand::forbid_local_unlock))
      failure_ = "Cannot update the local privacy unlock setting";
  }
  void Recover() override {
    ReadReplies();
    if (recovered_) {
      failure_.clear();
      fallback_recovery_attempts_ = 0;
      next_fallback_retry_ = {};
      return;
    }
    if (recovering_) return;
    if (socket_ >= 0) {
      if (Send(LinuxPrivacyCommand::recover)) recovering_ = true;
      return;
    }

    // The guard died before restoring the saved gamma ramps. Reap the old
    // child and launch a replacement guard to reset any all-black CRTCs to
    // linear gamma so the display is never left permanently black in a 40Hz
    // recovery livelock.
    constexpr int kMaxFallbackRecoveryAttempts = 3;
    const auto now = Clock::now();
    if (next_fallback_retry_ != Clock::time_point{} &&
        now < next_fallback_retry_) {
      return;
    }
    if (!ReapChildForRecovery()) {
      next_fallback_retry_ = now + std::chrono::milliseconds(50);
      return;
    }
    if (fallback_recovery_attempts_ >= kMaxFallbackRecoveryAttempts) {
      engaged_ = false;
      recovering_ = false;
      recovered_ = true;
      if (failure_.empty()) {
        failure_ =
            "Linux privacy guard disconnected and fallback gamma recovery "
            "exhausted retries";
      }
      return;
    }
    ++fallback_recovery_attempts_;
    next_fallback_retry_ = now + std::chrono::milliseconds(250);
    if (StartGuard() && Send(LinuxPrivacyCommand::reset_linear_gamma)) {
      recovering_ = true;
      return;
    }
    if (fallback_recovery_attempts_ >= kMaxFallbackRecoveryAttempts) {
      engaged_ = false;
      recovering_ = false;
      recovered_ = true;
    }
  }
  bool IsRecovered() const override { return recovered_; }
  bool RecoveryPending() const override { return recovering_; }

  PrivacyHealth Poll() override {
    ReadReplies();
    if (engaged_ && Clock::now() - last_reply_ > std::chrono::seconds(1))
      failure_ = "Linux privacy guard stopped responding";
    if (engaged_ &&
        Clock::now() - last_heartbeat_ >= std::chrono::milliseconds(100)) {
      Send(LinuxPrivacyCommand::heartbeat);
      last_heartbeat_ = Clock::now();
    }
    const bool emergency = emergency_;
    emergency_ = false;
    return {failure_, emergency, reply_.active};
  }

  void WaitForEvents(unsigned timeout_ms) override {
    pollfd fds[] = {{wake_, POLLIN, 0}, {socket_, POLLIN, 0}};
    poll(fds, 2, static_cast<int>(timeout_ms));
    uint64_t value;
    if (fds[0].revents & POLLIN) {
      while (read(wake_, &value, sizeof(value)) == sizeof(value)) {
      }
    }
  }
  void Wake() override {
    const uint64_t value = 1;
    if (wake_ >= 0) {
      const auto ignored = write(wake_, &value, sizeof(value));
      (void)ignored;
    }
  }

 private:
  bool StartGuard() {
    if (socket_ >= 0) return true;
    if (child_ > 0) {
      const auto result = waitpid(child_, nullptr, WNOHANG);
      if (result == 0) return false;
      child_ = -1;
    }
    int sockets[2];
    if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0,
                   sockets) != 0) {
      failure_ = "Cannot create Linux privacy guard socket";
      return false;
    }
    char executable[] = "/proc/self/exe";
    char* args[] = {executable,
                    const_cast<char*>(kLinuxPrivacyGuardArgument), nullptr};
    const pid_t pid = fork();
    if (pid < 0) {
      const int err = errno;
      close(sockets[0]);
      close(sockets[1]);
      child_ = -1;
      failure_ = std::string("Cannot start Linux privacy guard: ") +
                 std::strerror(err);
      return false;
    }
    if (pid == 0) {
      close(sockets[0]);
      if (sockets[1] != kLinuxPrivacyGuardSocket) {
        if (dup2(sockets[1], kLinuxPrivacyGuardSocket) < 0) _exit(127);
        close(sockets[1]);
      } else {
        if (fcntl(kLinuxPrivacyGuardSocket, F_SETFD, 0) < 0) _exit(127);
      }
      CloseInheritedDescriptorsAfterFork(kLinuxPrivacyGuardSocket);
      execve(executable, args, environ);
      _exit(127);
    }
    child_ = pid;
    close(sockets[1]);
    socket_ = sockets[0];
    reply_ = {};
    discovered_ = false;
    generation_ = 0;
    failure_.clear();
    return true;
  }

  bool ReapChildForRecovery() {
    if (child_ <= 0) return true;
    const pid_t result = waitpid(child_, nullptr, WNOHANG);
    if (result == child_ || (result < 0 && errno == ECHILD)) {
      child_ = -1;
      return true;
    }
    if (result == 0) {
      if (lost_guard_at_ != Clock::time_point{} &&
          Clock::now() - lost_guard_at_ < std::chrono::milliseconds(300)) {
        return false;
      }
      kill(child_, SIGKILL);
      while (waitpid(child_, nullptr, 0) < 0 && errno == EINTR) {
      }
      child_ = -1;
      return true;
    }
    return false;
  }

  void LostGuard() {
    if (socket_ >= 0) close(socket_);
    socket_ = -1;
    reply_ = {};
    recovering_ = false;
    lost_guard_at_ = Clock::now();
    failure_ =
        "Linux privacy guard disconnected; local protection is unavailable";
    // Do not claim successful recovery after an unexpected guard failure.
    // A normal guard reports restoration before closing its socket.
  }
  bool Send(LinuxPrivacyCommand command) {
    if (socket_ < 0) return false;
    if (send(socket_, &command, sizeof(command), MSG_NOSIGNAL) ==
        sizeof(command))
      return true;
    if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) LostGuard();
    return false;
  }
  void ReadReplies() {
    if (socket_ < 0) return;
    for (;;) {
      LinuxPrivacyReply next;
      const auto bytes = recv(socket_, &next, sizeof(next), 0);
      if (bytes < 0 &&
          (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR))
        return;
      if (bytes != sizeof(next)) {
        LostGuard();
        return;
      }
      next.capability_reason[sizeof(next.capability_reason) - 1] = '\0';
      next.failure[sizeof(next.failure) - 1] = '\0';
      discovered_ = true;
      // Ignore queued capability/heartbeat replies from before this enable.
      // A matching generation can also acknowledge watchdog-driven recovery.
      if (next.generation != generation_) continue;
      reply_ = next;
      last_reply_ = Clock::now();
      emergency_ = emergency_ || next.emergency;
      if (next.failure[0]) failure_ = next.failure;
      recovered_ = next.recovered;
      if (next.recovered) {
        recovering_ = false;
        engaged_ = false;
        fallback_recovery_attempts_ = 0;
        next_fallback_retry_ = {};
      }
    }
  }

  int wake_ = -1;
  int socket_ = -1;
  pid_t child_ = -1;
  LinuxPrivacyReply reply_;
  uint64_t generation_ = 0;
  bool engaged_ = false;
  bool discovered_ = false;
  bool recovering_ = false;
  bool recovered_ = true;
  bool emergency_ = false;
  bool prefer_display_off_ = false;
  int fallback_recovery_attempts_ = 0;
  std::string failure_;
  Clock::time_point last_heartbeat_{};
  Clock::time_point last_reply_{};
  Clock::time_point lost_guard_at_{};
  Clock::time_point next_fallback_retry_{};
};
}  // namespace

std::unique_ptr<PrivacyBackend> CreateLinuxPrivacyBackend() {
  return std::make_unique<LinuxPrivacyBackend>();
}
}  // namespace crossdesk

#endif
