#include "cli/device_cli.h"

#include <fcntl.h>
#include <poll.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

namespace crossdesk::device_cli {
namespace {
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

struct ScopedFd {
  explicit ScopedFd(int fd) : value(fd) {}
  ~ScopedFd() {
    if (value >= 0) close(value);
  }
  ScopedFd(const ScopedFd&) = delete;
  ScopedFd& operator=(const ScopedFd&) = delete;
  int Release() {
    const int fd = value;
    value = -1;
    return fd;
  }
  int value;
};

constexpr char kSocketDirName[] = "crossdeck";
constexpr char kSocketFileName[] = "device.sock";
constexpr char kSocketLockName[] = "device.lock";
constexpr int kListenBacklog = 16;
constexpr int kMaxPollDrainAttempts = 64;

struct Endpoint {
  sockaddr_un address{};
  socklen_t size = 0;
  std::string path;

  bool Init(const std::string& socket_path) {
    if (socket_path.empty() || socket_path.size() >= sizeof(address.sun_path)) {
      return false;
    }
    address = {};
    address.sun_family = AF_UNIX;
    std::memcpy(address.sun_path, socket_path.data(), socket_path.size() + 1);
    size = static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) +
                                  socket_path.size() + 1);
    path = socket_path;
    return true;
  }
};

struct ListenerGuard {
  int dir_fd = -1;
  int lock_fd = -1;
  dev_t sock_dev = 0;
  ino_t sock_ino = 0;
  bool has_sock_identity = false;

  void Cleanup() {
    if (dir_fd >= 0 && has_sock_identity) {
      struct stat st {};
      if (fstatat(dir_fd, kSocketFileName, &st, AT_SYMLINK_NOFOLLOW) == 0 &&
          S_ISSOCK(st.st_mode) && st.st_dev == sock_dev &&
          st.st_ino == sock_ino) {
        unlinkat(dir_fd, kSocketFileName, 0);
      }
      has_sock_identity = false;
    }
    if (lock_fd >= 0) {
      close(lock_fd);
      lock_fd = -1;
    }
    if (dir_fd >= 0) {
      close(dir_fd);
      dir_fd = -1;
    }
  }
};

std::mutex& ListenerGuardMutex() {
  static std::mutex mutex;
  return mutex;
}

std::unordered_map<int, ListenerGuard>& ListenerGuards() {
  static std::unordered_map<int, ListenerGuard> guards;
  return guards;
}

bool HasParentTraversal(const std::string& path) {
  size_t pos = 0;
  while (pos < path.size()) {
    const size_t slash = path.find('/', pos);
    const size_t len =
        slash == std::string::npos ? path.size() - pos : slash - pos;
    if (len == 2 && path[pos] == '.' && path[pos + 1] == '.') {
      return true;
    }
    if (slash == std::string::npos) break;
    pos = slash + 1;
  }
  return false;
}

std::string NormalizeDirPath(std::string path) {
  while (path.size() > 1 && path.back() == '/') {
    path.pop_back();
  }
  return path;
}

// Validate a base runtime directory (must be an absolute real directory owned
// by the effective UID, without symlinks at the final component).
bool OpenOwnedBaseDir(const std::string& base_path, bool require_owned_base,
                      int* fd_out) {
  if (base_path.empty() || base_path.front() != '/' ||
      HasParentTraversal(base_path)) {
    return false;
  }
  const int fd =
      open(base_path.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  if (fd < 0) return false;
  struct stat st {};
  if (fstat(fd, &st) != 0 || !S_ISDIR(st.st_mode)) {
    close(fd);
    return false;
  }
  if (require_owned_base && st.st_uid != geteuid()) {
    close(fd);
    return false;
  }
  *fd_out = fd;
  return true;
}

enum class SocketDirStatus { Ok, Missing, AccessError, Unavailable };

struct SocketDirCandidate {
  std::string base_dir;
  std::string sub_dir;
  bool require_owned_base = true;
};

std::vector<SocketDirCandidate> BuildSocketDirCandidates() {
  std::vector<SocketDirCandidate> candidates;
  const uid_t euid = geteuid();
  if (const char* xdg = std::getenv("XDG_RUNTIME_DIR"); xdg && xdg[0] != '\0') {
    candidates.push_back(
        {NormalizeDirPath(xdg), kSocketDirName, true});
  }
  const std::string run_user = "/run/user/" + std::to_string(euid);
  if (candidates.empty() || candidates.front().base_dir != run_user) {
    candidates.push_back({run_user, kSocketDirName, true});
  }
  candidates.push_back(
      {"/tmp", std::string(kSocketDirName) + "-" + std::to_string(euid), false});
  return candidates;
}

SocketDirStatus OpenPrivateSocketDir(bool create, int* dir_fd_out,
                                     std::string* socket_path_out) {
  const uid_t euid = geteuid();
  SocketDirStatus best_error = SocketDirStatus::Unavailable;

  for (const auto& candidate : BuildSocketDirCandidates()) {
    const std::string full_dir =
        candidate.base_dir + "/" + candidate.sub_dir;
    const std::string sock_path = full_dir + "/" + kSocketFileName;
    if (sock_path.size() >= sizeof(sockaddr_un::sun_path)) {
      continue;
    }

    int base_fd_raw = -1;
    if (!OpenOwnedBaseDir(candidate.base_dir, candidate.require_owned_base,
                          &base_fd_raw)) {
      continue;
    }
    ScopedFd base_fd(base_fd_raw);

    if (create) {
      if (mkdirat(base_fd.value, candidate.sub_dir.c_str(), 0700) != 0 &&
          errno != EEXIST) {
        if (errno == EACCES || errno == EPERM) {
          best_error = SocketDirStatus::AccessError;
        }
        continue;
      }
    }

    const int sub_fd_raw =
        openat(base_fd.value, candidate.sub_dir.c_str(),
               O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (sub_fd_raw < 0) {
      const int err = errno;
      if (err == ENOENT) {
        best_error = SocketDirStatus::Missing;
        // The preferred runtime directory exists and belongs to us, so the
        // listener simply has not created crossdeck/ yet.
        if (!create && candidate.require_owned_base) {
          return SocketDirStatus::Missing;
        }
        continue;
      }
      if (err == ELOOP || err == EACCES || err == EPERM || err == ENOTDIR) {
        best_error = SocketDirStatus::AccessError;
        if (!create && candidate.require_owned_base) {
          return SocketDirStatus::AccessError;
        }
      }
      continue;
    }
    ScopedFd sub_fd(sub_fd_raw);

    struct stat st {};
    if (fstat(sub_fd.value, &st) != 0 || !S_ISDIR(st.st_mode) ||
        st.st_uid != euid) {
      best_error = SocketDirStatus::AccessError;
      if (candidate.require_owned_base) {
        return SocketDirStatus::AccessError;
      }
      continue;
    }

    if (create) {
      if ((st.st_mode & 0777) != 0700) {
        if (fchmod(sub_fd.value, 0700) != 0 ||
            fstat(sub_fd.value, &st) != 0 || (st.st_mode & 0777) != 0700) {
          best_error = SocketDirStatus::AccessError;
          continue;
        }
      }
    } else if ((st.st_mode & 0077) != 0) {
      best_error = SocketDirStatus::AccessError;
      if (candidate.require_owned_base) {
        return SocketDirStatus::AccessError;
      }
      continue;
    }

    *dir_fd_out = sub_fd.Release();
    *socket_path_out = sock_path;
    return SocketDirStatus::Ok;
  }

  return best_error;
}

int OpenSocket() { return socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0); }

// Enforce peer credential and executable identity verification in addition to
// filesystem DAC permissions on the private runtime directory and socket.
bool TrustedPeer(int fd) {
  ucred peer{};
  socklen_t size = sizeof(peer);
  if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &size) != 0 || size != sizeof(peer) ||
      peer.uid != geteuid() || peer.pid <= 0)
    return false;
  struct stat self{}, other{};
  const auto path = "/proc/" + std::to_string(peer.pid) + "/exe";
  return stat("/proc/self/exe", &self) == 0 && stat(path.c_str(), &other) == 0 &&
         self.st_dev == other.st_dev && self.st_ino == other.st_ino;
}

bool SendPacket(int fd, const std::string& message) {
  ssize_t n;
  do {
    n = send(fd, message.data(), message.size(), MSG_NOSIGNAL);
  } while (n < 0 && errno == EINTR);
  return n == static_cast<ssize_t>(message.size());
}
}  // namespace

int Run(int argc, char* argv[]) {
  // Keep application and MiniRTC logs off the caller's JSON stream, including
  // logs flushed by static destructors after Run returns.
  const ScopedFd output(fcntl(STDOUT_FILENO, F_DUPFD_CLOEXEC, 3));
  if (output.value < 0) return static_cast<int>(Code::Internal);
  const ScopedFd sink(open("/dev/null", O_WRONLY | O_CLOEXEC));
  Result result{Code::Internal};
  try {
    if (sink.value >= 0 && dup2(sink.value, STDOUT_FILENO) >= 0) result = Dispatch(argc, argv);
  } catch (...) {
    result = {Code::Internal};
  }
  const auto line = result.Encode() + "\n";
  for (size_t offset = 0; offset < line.size();) {
    const auto n = write(output.value, line.data() + offset, line.size() - offset);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) return static_cast<int>(Code::Internal);
    offset += n;
  }
  return static_cast<int>(result.code);
}

Result Forward(const Command& command, bool /*machine*/) {
  const auto deadline = Clock::now() + kConnectTimeout;
  for (;;) {
    int dir_fd_raw = -1;
    std::string socket_path;
    const SocketDirStatus dir_status =
        OpenPrivateSocketDir(false, &dir_fd_raw, &socket_path);
    if (dir_status == SocketDirStatus::AccessError) return {Code::Access};
    if (dir_status != SocketDirStatus::Ok) {
      if (dir_status == SocketDirStatus::Missing && Clock::now() < deadline) {
        std::this_thread::sleep_for(40ms);
        continue;
      }
      return {Code::Unavailable};
    }
    ScopedFd dir_fd(dir_fd_raw);

    struct stat sock_st {};
    if (fstatat(dir_fd.value, kSocketFileName, &sock_st, AT_SYMLINK_NOFOLLOW) !=
        0) {
      const int error = errno;
      if (error == EACCES || error == EPERM) return {Code::Access};
      if (error == ENOENT && Clock::now() < deadline) {
        std::this_thread::sleep_for(40ms);
        continue;
      }
      return {Code::Unavailable};
    }
    if (!S_ISSOCK(sock_st.st_mode) || sock_st.st_uid != geteuid() ||
        (sock_st.st_mode & 0077) != 0) {
      return {Code::Access};
    }

    Endpoint endpoint;
    if (!endpoint.Init(socket_path)) return {Code::Unavailable};

    const ScopedFd fd(OpenSocket());
    if (fd.value < 0) return {Code::Unavailable};
    if (connect(fd.value, reinterpret_cast<sockaddr*>(&endpoint.address), endpoint.size) != 0) {
      const int error = errno;
      if (error == EACCES || error == EPERM) return {Code::Access};
      if (error != ECONNREFUSED && error != EAGAIN && error != ENOENT) {
        return {Code::Unavailable};
      }
      if (Clock::now() >= deadline) return {error == EAGAIN ? Code::Busy : Code::Unavailable};
      std::this_thread::sleep_for(40ms);
      continue;
    }
    if (!TrustedPeer(fd.value)) return {Code::Access};
    if (!SendPacket(fd.value, command.Encode())) return {Code::Unavailable};
    const auto until = Clock::now() + kReplyTimeout;
    pollfd event{fd.value, POLLIN, 0};
    for (;;) {
      const auto left = std::chrono::ceil<std::chrono::milliseconds>(until - Clock::now());
      if (left <= 0ms) return {Code::Timeout};
      const int ready = poll(&event, 1, static_cast<int>(left.count()));
      if (ready < 0 && errno == EINTR) continue;
      if (!ready) return {Code::Timeout};
      if (ready < 0 || !(event.revents & POLLIN)) return {Code::Unavailable};
      char reply[kMaxMessage];
      const auto n = recv(fd.value, reply, sizeof(reply), MSG_TRUNC);
      if (n < 0 && (errno == EINTR || errno == EAGAIN)) continue;
      if (n <= 0 || n > static_cast<ssize_t>(sizeof(reply))) return {Code::Unavailable};
      return Result::Decode({reply, static_cast<size_t>(n)});
    }
  }
}

Listener::Listener(bool /*machine*/) {
  int dir_fd_raw = -1;
  std::string socket_path;
  if (OpenPrivateSocketDir(true, &dir_fd_raw, &socket_path) !=
      SocketDirStatus::Ok) {
    return;
  }
  ScopedFd dir_fd(dir_fd_raw);

  // Hold an exclusive non-blocking lock in the private directory so a second
  // instance cannot unlink an active listener's socket.
  const int lock_fd_raw = openat(
      dir_fd.value, kSocketLockName,
      O_CREAT | O_RDWR | O_NOFOLLOW | O_CLOEXEC, 0600);
  if (lock_fd_raw < 0) return;
  ScopedFd lock_fd(lock_fd_raw);
  struct stat lock_st {};
  if (fstat(lock_fd.value, &lock_st) != 0 || !S_ISREG(lock_st.st_mode) ||
      lock_st.st_uid != geteuid() || fchmod(lock_fd.value, 0600) != 0 ||
      flock(lock_fd.value, LOCK_EX | LOCK_NB) != 0) {
    return;
  }

  struct stat existing_st {};
  if (fstatat(dir_fd.value, kSocketFileName, &existing_st,
              AT_SYMLINK_NOFOLLOW) == 0) {
    if (!S_ISSOCK(existing_st.st_mode) || existing_st.st_uid != geteuid()) {
      return;
    }
    if (unlinkat(dir_fd.value, kSocketFileName, 0) != 0) {
      return;
    }
  } else if (errno != ENOENT) {
    return;
  }

  Endpoint endpoint;
  if (!endpoint.Init(socket_path)) return;

  ScopedFd sock_fd(OpenSocket());
  if (sock_fd.value < 0) return;

  if (bind(sock_fd.value, reinterpret_cast<sockaddr*>(&endpoint.address),
           endpoint.size) != 0) {
    return;
  }

  struct stat bound_st {};
  if (fstatat(dir_fd.value, kSocketFileName, &bound_st, AT_SYMLINK_NOFOLLOW) !=
          0 ||
      !S_ISSOCK(bound_st.st_mode) || bound_st.st_uid != geteuid() ||
      chmod(endpoint.path.c_str(), 0600) != 0 ||
      fstatat(dir_fd.value, kSocketFileName, &bound_st, AT_SYMLINK_NOFOLLOW) !=
          0 ||
      !S_ISSOCK(bound_st.st_mode) || (bound_st.st_mode & 0777) != 0600) {
    unlinkat(dir_fd.value, kSocketFileName, 0);
    return;
  }

  if (listen(sock_fd.value, kListenBacklog) != 0) {
    unlinkat(dir_fd.value, kSocketFileName, 0);
    return;
  }

  socket_ = sock_fd.Release();
  ListenerGuard guard;
  guard.dir_fd = dir_fd.Release();
  guard.lock_fd = lock_fd.Release();
  guard.sock_dev = bound_st.st_dev;
  guard.sock_ino = bound_st.st_ino;
  guard.has_sock_identity = true;
  std::lock_guard<std::mutex> lock(ListenerGuardMutex());
  ListenerGuards()[socket_] = guard;
}

Listener::~Listener() {
  if (client_ >= 0) close(client_);
  if (socket_ >= 0) {
    ListenerGuard guard;
    bool found = false;
    {
      std::lock_guard<std::mutex> lock(ListenerGuardMutex());
      auto& guards = ListenerGuards();
      auto it = guards.find(socket_);
      if (it != guards.end()) {
        guard = it->second;
        guards.erase(it);
        found = true;
      }
    }
    close(socket_);
    if (found) guard.Cleanup();
  }
}

std::optional<Command> Listener::Poll() {
  if (socket_ < 0) return {};
  for (int attempts = 0; client_ < 0 && attempts < kMaxPollDrainAttempts;
       ++attempts) {
    const int accepted =
        accept4(socket_, nullptr, nullptr, SOCK_CLOEXEC | SOCK_NONBLOCK);
    if (accepted < 0) {
      if (errno == EINTR) continue;
      return {};
    }
    if (!TrustedPeer(accepted)) {
      close(accepted);
      continue;
    }
    client_ = accepted;
    deadline_ = Clock::now() + kConnectTimeout;
  }
  if (client_ < 0) return {};
  char buffer[kMaxMessage];
  const auto n = recv(client_, buffer, sizeof(buffer), MSG_TRUNC);
  if (n < 0 && (errno == EAGAIN || errno == EINTR) && Clock::now() < deadline_) return {};
  if (n > 0 && n <= static_cast<ssize_t>(sizeof(buffer))) {
    if (auto command = Command::Decode({buffer, static_cast<size_t>(n)})) return command;
  }
  Reply({Code::Invalid});
  return {};
}

void Listener::Reply(const Result& result) {
  if (client_ < 0) return;
  SendPacket(client_, result.Encode());
  close(client_);
  client_ = -1;
}

}  // namespace crossdesk::device_cli
