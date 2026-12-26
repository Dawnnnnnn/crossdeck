#include "linux_unlock.h"

#include <fcntl.h>
#include <libintl.h>
#include <locale.h>
#include <poll.h>
#include <signal.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <systemd/sd-bus.h>
#include <systemd/sd-login.h>
#include <unistd.h>

#include <openssl/crypto.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <limits>
#include <mutex>
#include <thread>

#include "credential_store.h"

namespace crossdesk::linux_unlock {
struct HostRequest {
  std::atomic<Outcome> outcome{Outcome::pending};
};

namespace {
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
using Bus = std::unique_ptr<sd_bus, decltype(&sd_bus_flush_close_unref)>;
using Message = std::unique_ptr<sd_bus_message, decltype(&sd_bus_message_unref)>;
constexpr char kLogin[] = "org.freedesktop.login1";
constexpr char kSession[] = "org.freedesktop.login1.Session";
constexpr char kManager[] = "org.gnome.DisplayManager.Manager";
constexpr char kPath[] = "/org/gnome/DisplayManager/Session";
constexpr char kVerifier[] = "org.gnome.DisplayManager.UserVerifier";
constexpr char kService[] = "gdm-password";
constexpr uint64_t kCallTimeout = 2000000;

class FailureBackoff {
 public:
  static constexpr size_t kDefaultMaxFailures = 3;
  static constexpr auto kDefaultWindow = std::chrono::minutes(5);
  static constexpr auto kDefaultCooldown = std::chrono::minutes(5);

  bool IsCoolingDown(Clock::time_point now = Clock::now()) {
    std::lock_guard lock(mutex_);
    if (!cooldown_active_) return false;
    if (now >= cooldown_until_) {
      cooldown_active_ = false;
      failures_.clear();
      return false;
    }
    return true;
  }

  uint32_t RemainingCooldownMs(Clock::time_point now = Clock::now()) {
    std::lock_guard lock(mutex_);
    if (!cooldown_active_) return 0;
    if (now >= cooldown_until_) {
      cooldown_active_ = false;
      failures_.clear();
      return 0;
    }
    const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
        cooldown_until_ - now);
    if (remaining.count() <= 0) return 0;
    constexpr int64_t kMaxMs = static_cast<int64_t>(std::numeric_limits<uint32_t>::max());
    return remaining.count() > kMaxMs ? std::numeric_limits<uint32_t>::max()
                                      : static_cast<uint32_t>(remaining.count());
  }

  void RecordFailure(Clock::time_point now = Clock::now()) {
    std::lock_guard lock(mutex_);
    if (cooldown_active_ && now < cooldown_until_) return;
    if (cooldown_active_) {
      cooldown_active_ = false;
      failures_.clear();
    }
    while (!failures_.empty() && now - failures_.front() >= kDefaultWindow) {
      failures_.pop_front();
    }
    failures_.push_back(now);
    if (failures_.size() >= kDefaultMaxFailures) {
      cooldown_active_ = true;
      cooldown_until_ = now + kDefaultCooldown;
      failures_.clear();
    }
  }

  void RecordSuccess() {
    std::lock_guard lock(mutex_);
    cooldown_active_ = false;
    cooldown_until_ = {};
    failures_.clear();
  }

 private:
  std::mutex mutex_;
  std::deque<Clock::time_point> failures_;
  bool cooldown_active_ = false;
  Clock::time_point cooldown_until_{};
};

FailureBackoff& Backoff() {
  static FailureBackoff backoff;
  return backoff;
}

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

void CloseInheritedDescriptorsAfterFork() noexcept {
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
            fd != dir_fd) {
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
    close(fd);
  }
}

class ScopedCleanseString {
 public:
  explicit ScopedCleanseString(std::string& value) : value_(value) {}
  ~ScopedCleanseString() {
    if (!value_.empty()) {
      OPENSSL_cleanse(value_.data(), value_.size());
      value_.clear();
    }
  }
  ScopedCleanseString(const ScopedCleanseString&) = delete;
  ScopedCleanseString& operator=(const ScopedCleanseString&) = delete;

 private:
  std::string& value_;
};

std::string TakeString(char* value) {
  std::string result = value ? value : "";
  std::free(value);
  return result;
}

std::string SessionProperty(int (*read)(const char*, char**), const std::string& id) {
  char* value = nullptr;
  read(id.c_str(), &value);
  return TakeString(value);
}

Bus SystemBus() {
  sd_bus* bus = nullptr;
  if (sd_bus_open_system(&bus) >= 0) sd_bus_set_method_call_timeout(bus, kCallTimeout);
  return {bus, sd_bus_flush_close_unref};
}

struct Login1SessionInfo {
  bool valid = false;
  bool locked = false;
  bool is_gnome_gdm = false;
  std::string session;
  std::string username;
  std::string account;
};

Login1SessionInfo QueryLogin1Session() {
  Login1SessionInfo info{};
  if (getuid() == 0 || geteuid() != getuid() || std::getenv("CROSSDESK_HEADLESS_ACTIVE"))
    return info;
  char* value = nullptr;
  if (sd_pid_get_session(0, &value) < 0 && sd_uid_get_display(getuid(), &value) < 0) return info;
  const auto id = TakeString(value);
  const char* inherited = std::getenv("XDG_SESSION_ID");
  if (inherited && *inherited && id != inherited) return info;
  uid_t owner = 0;
  if (sd_session_get_uid(id.c_str(), &owner) < 0 || owner != getuid() ||
      sd_session_is_active(id.c_str()) <= 0 || sd_session_is_remote(id.c_str()) != 0 ||
      SessionProperty(sd_session_get_class, id) != "user" ||
      SessionProperty(sd_session_get_seat, id).empty())
    return info;
  const auto type = SessionProperty(sd_session_get_type, id);
  if (type != "wayland" && type != "x11") return info;

  auto bus = SystemBus();
  sd_bus_message* raw = nullptr;
  if (!bus || sd_bus_call_method(bus.get(), kLogin, "/org/freedesktop/login1",
                                 "org.freedesktop.login1.Manager", "GetSession", nullptr, &raw, "s",
                                 id.c_str()) < 0)
    return info;
  Message session(raw, sd_bus_message_unref);
  const char* path = nullptr;
  int locked = 0;
  if (sd_bus_message_read(session.get(), "o", &path) <= 0 ||
      sd_bus_get_property_trivial(bus.get(), kLogin, path, kSession, "LockedHint", nullptr, 'b',
                                  &locked) < 0)
    return info;
  value = nullptr;
  if (sd_bus_get_property_string(bus.get(), kLogin, path, kSession, "Name", nullptr, &value) < 0)
    return info;
  auto name = TakeString(value);
  if (name.empty()) return info;

  const char* desktop = std::getenv("XDG_CURRENT_DESKTOP");
  const bool is_gnome =
      desktop && (":" + std::string(desktop) + ":").find(":GNOME:") != std::string::npos;
  const bool is_gdm = SessionProperty(sd_session_get_service, id).starts_with("gdm-");

  info.valid = true;
  info.locked = (locked != 0);
  info.is_gnome_gdm = is_gnome && is_gdm;
  info.session = id;
  info.username = name;
  info.account = "linux:" + std::to_string(owner) + ":" + name;
  return info;
}

// A systemd user service may live outside the session scope. GDM also resolves
// such callers to their user's graphical session. Never follow a different VT.
LockedConsole ReadConsole(bool want_locked) {
  const auto info = QueryLogin1Session();
  if (!info.valid || !info.is_gnome_gdm || info.locked != want_locked) return {};
  return {info.session, info.username, info.account};
}

bool PasswordAuthenticationEnabled() {
  // Read the effective GNOME login-screen policy directly via /usr/bin/gsettings
  // without spawning /bin/sh. CrossDesk links a private GLib for its media stack.
  int pipe_fds[2] = {-1, -1};
  if (pipe2(pipe_fds, O_CLOEXEC | O_NONBLOCK) != 0) return false;

  char executable[] = "/usr/bin/gsettings";
  char arg_get[] = "get";
  char arg_schema[] = "org.gnome.login-screen";
  char arg_key[] = "enable-password-authentication";
  char* argv[] = {executable, arg_get, arg_schema, arg_key, nullptr};

  const pid_t pid = fork();
  if (pid < 0) {
    close(pipe_fds[0]);
    close(pipe_fds[1]);
    return false;
  }
  if (pid == 0) {
    close(pipe_fds[0]);
    if (dup2(pipe_fds[1], STDOUT_FILENO) < 0) _exit(127);
    close(pipe_fds[1]);
    const int dev_null = open("/dev/null", O_RDWR);
    if (dev_null >= 0) {
      (void)dup2(dev_null, STDIN_FILENO);
      (void)dup2(dev_null, STDERR_FILENO);
      if (dev_null > STDERR_FILENO) close(dev_null);
    }
    CloseInheritedDescriptorsAfterFork();
    execv(executable, argv);
    _exit(127);
  }

  close(pipe_fds[1]);
  std::string output;
  const auto deadline = Clock::now() + 2s;
  bool timed_out = false;
  while (output.size() < 32) {
    const auto now = Clock::now();
    if (now >= deadline) {
      timed_out = true;
      break;
    }
    const auto remaining_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now)
            .count();
    pollfd pfd{pipe_fds[0], POLLIN, 0};
    const int ready = poll(&pfd, 1, static_cast<int>(remaining_ms));
    if (ready < 0) {
      if (errno == EINTR) continue;
      break;
    }
    if (ready == 0) {
      timed_out = true;
      break;
    }
    char chunk[32];
    const ssize_t n = read(pipe_fds[0], chunk, sizeof(chunk));
    if (n > 0) {
      output.append(chunk, static_cast<size_t>(n));
    } else if (n == 0) {
      break;
    } else if (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK) {
      break;
    }
  }
  close(pipe_fds[0]);

  int status = 0;
  pid_t waited = 0;
  if (!timed_out) {
    const auto wait_deadline = std::min(deadline, Clock::now() + 500ms);
    for (;;) {
      waited = waitpid(pid, &status, WNOHANG);
      if (waited != 0) break;
      if (Clock::now() >= wait_deadline) {
        timed_out = true;
        break;
      }
      std::this_thread::sleep_for(10ms);
    }
  }
  if (timed_out || waited == 0) {
    kill(pid, SIGKILL);
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    return false;
  }
  if (waited != pid || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
    return false;
  }
  return output == "true\n";
}

bool Matches(const LockedConsole& expected, bool locked) {
  const auto actual = ReadConsole(locked);
  return !actual.session.empty() && actual.session == expected.session &&
         actual.account == expected.account;
}

Bus OpenVerifier(const std::string& username) {
  auto system = SystemBus();
  Bus peer(nullptr, sd_bus_flush_close_unref);
  sd_bus_message* raw = nullptr;
  if (!system ||
      sd_bus_call_method(system.get(), "org.gnome.DisplayManager",
                         "/org/gnome/DisplayManager/Manager", kManager,
                         "OpenReauthenticationChannel", nullptr, &raw, "s", username.c_str()) < 0)
    return peer;
  Message reply(raw, sd_bus_message_unref);
  const char* address = nullptr;
  sd_bus* connection = nullptr;
  if (sd_bus_message_read(reply.get(), "s", &address) <= 0 ||
      !std::string_view(address).starts_with("unix:") || sd_bus_new(&connection) < 0)
    return peer;
  peer.reset(connection);
  if (sd_bus_set_address(connection, address) < 0 ||
      sd_bus_set_method_call_timeout(connection, kCallTimeout) < 0 || sd_bus_start(connection) < 0)
    peer.reset();
  return peer;
}

bool IsPasswordPrompt(std::string_view prompt) {
  auto trim = [](std::string_view s) { return s.substr(0, s.find_last_not_of(" \t") + 1); };
  if (trim(prompt) == "Password:") return true;
  // PAM supplies localized prompts. Limit gettext's locale to this worker.
  locale_t locale = newlocale(LC_ALL_MASK, "", nullptr);
  if (!locale) return false;
  locale_t previous = uselocale(locale);
  const bool matches = trim(prompt) == trim(dgettext("Linux-PAM", "Password: "));
  uselocale(previous);
  freelocale(locale);
  return matches;
}

bool Answer(sd_bus* bus, const std::string& password) {
  sd_bus_message* raw = nullptr;
  if (sd_bus_message_new_method_call(bus, &raw, nullptr, kPath, kVerifier, "AnswerQuery") < 0)
    return false;
  Message answer(raw, sd_bus_message_unref);
  sd_bus_message_sensitive(raw);
  return sd_bus_message_append(raw, "ss", kService, password.c_str()) >= 0 &&
         sd_bus_call(bus, raw, kCallTimeout, nullptr, nullptr) >= 0;
}

Outcome Authenticate(const LockedConsole& console, credential_store::Secret& password,
                     const std::weak_ptr<HostRequest>& request) {
  ScopedCleanseString cleanse_guard(password.text);
  // GDM associates reauthentication channels with the caller PID. Only one
  // controller at a time may converse with this process's session worker.
  static std::mutex conversation;
  std::unique_lock lock(conversation, std::try_to_lock);
  if (!lock || request.expired() || Backoff().IsCoolingDown() ||
      !Matches(console, true) || !PasswordAuthenticationEnabled())
    return Outcome::expired;
  auto peer = OpenVerifier(console.username);
  if (!peer || sd_bus_call_method(peer.get(), nullptr, kPath, kVerifier, "BeginVerificationForUser",
                                  nullptr, nullptr, "ss", kService, console.username.c_str()) < 0)
    return Outcome::expired;

  const auto deadline = std::chrono::steady_clock::now() + 20s;
  bool answered = false;
  while (!request.expired() && std::chrono::steady_clock::now() < deadline) {
    sd_bus_message* raw = nullptr;
    const int rc = sd_bus_process(peer.get(), &raw);
    Message signal(raw, sd_bus_message_unref);
    if (rc < 0) break;
    if (!rc) {
      if (sd_bus_wait(peer.get(), 100000) < 0) break;
      continue;
    }
    if (!raw || !sd_bus_message_is_signal(raw, kVerifier, nullptr) ||
        std::strcmp(sd_bus_message_get_path(raw), kPath) != 0)
      continue;
    const char* service = nullptr;
    if (sd_bus_message_read(raw, "s", &service) <= 0 || std::strcmp(service, kService) != 0)
      continue;
    const std::string_view member = sd_bus_message_get_member(raw);
    if (member == "SecretInfoQuery") {
      const char* prompt = nullptr;
      if (answered || sd_bus_message_read(raw, "s", &prompt) <= 0 || !IsPasswordPrompt(prompt) ||
          !Matches(console, true) || request.expired() || !Answer(peer.get(), password.text))
        break;
      OPENSSL_cleanse(password.text.data(), password.text.size());
      password.text.clear();
      answered = true;
    } else if (member == "VerificationComplete") {
      // GDM performs the unlock itself. An unrelated manual unlock or a
      // successful password check without an unlocked desktop cannot save a password.
      if (!answered) break;
      while (!request.expired() && std::chrono::steady_clock::now() < deadline) {
        if (Matches(console, false)) {
          Backoff().RecordSuccess();
          return Outcome::accepted;
        }
        std::this_thread::sleep_for(100ms);
      }
      break;
    } else if (member == "VerificationFailed") {
      if (answered) {
        Backoff().RecordFailure();
        return Outcome::rejected;
      }
      return Outcome::expired;
    } else if (member == "InfoQuery" || member == "ServiceUnavailable" ||
               member == "ConversationStopped") {
      break;
    }
  }
  return Outcome::expired;
}
}  // namespace

LockedConsole CurrentLock() {
  if (Backoff().IsCoolingDown()) return {};
  auto console = ReadConsole(true);
  if (!console.session.empty() && !PasswordAuthenticationEnabled()) return {};
  return console;
}

LockStatusSnapshot QueryLockStatus() {
  LockStatusSnapshot snapshot{};
  const auto info = QueryLogin1Session();
  if (!info.valid || !info.locked) {
    return snapshot;
  }
  snapshot.locked = true;
  if (!info.is_gnome_gdm) {
    snapshot.unlockable = false;
    snapshot.reason = "unsupported_desktop";
    return snapshot;
  }
  if (!PasswordAuthenticationEnabled()) {
    snapshot.unlockable = false;
    snapshot.reason = "password_auth_disabled";
    return snapshot;
  }
  snapshot.unlockable = true;
  snapshot.cooldown_remaining_ms = Backoff().RemainingCooldownMs(Clock::now());
  if (snapshot.cooldown_remaining_ms > 0) {
    snapshot.reason = "cooldown";
  }
  return snapshot;
}
bool StillLocked(const LockedConsole& console) { return Matches(console, true); }

std::shared_ptr<HostRequest> Request(const LockedConsole& console, std::string_view password) {
  auto request = std::make_shared<HostRequest>();
  auto secret = std::make_shared<credential_store::Secret>();
  secret->text.assign(password);
  std::thread([console, secret, weak = std::weak_ptr(request)] {
    const auto outcome = Authenticate(console, *secret, weak);
    if (auto active = weak.lock()) active->outcome = outcome;
  }).detach();
  return request;
}
Outcome Poll(const std::shared_ptr<HostRequest>& request) { return request->outcome.load(); }
}  // namespace crossdesk::linux_unlock
