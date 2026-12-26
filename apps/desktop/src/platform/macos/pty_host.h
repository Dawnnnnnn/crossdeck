/*
 * Copyright (c) 2026 CrossDeck Contributors, All Rights Reserved.
 */

#ifndef _MACOS_PTY_HOST_H_
#define _MACOS_PTY_HOST_H_

#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif

#if defined(__APPLE__) && !TARGET_OS_IPHONE

#include <crt_externs.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pwd.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace crossdesk::pty_host {

#ifndef _CROSSDESK_PTY_HOST_COMMON_TYPES_
#define _CROSSDESK_PTY_HOST_COMMON_TYPES_

struct PtyOpenOptions {
  std::string shell;
  std::string cwd;
  std::string term = "xterm-256color";
  uint16_t cols = 80;
  uint16_t rows = 24;
  bool login = true;
};

struct ExecOptions {
  std::string command;
  std::vector<std::string> args;
  std::string shell;
  std::string cwd;
  uint32_t timeout_sec = 0;
};

struct ResolvedShell {
  std::string name;
  std::string path;
};

struct ExitResult {
  int exit_code = 0;
  std::string signal;
  bool timed_out = false;
};

struct Callbacks {
  std::function<void(const char* data, std::size_t size, bool eof)> on_stdout;
  std::function<void(const char* data, std::size_t size, bool eof)> on_stderr;
  std::function<void(const ExitResult& result)> on_exit;
};

#endif  // _CROSSDESK_PTY_HOST_COMMON_TYPES_

namespace detail {

inline bool IsExecutableRegularFile(const std::string& path) {
  if (path.empty()) return false;
  struct stat st {};
  if (::stat(path.c_str(), &st) != 0) return false;
  if (!S_ISREG(st.st_mode)) return false;
  return ::access(path.c_str(), X_OK) == 0;
}

inline std::string BasenameOf(std::string_view path) {
  const auto slash = path.find_last_of('/');
  if (slash == std::string_view::npos) return std::string(path);
  return std::string(path.substr(slash + 1));
}

inline std::string LowerAscii(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  for (unsigned char ch : text) {
    out.push_back(static_cast<char>(std::tolower(ch)));
  }
  return out;
}

inline void SetCloExec(int fd) noexcept {
  if (fd < 0) return;
  const int flags = ::fcntl(fd, F_GETFD);
  if (flags >= 0) {
    (void)::fcntl(fd, F_SETFD, flags | FD_CLOEXEC);
  }
}

inline void SetNonBlocking(int fd) noexcept {
  if (fd < 0) return;
  const int flags = ::fcntl(fd, F_GETFL);
  if (flags >= 0) {
    (void)::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
  }
}

inline std::string SignalNumberToName(int sig) {
  switch (sig) {
    case SIGHUP:
      return "SIGHUP";
    case SIGINT:
      return "SIGINT";
    case SIGQUIT:
      return "SIGQUIT";
    case SIGKILL:
      return "SIGKILL";
    case SIGTERM:
      return "SIGTERM";
    case SIGPIPE:
      return "SIGPIPE";
    case SIGSEGV:
      return "SIGSEGV";
    case SIGABRT:
      return "SIGABRT";
    default:
      return "SIG" + std::to_string(sig);
  }
}

inline int ParseSignalNumber(std::string_view name) noexcept {
  if (name == "SIGINT") return SIGINT;
  if (name == "SIGTERM") return SIGTERM;
  if (name == "SIGHUP") return SIGHUP;
  if (name == "SIGKILL") return SIGKILL;
  if (name == "SIGQUIT") return SIGQUIT;
  return 0;
}

inline void QueryPasswdDefaults(std::string* out_shell, std::string* out_home) {
  long buf_size = ::sysconf(_SC_GETPW_R_SIZE_MAX);
  if (buf_size < 1024 || buf_size > 65536) buf_size = 4096;
  std::vector<char> buf(static_cast<std::size_t>(buf_size));
  struct passwd pwd {};
  struct passwd* result = nullptr;
  if (::getpwuid_r(::getuid(), &pwd, buf.data(), buf.size(), &result) == 0 &&
      result != nullptr) {
    if (out_shell && result->pw_shell && *result->pw_shell) {
      *out_shell = result->pw_shell;
    }
    if (out_home && result->pw_dir && *result->pw_dir) {
      *out_home = result->pw_dir;
    }
  }
}

inline std::string ThreadSafePtsName(int master_fd) {
  static std::mutex ptsname_mutex;
  std::lock_guard lock(ptsname_mutex);
  const char* name = ::ptsname(master_fd);
  return name ? std::string(name) : std::string{};
}

inline bool WriteAllFd(int fd, const char* data, std::size_t size) {
  std::size_t written = 0;
  while (written < size) {
    const ssize_t n = ::write(fd, data + written, size - written);
    if (n > 0) {
      written += static_cast<std::size_t>(n);
      continue;
    }
    if (n < 0 && errno == EINTR) continue;
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
      struct pollfd pfd {};
      pfd.fd = fd;
      pfd.events = POLLOUT;
      const int pr = ::poll(&pfd, 1, 200);
      if (pr > 0) continue;
    }
    return false;
  }
  return true;
}

inline void CloseExtraFdsInChild(int keep_fd) noexcept {
  long max_fd = ::sysconf(_SC_OPEN_MAX);
  if (max_fd < 64 || max_fd > 4096) max_fd = 1024;
  for (int fd = 3; fd < static_cast<int>(max_fd); ++fd) {
    if (fd != keep_fd) {
      ::close(fd);
    }
  }
}

inline void KillSessionProcesses(pid_t session_id, int sig) noexcept {
  if (session_id <= 1) return;
  (void)::kill(-session_id, sig);
  const pid_t self_pid = ::getpid();
  int mib[3] = {CTL_KERN, KERN_PROC, KERN_PROC_ALL};
  std::size_t bytes = 0;
  if (::sysctl(mib, 3, nullptr, &bytes, nullptr, 0) != 0 || bytes == 0) {
    return;
  }
  std::vector<struct kinfo_proc> procs(bytes / sizeof(struct kinfo_proc) + 16);
  bytes = procs.size() * sizeof(struct kinfo_proc);
  if (::sysctl(mib, 3, procs.data(), &bytes, nullptr, 0) != 0) {
    return;
  }
  const std::size_t count = bytes / sizeof(struct kinfo_proc);
  for (std::size_t i = 0; i < count; ++i) {
    const pid_t p = procs[i].kp_proc.p_pid;
    if (p <= 1 || p == self_pid) continue;
    if (::getsid(p) == session_id) {
      (void)::kill(p, sig);
    }
  }
}

}  // namespace detail

inline bool IsRunningAsLocalSystem() noexcept { return false; }

inline const char* HostPlatformName() noexcept { return "macos"; }

inline ResolvedShell DetectDefaultShell() {
  if (const char* env_shell = std::getenv("SHELL");
      env_shell && *env_shell && detail::IsExecutableRegularFile(env_shell)) {
    return {detail::BasenameOf(env_shell), env_shell};
  }
  std::string pw_shell;
  detail::QueryPasswdDefaults(&pw_shell, nullptr);
  if (!pw_shell.empty() && detail::IsExecutableRegularFile(pw_shell)) {
    return {detail::BasenameOf(pw_shell), pw_shell};
  }
  for (const char* candidate : {"/bin/zsh", "/bin/bash", "/bin/sh"}) {
    if (detail::IsExecutableRegularFile(candidate)) {
      return {detail::BasenameOf(candidate), candidate};
    }
  }
  return {"sh", "/bin/sh"};
}

inline std::optional<ResolvedShell> ResolveRequestedShell(
    std::string_view requested) {
  if (requested.empty()) {
    return DetectDefaultShell();
  }
  if (requested.find("..") != std::string_view::npos) {
    return std::nullopt;
  }
  const std::string lower = detail::LowerAscii(requested);
  if (lower == "zsh") {
    for (const char* p :
         {"/bin/zsh", "/opt/homebrew/bin/zsh", "/usr/local/bin/zsh"}) {
      if (detail::IsExecutableRegularFile(p)) return ResolvedShell{"zsh", p};
    }
    return std::nullopt;
  }
  if (lower == "bash") {
    for (const char* p :
         {"/opt/homebrew/bin/bash", "/usr/local/bin/bash", "/bin/bash"}) {
      if (detail::IsExecutableRegularFile(p)) return ResolvedShell{"bash", p};
    }
    return std::nullopt;
  }
  if (lower == "sh") {
    if (detail::IsExecutableRegularFile("/bin/sh")) {
      return ResolvedShell{"sh", "/bin/sh"};
    }
    return std::nullopt;
  }
  if (lower == "fish") {
    for (const char* p :
         {"/opt/homebrew/bin/fish", "/usr/local/bin/fish", "/usr/bin/fish"}) {
      if (detail::IsExecutableRegularFile(p)) return ResolvedShell{"fish", p};
    }
    return std::nullopt;
  }
  if (!requested.empty() && requested.front() == '/') {
    const std::string path(requested);
    if (detail::IsExecutableRegularFile(path)) {
      return ResolvedShell{detail::BasenameOf(path), path};
    }
  }
  return std::nullopt;
}

class NativeShellProcess {
 public:
  NativeShellProcess() = default;
  ~NativeShellProcess() { Terminate("destroyed"); }

  NativeShellProcess(const NativeShellProcess&) = delete;
  NativeShellProcess& operator=(const NativeShellProcess&) = delete;

  bool StartPty(const PtyOpenOptions& options, Callbacks callbacks,
                ResolvedShell* resolved_out, uint32_t* pid_out,
                std::string* error_code_out, std::string* error_msg_out) {
    auto resolved = ResolveRequestedShell(options.shell);
    if (!resolved) {
      SetError(error_code_out, error_msg_out, "spawn_failed",
               "Requested shell is not available on this host");
      return false;
    }
    if (!options.cwd.empty()) {
      std::error_code ec;
      if (!std::filesystem::is_directory(options.cwd, ec)) {
        SetError(error_code_out, error_msg_out, "spawn_failed",
                 "Requested working directory does not exist");
        return false;
      }
    }

    int master_fd = ::posix_openpt(O_RDWR | O_NOCTTY);
    if (master_fd < 0) {
      SetError(error_code_out, error_msg_out, "spawn_failed",
               "posix_openpt failed");
      return false;
    }
    detail::SetCloExec(master_fd);
    if (::grantpt(master_fd) != 0 || ::unlockpt(master_fd) != 0) {
      ::close(master_fd);
      SetError(error_code_out, error_msg_out, "spawn_failed",
               "grantpt/unlockpt failed");
      return false;
    }
    const std::string slave_name = detail::ThreadSafePtsName(master_fd);
    if (slave_name.empty()) {
      ::close(master_fd);
      SetError(error_code_out, error_msg_out, "spawn_failed", "ptsname failed");
      return false;
    }

    struct winsize ws {};
    ws.ws_col = options.cols;
    ws.ws_row = options.rows;
    (void)::ioctl(master_fd, TIOCSWINSZ, &ws);

    int err_pipe[2] = {-1, -1};
    int wake_pipe[2] = {-1, -1};
    if (::pipe(err_pipe) != 0 || ::pipe(wake_pipe) != 0) {
      ::close(master_fd);
      if (err_pipe[0] >= 0) ::close(err_pipe[0]);
      if (err_pipe[1] >= 0) ::close(err_pipe[1]);
      if (wake_pipe[0] >= 0) ::close(wake_pipe[0]);
      if (wake_pipe[1] >= 0) ::close(wake_pipe[1]);
      SetError(error_code_out, error_msg_out, "spawn_failed",
               "pipe creation failed");
      return false;
    }
    detail::SetCloExec(err_pipe[0]);
    detail::SetCloExec(err_pipe[1]);
    detail::SetCloExec(wake_pipe[0]);
    detail::SetCloExec(wake_pipe[1]);
    detail::SetNonBlocking(wake_pipe[0]);
    detail::SetNonBlocking(wake_pipe[1]);

    std::string home_dir;
    if (const char* env_home = std::getenv("HOME"); env_home && *env_home) {
      home_dir = env_home;
    } else {
      detail::QueryPasswdDefaults(nullptr, &home_dir);
    }
    const std::string target_cwd =
        !options.cwd.empty() ? options.cwd : home_dir;
    const std::string term_val =
        options.term.empty() ? std::string("xterm-256color") : options.term;
    const std::string argv0 =
        options.login ? ("-" + resolved->name) : resolved->name;

    // Pre-build argv and merged envp BEFORE fork() so the child stays strictly
    // async-signal-safe (zero heap allocation / setenv after fork() in a
    // multithreaded macOS GUI process).
    std::vector<char> arg0_buf(argv0.begin(), argv0.end());
    arg0_buf.push_back('\0');
    char* const exec_argv[] = {arg0_buf.data(), nullptr};

    std::vector<std::string> env_storage;
    bool has_home = false;
    char** raw_environ = *_NSGetEnviron();
    if (raw_environ != nullptr) {
      for (char** ep = raw_environ; *ep != nullptr; ++ep) {
        const std::string_view kv(*ep);
        const std::size_t eq = kv.find('=');
        const std::string_view key =
            (eq == std::string_view::npos) ? kv : kv.substr(0, eq);
        if (key == "TERM" || key == "COLORTERM" || key == "SHELL") {
          continue;
        }
        if (key == "HOME") {
          has_home = true;
        }
        env_storage.emplace_back(*ep);
      }
    }
    env_storage.push_back("TERM=" + term_val);
    env_storage.push_back("COLORTERM=truecolor");
    env_storage.push_back("SHELL=" + resolved->path);
    if (!has_home && !home_dir.empty()) {
      env_storage.push_back("HOME=" + home_dir);
    }
    std::vector<char*> envp;
    envp.reserve(env_storage.size() + 1);
    for (auto& kv : env_storage) {
      envp.push_back(kv.data());
    }
    envp.push_back(nullptr);

    const pid_t child = ::fork();
    if (child < 0) {
      ::close(master_fd);
      ::close(err_pipe[0]);
      ::close(err_pipe[1]);
      ::close(wake_pipe[0]);
      ::close(wake_pipe[1]);
      SetError(error_code_out, error_msg_out, "spawn_failed", "fork failed");
      return false;
    }

    if (child == 0) {
      ::close(err_pipe[0]);
      ::close(wake_pipe[0]);
      ::close(wake_pipe[1]);
      ::close(master_fd);

      sigset_t empty_mask;
      sigemptyset(&empty_mask);
      ::sigprocmask(SIG_SETMASK, &empty_mask, nullptr);
      for (int sig : {SIGHUP, SIGINT, SIGQUIT, SIGPIPE, SIGTERM, SIGTSTP,
                      SIGTTIN, SIGTTOU, SIGCHLD}) {
        ::signal(sig, SIG_DFL);
      }

      if (::setsid() < 0) {
        const int e = errno;
        (void)::write(err_pipe[1], &e, sizeof(e));
        ::_exit(126);
      }

      const int slave_fd = ::open(slave_name.c_str(), O_RDWR);
      if (slave_fd < 0) {
        const int e = errno;
        (void)::write(err_pipe[1], &e, sizeof(e));
        ::_exit(126);
      }
      (void)::ioctl(slave_fd, TIOCSCTTY, 0);
      (void)::ioctl(slave_fd, TIOCSWINSZ, &ws);

      if (::dup2(slave_fd, STDIN_FILENO) < 0 ||
          ::dup2(slave_fd, STDOUT_FILENO) < 0 ||
          ::dup2(slave_fd, STDERR_FILENO) < 0) {
        const int e = errno;
        (void)::write(err_pipe[1], &e, sizeof(e));
        ::_exit(126);
      }
      if (slave_fd > STDERR_FILENO) ::close(slave_fd);
      detail::CloseExtraFdsInChild(err_pipe[1]);

      if (!target_cwd.empty() && ::chdir(target_cwd.c_str()) != 0) {
        if (!options.cwd.empty()) {
          const int e = errno;
          (void)::write(err_pipe[1], &e, sizeof(e));
          ::_exit(126);
        }
      }

      ::execve(resolved->path.c_str(), exec_argv, envp.data());
      const int e = errno;
      (void)::write(err_pipe[1], &e, sizeof(e));
      ::_exit(127);
    }

    ::close(err_pipe[1]);
    int child_errno = 0;
    const ssize_t err_n = ::read(err_pipe[0], &child_errno, sizeof(child_errno));
    ::close(err_pipe[0]);
    if (err_n > 0) {
      ::close(master_fd);
      ::close(wake_pipe[0]);
      ::close(wake_pipe[1]);
      int status = 0;
      (void)::waitpid(child, &status, 0);
      SetError(error_code_out, error_msg_out, "spawn_failed",
               std::string("Shell exec failed: ") + std::strerror(child_errno));
      return false;
    }

    detail::SetNonBlocking(master_fd);
    {
      std::lock_guard lock(fd_mutex_);
      is_pty_ = true;
      child_pid_ = child;
      master_fd_ = master_fd;
      wake_read_fd_ = wake_pipe[0];
      wake_write_fd_ = wake_pipe[1];
      running_.store(true, std::memory_order_release);
      terminated_.store(false, std::memory_order_release);
    }
    callbacks_ = std::move(callbacks);
    if (resolved_out) *resolved_out = *resolved;
    if (pid_out) *pid_out = static_cast<uint32_t>(child);

    worker_ = std::thread([this]() { RunPtyLoop(); });
    return true;
  }

  bool StartExec(const ExecOptions& options, Callbacks callbacks,
                 ResolvedShell* resolved_out, uint32_t* pid_out,
                 std::string* error_code_out, std::string* error_msg_out) {
    if (options.command.empty()) {
      SetError(error_code_out, error_msg_out, "invalid_request",
               "Command must not be empty");
      return false;
    }
    auto resolved = ResolveRequestedShell(options.shell);
    if (!resolved) {
      SetError(error_code_out, error_msg_out, "spawn_failed",
               "Requested shell is not available on this host");
      return false;
    }
    if (!options.cwd.empty()) {
      std::error_code ec;
      if (!std::filesystem::is_directory(options.cwd, ec)) {
        SetError(error_code_out, error_msg_out, "spawn_failed",
                 "Requested working directory does not exist");
        return false;
      }
    }

    int stdin_pipe[2] = {-1, -1};
    int stdout_pipe[2] = {-1, -1};
    int stderr_pipe[2] = {-1, -1};
    int err_pipe[2] = {-1, -1};
    int wake_pipe[2] = {-1, -1};
    auto close_all_setup = [&]() {
      for (int* p : {stdin_pipe, stdout_pipe, stderr_pipe, err_pipe, wake_pipe}) {
        if (p[0] >= 0) ::close(p[0]);
        if (p[1] >= 0) ::close(p[1]);
      }
    };
    if (::pipe(stdin_pipe) != 0 || ::pipe(stdout_pipe) != 0 ||
        ::pipe(stderr_pipe) != 0 || ::pipe(err_pipe) != 0 ||
        ::pipe(wake_pipe) != 0) {
      close_all_setup();
      SetError(error_code_out, error_msg_out, "spawn_failed",
               "pipe creation failed");
      return false;
    }
    for (int* p : {stdin_pipe, stdout_pipe, stderr_pipe, err_pipe, wake_pipe}) {
      detail::SetCloExec(p[0]);
      detail::SetCloExec(p[1]);
    }
    detail::SetNonBlocking(wake_pipe[0]);
    detail::SetNonBlocking(wake_pipe[1]);

    std::vector<std::string> argv_storage;
    std::string exec_program;
    bool use_execvp = false;
    if (options.args.empty()) {
      exec_program = resolved->path;
      argv_storage.push_back(resolved->path);
      argv_storage.push_back("-c");
      argv_storage.push_back(options.command);
    } else {
      exec_program = options.command;
      use_execvp = true;
      argv_storage.push_back(options.command);
      for (const auto& a : options.args) {
        argv_storage.push_back(a);
      }
    }
    std::vector<char*> argv_ptrs;
    argv_ptrs.reserve(argv_storage.size() + 1);
    for (auto& s : argv_storage) {
      argv_ptrs.push_back(s.data());
    }
    argv_ptrs.push_back(nullptr);

    const pid_t child = ::fork();
    if (child < 0) {
      close_all_setup();
      SetError(error_code_out, error_msg_out, "spawn_failed", "fork failed");
      return false;
    }

    if (child == 0) {
      ::close(stdin_pipe[1]);
      ::close(stdout_pipe[0]);
      ::close(stderr_pipe[0]);
      ::close(err_pipe[0]);
      ::close(wake_pipe[0]);
      ::close(wake_pipe[1]);

      sigset_t empty_mask;
      sigemptyset(&empty_mask);
      ::sigprocmask(SIG_SETMASK, &empty_mask, nullptr);
      for (int sig : {SIGHUP, SIGINT, SIGQUIT, SIGPIPE, SIGTERM, SIGTSTP,
                      SIGTTIN, SIGTTOU, SIGCHLD}) {
        ::signal(sig, SIG_DFL);
      }

      (void)::setsid();
      if (::dup2(stdin_pipe[0], STDIN_FILENO) < 0 ||
          ::dup2(stdout_pipe[1], STDOUT_FILENO) < 0 ||
          ::dup2(stderr_pipe[1], STDERR_FILENO) < 0) {
        const int e = errno;
        (void)::write(err_pipe[1], &e, sizeof(e));
        ::_exit(126);
      }
      ::close(stdin_pipe[0]);
      ::close(stdout_pipe[1]);
      ::close(stderr_pipe[1]);
      detail::CloseExtraFdsInChild(err_pipe[1]);

      if (!options.cwd.empty() && ::chdir(options.cwd.c_str()) != 0) {
        const int e = errno;
        (void)::write(err_pipe[1], &e, sizeof(e));
        ::_exit(126);
      }

      if (use_execvp) {
        ::execvp(exec_program.c_str(), argv_ptrs.data());
      } else {
        ::execv(exec_program.c_str(), argv_ptrs.data());
      }
      const int e = errno;
      (void)::write(err_pipe[1], &e, sizeof(e));
      ::_exit(127);
    }

    ::close(stdin_pipe[0]);
    ::close(stdout_pipe[1]);
    ::close(stderr_pipe[1]);
    ::close(err_pipe[1]);

    int child_errno = 0;
    const ssize_t err_n = ::read(err_pipe[0], &child_errno, sizeof(child_errno));
    ::close(err_pipe[0]);
    if (err_n > 0) {
      ::close(stdin_pipe[1]);
      ::close(stdout_pipe[0]);
      ::close(stderr_pipe[0]);
      ::close(wake_pipe[0]);
      ::close(wake_pipe[1]);
      int status = 0;
      (void)::waitpid(child, &status, 0);
      SetError(error_code_out, error_msg_out, "spawn_failed",
               std::string("Exec failed: ") + std::strerror(child_errno));
      return false;
    }

    detail::SetNonBlocking(stdout_pipe[0]);
    detail::SetNonBlocking(stderr_pipe[0]);
    {
      std::lock_guard lock(fd_mutex_);
      is_pty_ = false;
      child_pid_ = child;
      stdin_fd_ = stdin_pipe[1];
      stdout_fd_ = stdout_pipe[0];
      stderr_fd_ = stderr_pipe[0];
      wake_read_fd_ = wake_pipe[0];
      wake_write_fd_ = wake_pipe[1];
      exec_timeout_sec_ = options.timeout_sec;
      running_.store(true, std::memory_order_release);
      terminated_.store(false, std::memory_order_release);
    }
    callbacks_ = std::move(callbacks);
    if (resolved_out) *resolved_out = *resolved;
    if (pid_out) *pid_out = static_cast<uint32_t>(child);

    worker_ = std::thread([this]() { RunExecLoop(); });
    return true;
  }

  bool WriteStdin(const char* data, std::size_t size, bool eof = false) {
    std::lock_guard lock(write_mutex_);
    int target_fd = -1;
    bool is_pty = false;
    {
      std::lock_guard fd_lock(fd_mutex_);
      if (!running_.load(std::memory_order_acquire)) return false;
      is_pty = is_pty_;
      target_fd = is_pty ? master_fd_ : stdin_fd_;
    }
    if (target_fd < 0) return false;
    bool ok = true;
    if (size > 0 && data != nullptr) {
      ok = detail::WriteAllFd(target_fd, data, size);
    }
    if (eof) {
      if (is_pty) {
        const char ctrl_d = 0x04;
        (void)detail::WriteAllFd(target_fd, &ctrl_d, 1);
      } else {
        std::lock_guard fd_lock(fd_mutex_);
        if (stdin_fd_ >= 0) {
          ::close(stdin_fd_);
          stdin_fd_ = -1;
        }
      }
    }
    return ok;
  }

  bool Resize(uint16_t cols, uint16_t rows) {
    std::lock_guard lock(fd_mutex_);
    if (!running_.load(std::memory_order_acquire) || !is_pty_ || master_fd_ < 0) {
      return false;
    }
    struct winsize ws {};
    ws.ws_col = cols;
    ws.ws_row = rows;
    return ::ioctl(master_fd_, TIOCSWINSZ, &ws) == 0;
  }

  bool SendSignal(std::string_view signal_name) {
    if (signal_name == "EOF") {
      return WriteStdin(nullptr, 0, /*eof=*/true);
    }
    const int sig = detail::ParseSignalNumber(signal_name);
    if (sig <= 0) return false;

    pid_t pid = -1;
    int master_fd = -1;
    bool is_pty = false;
    {
      std::lock_guard lock(fd_mutex_);
      if (!running_.load(std::memory_order_acquire) || child_pid_ <= 0) {
        return false;
      }
      pid = child_pid_;
      master_fd = master_fd_;
      is_pty = is_pty_;
    }

    if (is_pty && (sig == SIGINT || sig == SIGQUIT) && master_fd >= 0) {
      const pid_t fg_pgid = ::tcgetpgrp(master_fd);
      if (fg_pgid > 0) {
        return ::kill(-fg_pgid, sig) == 0;
      }
    }
    return ::kill(-pid, sig) == 0;
  }

  void Terminate(std::string_view /*reason*/ = {}) {
    pid_t pid = -1;
    {
      std::lock_guard lock(fd_mutex_);
      terminated_.store(true, std::memory_order_release);
      pid = child_pid_;
      WakeLocked();
    }

    if (pid > 0 && running_.load(std::memory_order_acquire)) {
      detail::KillSessionProcesses(pid, SIGHUP);
      WaitRunningClear(std::chrono::milliseconds(150));
      if (running_.load(std::memory_order_acquire)) {
        detail::KillSessionProcesses(pid, SIGTERM);
        WaitRunningClear(std::chrono::milliseconds(200));
      }
      if (running_.load(std::memory_order_acquire)) {
        detail::KillSessionProcesses(pid, SIGKILL);
        WaitRunningClear(std::chrono::milliseconds(300));
      }
    }
    if (pid > 0) {
      detail::KillSessionProcesses(pid, SIGKILL);
    }

    if (worker_.joinable()) {
      if (worker_.get_id() == std::this_thread::get_id()) {
        worker_.detach();
      } else {
        worker_.join();
      }
    }
    running_.store(false, std::memory_order_release);
    CloseAllFds();
  }

  bool IsRunning() const noexcept {
    return running_.load(std::memory_order_acquire);
  }

  uint32_t Pid() const noexcept {
    std::lock_guard lock(fd_mutex_);
    return child_pid_ > 0 ? static_cast<uint32_t>(child_pid_) : 0;
  }

 private:
  static void SetError(std::string* code_out, std::string* msg_out,
                       std::string_view code, std::string_view msg) {
    if (code_out) *code_out = std::string(code);
    if (msg_out) *msg_out = std::string(msg);
  }

  void WakeLocked() noexcept {
    if (wake_write_fd_ >= 0) {
      const char byte = 1;
      (void)::write(wake_write_fd_, &byte, 1);
    }
  }

  void WaitRunningClear(std::chrono::milliseconds budget) const {
    const auto deadline = std::chrono::steady_clock::now() + budget;
    while (running_.load(std::memory_order_acquire) &&
           std::chrono::steady_clock::now() < deadline) {
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
  }

  void CloseAllFds() {
    running_.store(false, std::memory_order_release);
    std::lock_guard write_lock(write_mutex_);
    std::lock_guard lock(fd_mutex_);
    auto close_fd = [](int& fd) {
      if (fd >= 0) {
        ::close(fd);
        fd = -1;
      }
    };
    close_fd(master_fd_);
    close_fd(stdin_fd_);
    close_fd(stdout_fd_);
    close_fd(stderr_fd_);
    close_fd(wake_read_fd_);
    close_fd(wake_write_fd_);
  }

  ExitResult ReapChild(pid_t pid, bool timed_out) {
    ExitResult res{};
    res.timed_out = timed_out;
    if (pid <= 0) return res;

    int status = 0;
    pid_t wr = 0;
    for (int attempt = 0; attempt < 50; ++attempt) {
      wr = ::waitpid(pid, &status, WNOHANG);
      if (wr == pid || wr < 0) break;
      if (terminated_.load(std::memory_order_acquire) && attempt == 15) {
        (void)::kill(-pid, SIGTERM);
      }
      if (terminated_.load(std::memory_order_acquire) && attempt == 30) {
        (void)::kill(-pid, SIGKILL);
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    if (wr == 0) {
      (void)::kill(-pid, SIGKILL);
      while ((wr = ::waitpid(pid, &status, 0)) < 0 && errno == EINTR) {
      }
    }
    detail::KillSessionProcesses(pid, SIGHUP);
    detail::KillSessionProcesses(pid, SIGKILL);

    if (wr == pid) {
      if (WIFEXITED(status)) {
        res.exit_code = timed_out ? 124 : WEXITSTATUS(status);
      } else if (WIFSIGNALED(status)) {
        const int sig = WTERMSIG(status);
        res.exit_code = timed_out ? 124 : (128 + sig);
        res.signal = detail::SignalNumberToName(sig);
      }
    } else if (timed_out) {
      res.exit_code = 124;
    }
    return res;
  }

  void RunPtyLoop() {
    int master_fd = -1;
    int wake_fd = -1;
    pid_t pid = -1;
    {
      std::lock_guard lock(fd_mutex_);
      master_fd = master_fd_;
      wake_fd = wake_read_fd_;
      pid = child_pid_;
    }

    char buf[16 * 1024];
    bool eof_emitted = false;
    while (master_fd >= 0) {
      struct pollfd pfds[2]{};
      pfds[0].fd = master_fd;
      pfds[0].events = POLLIN;
      pfds[1].fd = wake_fd;
      pfds[1].events = POLLIN;

      const int pr = ::poll(pfds, wake_fd >= 0 ? 2 : 1, 100);
      if (pr < 0) {
        if (errno == EINTR) continue;
        break;
      }

      if (pfds[0].revents & (POLLIN | POLLHUP | POLLERR)) {
        bool hit_eof = false;
        while (true) {
          const ssize_t n = ::read(master_fd, buf, sizeof(buf));
          if (n > 0) {
            if (callbacks_.on_stdout) {
              callbacks_.on_stdout(buf, static_cast<std::size_t>(n), false);
            }
            continue;
          }
          if (n == 0) {
            hit_eof = true;
            break;
          }
          if (errno == EINTR) continue;
          if (errno == EAGAIN || errno == EWOULDBLOCK) break;
          hit_eof = true;
          break;
        }
        if (hit_eof) {
          if (callbacks_.on_stdout && !eof_emitted) {
            callbacks_.on_stdout(nullptr, 0, true);
            eof_emitted = true;
          }
          break;
        }
      }

      if (wake_fd >= 0 && (pfds[1].revents & POLLIN)) {
        char drain_wake[64];
        while (::read(wake_fd, drain_wake, sizeof(drain_wake)) > 0) {
        }
      }

      if (terminated_.load(std::memory_order_acquire)) {
        int status = 0;
        if (::waitpid(pid, &status, WNOHANG) == pid) {
          if (callbacks_.on_stdout && !eof_emitted) {
            callbacks_.on_stdout(nullptr, 0, true);
            eof_emitted = true;
          }
          ExitResult res{};
          if (WIFEXITED(status)) {
            res.exit_code = WEXITSTATUS(status);
          } else if (WIFSIGNALED(status)) {
            res.exit_code = 128 + WTERMSIG(status);
            res.signal = detail::SignalNumberToName(WTERMSIG(status));
          }
          detail::KillSessionProcesses(pid, SIGKILL);
          running_.store(false, std::memory_order_release);
          if (callbacks_.on_exit) callbacks_.on_exit(res);
          return;
        }
      }
    }

    if (callbacks_.on_stdout && !eof_emitted) {
      callbacks_.on_stdout(nullptr, 0, true);
    }
    const ExitResult res = ReapChild(pid, /*timed_out=*/false);
    running_.store(false, std::memory_order_release);
    if (callbacks_.on_exit) {
      callbacks_.on_exit(res);
    }
  }

  void RunExecLoop() {
    int out_fd = -1;
    int err_fd = -1;
    int wake_fd = -1;
    pid_t pid = -1;
    uint32_t timeout_sec = 0;
    {
      std::lock_guard lock(fd_mutex_);
      out_fd = stdout_fd_;
      err_fd = stderr_fd_;
      wake_fd = wake_read_fd_;
      pid = child_pid_;
      timeout_sec = exec_timeout_sec_;
    }

    const bool has_timeout = timeout_sec > 0;
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(timeout_sec);
    bool timed_out = false;
    bool out_open = out_fd >= 0;
    bool err_open = err_fd >= 0;
    char buf[16 * 1024];

    while (out_open || err_open) {
      int poll_timeout_ms = 100;
      if (has_timeout && !timed_out) {
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
          timed_out = true;
          detail::KillSessionProcesses(pid, SIGTERM);
          std::this_thread::sleep_for(std::chrono::milliseconds(100));
          detail::KillSessionProcesses(pid, SIGKILL);
          break;
        }
        const auto rem = std::chrono::duration_cast<std::chrono::milliseconds>(
                             deadline - now)
                             .count();
        poll_timeout_ms = static_cast<int>(
            (std::min<int64_t>)(100, (std::max<int64_t>)(1, rem)));
      }

      struct pollfd pfds[3]{};
      nfds_t nfds = 0;
      int out_idx = -1;
      int err_idx = -1;
      if (out_open) {
        out_idx = static_cast<int>(nfds);
        pfds[nfds].fd = out_fd;
        pfds[nfds].events = POLLIN;
        ++nfds;
      }
      if (err_open) {
        err_idx = static_cast<int>(nfds);
        pfds[nfds].fd = err_fd;
        pfds[nfds].events = POLLIN;
        ++nfds;
      }
      if (wake_fd >= 0) {
        pfds[nfds].fd = wake_fd;
        pfds[nfds].events = POLLIN;
        ++nfds;
      }

      const int pr = ::poll(pfds, nfds, poll_timeout_ms);
      if (pr < 0) {
        if (errno == EINTR) continue;
        break;
      }

      auto drain = [&](int fd, bool is_err, bool& is_open) {
        while (true) {
          const ssize_t n = ::read(fd, buf, sizeof(buf));
          if (n > 0) {
            if (is_err) {
              if (callbacks_.on_stderr) {
                callbacks_.on_stderr(buf, static_cast<std::size_t>(n), false);
              }
            } else {
              if (callbacks_.on_stdout) {
                callbacks_.on_stdout(buf, static_cast<std::size_t>(n), false);
              }
            }
            continue;
          }
          if (n == 0) {
            if (is_err) {
              if (callbacks_.on_stderr) callbacks_.on_stderr(nullptr, 0, true);
            } else {
              if (callbacks_.on_stdout) callbacks_.on_stdout(nullptr, 0, true);
            }
            is_open = false;
            break;
          }
          if (errno == EINTR) continue;
          if (errno == EAGAIN || errno == EWOULDBLOCK) break;
          is_open = false;
          break;
        }
      };

      if (out_idx >= 0 && (pfds[out_idx].revents & (POLLIN | POLLHUP | POLLERR))) {
        drain(out_fd, false, out_open);
      }
      if (err_idx >= 0 && (pfds[err_idx].revents & (POLLIN | POLLHUP | POLLERR))) {
        drain(err_fd, true, err_open);
      }
      if (wake_fd >= 0 && nfds > 0 && (pfds[nfds - 1].fd == wake_fd) &&
          (pfds[nfds - 1].revents & POLLIN)) {
        char drain_wake[64];
        while (::read(wake_fd, drain_wake, sizeof(drain_wake)) > 0) {
        }
      }
      if (terminated_.load(std::memory_order_acquire)) {
        break;
      }
    }

    if (out_open && callbacks_.on_stdout) {
      callbacks_.on_stdout(nullptr, 0, true);
    }
    if (err_open && callbacks_.on_stderr) {
      callbacks_.on_stderr(nullptr, 0, true);
    }
    const ExitResult res = ReapChild(pid, timed_out);
    running_.store(false, std::memory_order_release);
    if (callbacks_.on_exit) {
      callbacks_.on_exit(res);
    }
  }

  mutable std::mutex fd_mutex_;
  std::mutex write_mutex_;
  bool is_pty_ = false;
  pid_t child_pid_ = -1;
  int master_fd_ = -1;
  int stdin_fd_ = -1;
  int stdout_fd_ = -1;
  int stderr_fd_ = -1;
  int wake_read_fd_ = -1;
  int wake_write_fd_ = -1;
  uint32_t exec_timeout_sec_ = 0;
  std::atomic<bool> running_{false};
  std::atomic<bool> terminated_{false};
  Callbacks callbacks_{};
  std::thread worker_;
};

}  // namespace crossdesk::pty_host

#endif  // defined(__APPLE__) && !TARGET_OS_IPHONE

#endif  // _MACOS_PTY_HOST_H_
