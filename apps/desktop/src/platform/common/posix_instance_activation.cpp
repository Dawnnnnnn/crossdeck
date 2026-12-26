#include "platform/instance_activation.h"
#include "platform/single_instance.h"

#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <mutex>
#include <optional>
#include <string_view>
#include <thread>
#include <utility>

namespace crossdesk::platform {
namespace {

std::mutex g_launch_request_mutex;
std::optional<InstanceActivationRequest> g_pending_launch_request;

std::string Environment(const char* name) {
  const char* value = std::getenv(name);
  return value ? value : "";
}

std::string TrimAscii(std::string_view input) {
  std::size_t begin = 0;
  std::size_t end = input.size();
  while (begin < end && (input[begin] == ' ' || input[begin] == '\t' ||
                         input[begin] == '\r' || input[begin] == '\n')) {
    ++begin;
  }
  while (end > begin && (input[end - 1] == ' ' || input[end - 1] == '\t' ||
                         input[end - 1] == '\r' || input[end - 1] == '\n')) {
    --end;
  }
  return std::string(input.substr(begin, end - begin));
}

void TrimTrailingLineEndings(std::string& text) {
  while (!text.empty() && (text.back() == '\n' || text.back() == '\r')) {
    text.back() = '\0';
    text.pop_back();
  }
}

struct ScopedSensitiveString {
  std::string& value;
  ~ScopedSensitiveString() { SecureClearString(value); }
};

std::string ActivationDirectory() {
  // Match the single-instance guard's user scope, independent of TMPDIR/HOME.
  return "/tmp/crossdeck-activation-" + std::to_string(geteuid());
}

bool PrivateDirectory(bool create, std::string& error) {
  const auto directory = ActivationDirectory();
  if (create && mkdir(directory.c_str(), 0700) != 0 && errno != EEXIST) {
    error = "Cannot create activation directory: " + std::string(strerror(errno));
    return false;
  }
  struct stat info{};
  if (lstat(directory.c_str(), &info) != 0) {
    if (errno != ENOENT)
      error = "Cannot inspect activation directory: " + std::string(strerror(errno));
    return false;
  }
  if (!S_ISDIR(info.st_mode) || info.st_uid != geteuid() ||
      (info.st_mode & 0777) != 0700) {
    error = "Activation directory must be private and owned by this user";
    return false;
  }
  return true;
}

std::string ActivationPath(const std::string& application, std::string& error) {
  if (!ValidInstanceApplication(application)) {
    error = "Invalid activation application name";
    return {};
  }
  std::string session = "macos";
#if defined(__linux__)
  if (!Environment("CROSSDESK_HEADLESS_ACTIVE").empty()) {
    error = "Window activation is unavailable in a headless session";
    return {};
  }
  const auto wayland = Environment("WAYLAND_DISPLAY");
  auto display = Environment("DISPLAY");
  if (!wayland.empty()) {
    session = "wayland:" + Environment("XDG_RUNTIME_DIR") + "/" + wayland;
  } else if (!display.empty()) {
    // :0 and :0.0 address the same server; a screen suffix is not a session.
    const auto colon = display.rfind(':');
    const auto screen = display.find('.', colon == std::string::npos ? 0 : colon);
    if (screen != std::string::npos) display.resize(screen);
    if (display.rfind("unix:", 0) == 0) display.erase(0, 4);
    session = "x11:" + display;
  } else {
    error = "No graphical session is available to activate the existing window";
    return {};
  }
#endif
  // A stable bounded name fits both Darwin and Linux sockaddr_un limits.
  std::uint64_t hash = 14695981039346656037ull;
  for (unsigned char byte : application + '\0' + session) {
    hash ^= byte;
    hash *= 1099511628211ull;
  }
  return ActivationDirectory() + "/" + std::to_string(hash) + ".sock";
}

int CreateSocket(int type, std::string& error) {
  const int fd = socket(AF_UNIX, type, 0);
  if (fd < 0) {
    error = "Cannot create activation socket: " + std::string(strerror(errno));
    return -1;
  }
  if (fcntl(fd, F_SETFD, FD_CLOEXEC) < 0 ||
      fcntl(fd, F_SETFL, O_NONBLOCK) < 0) {
    error = "Cannot configure activation socket: " + std::string(strerror(errno));
    close(fd);
    return -1;
  }
#ifdef SO_NOSIGPIPE
  const int no_sigpipe = 1;
  setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &no_sigpipe, sizeof(no_sigpipe));
#endif
  return fd;
}

sockaddr_un Address(const std::string& path) {
  sockaddr_un address{};
  address.sun_family = AF_UNIX;
  // ActivationPath always produces a name shorter than sun_path on both OSes.
  std::memcpy(address.sun_path, path.c_str(), path.size() + 1);
  return address;
}

socklen_t AddressSize(const std::string& path) {
  return static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + path.size() + 1);
}

bool VerifyPeerEffectiveUid(int client_fd) {
  const uid_t expected_uid = geteuid();
#if defined(__linux__)
  ucred cred{};
  socklen_t len = sizeof(cred);
  if (getsockopt(client_fd, SOL_SOCKET, SO_PEERCRED, &cred, &len) != 0 ||
      len != sizeof(cred)) {
    return false;
  }
  return cred.uid == expected_uid;
#elif defined(__APPLE__)
  uid_t peer_uid = 0;
  gid_t peer_gid = 0;
  if (getpeereid(client_fd, &peer_uid, &peer_gid) != 0) {
    return false;
  }
  return peer_uid == expected_uid;
#else
  (void)client_fd;
  (void)expected_uid;
  return false;
#endif
}

bool SendAllNonBlocking(int fd, std::string_view payload,
                        std::chrono::steady_clock::time_point deadline,
                        int& last_error) {
  std::size_t sent = 0;
  while (sent < payload.size()) {
    int flags = 0;
#ifdef MSG_NOSIGNAL
    flags |= MSG_NOSIGNAL;
#endif
    const ssize_t n =
        send(fd, payload.data() + sent, payload.size() - sent, flags);
    if (n > 0) {
      sent += static_cast<std::size_t>(n);
      continue;
    }
    if (n < 0 && errno == EINTR) continue;
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
      const auto now = std::chrono::steady_clock::now();
      if (now >= deadline) {
        last_error = ETIMEDOUT;
        return false;
      }
      const auto remaining_ms =
          std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now)
              .count();
      pollfd pfd{};
      pfd.fd = fd;
      pfd.events = POLLOUT;
      const int pr = poll(&pfd, 1, static_cast<int>(remaining_ms > 200 ? 200 : remaining_ms));
      if (pr < 0 && errno == EINTR) continue;
      if (pr <= 0) continue;
      continue;
    }
    last_error = (n == 0) ? EPIPE : errno;
    return false;
  }
  return true;
}

bool TryLegacyDatagramActivate(const std::string& path,
                               std::string_view payload, int& last_error) {
  std::string dummy_error;
  const int fd = CreateSocket(SOCK_DGRAM, dummy_error);
  if (fd < 0) return false;
  const auto address = Address(path);
  const ssize_t written =
      sendto(fd, payload.data(), payload.size(), 0,
             reinterpret_cast<const sockaddr*>(&address), AddressSize(path));
  if (written != static_cast<ssize_t>(payload.size())) {
    last_error = errno;
    close(fd);
    return false;
  }
  close(fd);
  return true;
}

bool ParseNonNegativeFd(std::string_view spec, int& out_fd) {
  if (spec.empty()) return false;
  unsigned long long value = 0;
  for (char ch : spec) {
    if (ch < '0' || ch > '9') return false;
    value = value * 10 + static_cast<unsigned long long>(ch - '0');
    if (value > static_cast<unsigned long long>(std::numeric_limits<int>::max())) {
      return false;
    }
  }
  out_fd = static_cast<int>(value);
  return true;
}

}  // namespace

bool ReadPasswordFromDescriptorSpec(std::string_view spec,
                                    std::string& out_password,
                                    std::string& error) {
  SecureClearString(out_password);
  error.clear();

  int fd = -1;
  bool should_close = false;
  if (spec == "-") {
    fd = STDIN_FILENO;
  } else if (ParseNonNegativeFd(spec, fd)) {
    should_close = (fd > STDERR_FILENO);
  } else {
    error = "Invalid --password-fd descriptor";
    return false;
  }

  std::string raw;
  ScopedSensitiveString raw_guard{raw};
  char chunk[512];

  bool read_ok = true;
  while (true) {
    const ssize_t n = read(fd, chunk, sizeof(chunk));
    if (n > 0) {
      const auto count = static_cast<std::size_t>(n);
      if (std::memchr(chunk, '\0', count) != nullptr) {
        error = "Password from --password-fd must not contain NUL bytes";
        read_ok = false;
        break;
      }
      if (raw.size() + count > kMaxPasswordFdReadBytes) {
        error = "Password from --password-fd exceeds maximum size";
        read_ok = false;
        break;
      }
      raw.append(chunk, count);
      continue;
    }
    if (n == 0) break;
    if (errno == EINTR) continue;
    error = "Cannot read password from --password-fd: " +
            std::string(strerror(errno));
    read_ok = false;
    break;
  }
  SecureCleanseMemory(chunk, sizeof(chunk));
  if (should_close) close(fd);
  if (!read_ok) return false;

  TrimTrailingLineEndings(raw);
  if (raw.size() > kMaxActivationPasswordLength) {
    error = "Password from --password-fd exceeds maximum length";
    return false;
  }
  out_password = std::move(raw);
  return true;
}

CliConnectParseStatus ParseCliConnectArguments(
    int argc, const char* const* argv, InstanceActivationRequest& out_request,
    std::string& error, bool clear_password_env) {
  out_request.ClearSensitive();
  out_request = {};
  error.clear();

  bool has_connect = false;
  bool has_connect_option = false;
  bool has_password_fd = false;
  std::string password_fd_spec;

  for (int i = 1; i < argc; ++i) {
    if (!argv || !argv[i]) continue;
    const std::string_view arg(argv[i]);

    if (arg == "--password" || arg.rfind("--password=", 0) == 0) {
      error =
          "Plaintext --password on the command line is not allowed; use "
          "--password-fd or CROSSDECK_PASSWORD.";
      return CliConnectParseStatus::kError;
    }

    if (arg == "--connect" || arg.rfind("--connect=", 0) == 0) {
      std::string_view raw_target;
      if (arg == "--connect") {
        if (i + 1 >= argc || !argv[i + 1]) {
          error = "--connect requires a target device ID or address";
          return CliConnectParseStatus::kError;
        }
        raw_target = argv[++i];
      } else {
        raw_target = arg.substr(std::strlen("--connect="));
      }
      const std::string target = TrimAscii(raw_target);
      if (target.empty() || target.size() > kMaxActivationTargetLength ||
          detail::HasControlChars(target)) {
        error = "Invalid --connect target";
        return CliConnectParseStatus::kError;
      }
      has_connect = true;
      out_request.connect_target = target;
      continue;
    }

    if (arg == "--view-only") {
      has_connect_option = true;
      out_request.view_only = true;
      continue;
    }
    if (arg == "--file-transfer") {
      has_connect_option = true;
      out_request.file_transfer = true;
      continue;
    }
    if (arg == "--port-forward") {
      has_connect_option = true;
      out_request.port_forward = true;
      continue;
    }
    if (arg == "--remote-app" || arg.rfind("--remote-app=", 0) == 0) {
      has_connect_option = true;
      out_request.remote_app_mode = true;
      std::string_view app_name;
      if (arg.rfind("--remote-app=", 0) == 0) {
        app_name = arg.substr(std::strlen("--remote-app="));
      } else if (i + 1 < argc && argv[i + 1] && argv[i + 1][0] != '\0' &&
                 argv[i + 1][0] != '-') {
        app_name = argv[++i];
      }
      if (!app_name.empty()) {
        const std::string trimmed = TrimAscii(app_name);
        if (trimmed.size() > kMaxActivationRemoteAppLength ||
            detail::HasControlChars(trimmed)) {
          error = "Invalid --remote-app name";
          return CliConnectParseStatus::kError;
        }
        out_request.remote_app = trimmed;
      }
      continue;
    }
    if (arg == "--password-fd" || arg.rfind("--password-fd=", 0) == 0) {
      has_connect_option = true;
      std::string_view spec;
      if (arg == "--password-fd") {
        if (i + 1 >= argc || !argv[i + 1]) {
          error = "--password-fd requires a file descriptor or '-'";
          return CliConnectParseStatus::kError;
        }
        spec = argv[++i];
      } else {
        spec = arg.substr(std::strlen("--password-fd="));
      }
      if (spec.empty()) {
        error = "--password-fd requires a file descriptor or '-'";
        return CliConnectParseStatus::kError;
      }
      has_password_fd = true;
      password_fd_spec.assign(spec.data(), spec.size());
      continue;
    }
  }

  if (!has_connect && !has_connect_option) {
    return CliConnectParseStatus::kNone;
  }
  if (!has_connect) {
    out_request.ClearSensitive();
    out_request = {};
    error = "Connection options require --connect <target>";
    return CliConnectParseStatus::kError;
  }

  if (has_password_fd) {
    if (!ReadPasswordFromDescriptorSpec(password_fd_spec,
                                        out_request.connect_password, error)) {
      out_request.ClearSensitive();
      out_request = {};
      return CliConnectParseStatus::kError;
    }
    if (clear_password_env) {
      unsetenv("CROSSDECK_PASSWORD");
      unsetenv("CROSSDESK_PASSWORD");
    }
  } else {
    const char* env_password = std::getenv("CROSSDECK_PASSWORD");
    if (!env_password || env_password[0] == '\0') {
      env_password = std::getenv("CROSSDESK_PASSWORD");
    }
    if (env_password && env_password[0] != '\0') {
      std::string candidate(env_password);
      ScopedSensitiveString candidate_guard{candidate};
      TrimTrailingLineEndings(candidate);
      if (candidate.size() > kMaxActivationPasswordLength) {
        error = "Environment password exceeds maximum length";
        out_request.ClearSensitive();
        out_request = {};
        return CliConnectParseStatus::kError;
      }
      out_request.connect_password = std::move(candidate);
    }
    if (clear_password_env) {
      unsetenv("CROSSDECK_PASSWORD");
      unsetenv("CROSSDESK_PASSWORD");
    }
  }

  return CliConnectParseStatus::kOk;
}

void SetPendingLaunchActivationRequest(InstanceActivationRequest request) {
  std::lock_guard<std::mutex> lock(g_launch_request_mutex);
  if (g_pending_launch_request) g_pending_launch_request->ClearSensitive();
  g_pending_launch_request.emplace(std::move(request));
}

bool TakePendingLaunchActivationRequest(InstanceActivationRequest& out) {
  std::lock_guard<std::mutex> lock(g_launch_request_mutex);
  if (!g_pending_launch_request) return false;
  out = std::move(*g_pending_launch_request);
  g_pending_launch_request.reset();
  return true;
}

void ClearPendingLaunchActivationRequest() noexcept {
  std::lock_guard<std::mutex> lock(g_launch_request_mutex);
  if (g_pending_launch_request) {
    g_pending_launch_request->ClearSensitive();
    g_pending_launch_request.reset();
  }
}

InstanceActivationReceiver::InstanceActivationReceiver(std::string application)
    : application_(std::move(application)) {}

InstanceActivationReceiver::~InstanceActivationReceiver() {
  for (auto& pending : pending_requests_) pending.ClearSensitive();
  pending_requests_.clear();
  if (socket_ < 0) return;
  struct stat info{};
  if (lstat(socket_path_.c_str(), &info) == 0 &&
      static_cast<std::uint64_t>(info.st_dev) == socket_device_ &&
      static_cast<std::uint64_t>(info.st_ino) == socket_inode_) {
    unlink(socket_path_.c_str());
  }
  close(socket_);
}

void InstanceActivationReceiver::EnqueueRequest(
    InstanceActivationRequest request) {
  // Coalesce consecutive plain wakeups while preserving every connect request.
  if (!request.HasConnectRequest() && !pending_requests_.empty() &&
      !pending_requests_.back().HasConnectRequest()) {
    if (!request.activation_token.empty()) {
      pending_requests_.back().activation_token =
          std::move(request.activation_token);
    }
    return;
  }
  if (pending_requests_.size() >= kMaxQueuedActivationRequests) {
    pending_requests_.front().ClearSensitive();
    pending_requests_.pop_front();
  }
  pending_requests_.push_back(std::move(request));
}

bool InstanceActivationReceiver::Start(std::string& error) {
  error.clear();
  if (socket_ >= 0) return true;
  const auto path = ActivationPath(application_, error);
  if (path.empty() || !PrivateDirectory(true, error)) return false;
  // The caller holds the client lease. Any socket left at this path is from a
  // crashed GUI, and may be removed without disrupting another live instance.
  struct stat info{};
  if (lstat(path.c_str(), &info) == 0) {
    if (!S_ISSOCK(info.st_mode) || info.st_uid != geteuid()) {
      error = "Activation endpoint is not a socket owned by this user";
      return false;
    }
    if (unlink(path.c_str()) != 0) {
      error = "Cannot remove stale activation socket: " + std::string(strerror(errno));
      return false;
    }
  } else if (errno != ENOENT) {
    error = "Cannot inspect activation socket: " + std::string(strerror(errno));
    return false;
  }
  const int fd = CreateSocket(SOCK_STREAM, error);
  if (fd < 0) return false;
  const auto address = Address(path);
  if (bind(fd, reinterpret_cast<const sockaddr*>(&address), AddressSize(path)) != 0) {
    error = "Cannot bind activation socket: " + std::string(strerror(errno));
    close(fd);
    return false;
  }
  if (chmod(path.c_str(), 0600) != 0) {
    error = "Cannot restrict activation socket permissions: " +
            std::string(strerror(errno));
    unlink(path.c_str());
    close(fd);
    return false;
  }
  if (listen(fd, 16) != 0) {
    error = "Cannot listen on activation socket: " + std::string(strerror(errno));
    unlink(path.c_str());
    close(fd);
    return false;
  }
  if (lstat(path.c_str(), &info) != 0) {
    error = "Cannot inspect bound activation socket: " + std::string(strerror(errno));
    unlink(path.c_str());
    close(fd);
    return false;
  }
  socket_ = fd;
  socket_path_ = path;
  socket_device_ = info.st_dev;
  socket_inode_ = info.st_ino;
  return true;
}

void InstanceActivationReceiver::DrainSocket() {
  if (socket_ < 0) return;
  // Bound each UI tick's work even if many duplicate launches arrive together.
  for (int i = 0; i < 32; ++i) {
    const int client = accept(socket_, nullptr, nullptr);
    if (client < 0) {
      if (errno == EINTR) continue;
      break;
    }
    if (fcntl(client, F_SETFD, FD_CLOEXEC) < 0 ||
        fcntl(client, F_SETFL, O_NONBLOCK) < 0 ||
        !VerifyPeerEffectiveUid(client)) {
      close(client);
      continue;
    }

    char buffer[kMaxActivationPayloadSize + 1];
    std::size_t total = 0;
    bool eof = false;
    bool overflow = false;
    const auto read_deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(50);

    while (true) {
      const ssize_t n =
          recv(client, buffer + total, sizeof(buffer) - total, 0);
      if (n > 0) {
        total += static_cast<std::size_t>(n);
        if (total > kMaxActivationPayloadSize) {
          overflow = true;
          break;
        }
        continue;
      }
      if (n == 0) {
        eof = true;
        break;
      }
      if (errno == EINTR) continue;
      if (errno == EAGAIN || errno == EWOULDBLOCK) {
        const auto now = std::chrono::steady_clock::now();
        if (now >= read_deadline) break;
        const auto remaining_ms =
            std::chrono::duration_cast<std::chrono::milliseconds>(
                read_deadline - now)
                .count();
        pollfd pfd{};
        pfd.fd = client;
        pfd.events = POLLIN;
        const int pr = poll(&pfd, 1, static_cast<int>(remaining_ms > 0 ? remaining_ms : 1));
        if (pr <= 0 && errno != EINTR) break;
        continue;
      }
      break;
    }
    close(client);

    if (!overflow && eof && total > 0) {
      InstanceActivationRequest parsed;
      if (DecodeActivationPayload(std::string_view(buffer, total), parsed)) {
        EnqueueRequest(std::move(parsed));
      }
    }
    SecureCleanseMemory(buffer, sizeof(buffer));
  }
}

bool InstanceActivationReceiver::TakeRequest(
    InstanceActivationRequest& request) {
  request.ClearSensitive();
  request = {};
  DrainSocket();
  if (pending_requests_.empty()) return false;
  request = std::move(pending_requests_.front());
  pending_requests_.pop_front();
  return true;
}

bool InstanceActivationReceiver::TakeRequest(std::string* activation_token) {
  if (activation_token) activation_token->clear();
  InstanceActivationRequest request;
  if (!TakeRequest(request)) return false;
  if (activation_token) *activation_token = std::move(request.activation_token);
  request.ClearSensitive();
  return true;
}

bool RequestInstanceActivation(const InstanceActivationRequest& request,
                               std::string& error,
                               const std::string& application) {
  error.clear();
  const auto path = ActivationPath(application, error);
  if (path.empty()) return false;

  InstanceActivationRequest effective = request;
#if defined(__linux__)
  if (effective.activation_token.empty()) {
    const auto token = Environment("XDG_ACTIVATION_TOKEN");
    if (!token.empty() && token.size() <= kMaxActivationTokenLength) {
      effective.activation_token = token;
    }
  }
#endif

  std::string payload;
  ScopedSensitiveString payload_guard{payload};
  if (!EncodeActivationPayload(effective, payload, error)) {
    return false;
  }

  const auto address = Address(path);
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(5);
  int last_error = ENOENT;
  do {
    if (PrivateDirectory(false, error)) {
      std::string socket_error;
      const int fd = CreateSocket(SOCK_STREAM, socket_error);
      if (fd < 0) {
        error = std::move(socket_error);
        return false;
      }
      int rc = connect(fd, reinterpret_cast<const sockaddr*>(&address),
                       AddressSize(path));
      if (rc != 0 && errno == EINPROGRESS) {
        pollfd pfd{};
        pfd.fd = fd;
        pfd.events = POLLOUT;
        const int pr = poll(&pfd, 1, 200);
        if (pr > 0) {
          int so_error = 0;
          socklen_t len = sizeof(so_error);
          if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_error, &len) == 0 &&
              so_error == 0) {
            rc = 0;
          } else {
            errno = so_error != 0 ? so_error : ECONNREFUSED;
          }
        } else {
          errno = EAGAIN;
        }
      }

      if (rc == 0) {
        const bool ok = SendAllNonBlocking(fd, payload, deadline, last_error);
        shutdown(fd, SHUT_WR);
        close(fd);
        if (ok) return true;
        if (last_error != EPIPE && last_error != ECONNRESET &&
            last_error != EAGAIN && last_error != EINTR) {
          break;
        }
      } else {
        last_error = errno;
        close(fd);
        if (last_error == EPROTOTYPE && !effective.HasConnectRequest()) {
          if (TryLegacyDatagramActivate(path, payload, last_error)) return true;
        }
        if (last_error != ENOENT && last_error != ECONNREFUSED &&
            last_error != EAGAIN && last_error != EINTR) {
          break;
        }
      }
    } else if (!error.empty()) {
      return false;
    }
    if (std::chrono::steady_clock::now() >= deadline) break;
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  } while (true);

  error = "Cannot notify the existing CrossDeck window in this graphical session: " +
          std::string(strerror(last_error));
  return false;
}

bool RequestInstanceActivation(std::string& error,
                               const std::string& application) {
  InstanceActivationRequest empty_request;
  return RequestInstanceActivation(empty_request, error, application);
}

}  // namespace crossdesk::platform
