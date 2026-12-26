#include "platform/instance_activation.h"

#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <iostream>
#include <string>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

namespace {

int g_failures = 0;

void Expect(bool condition, const char* message) {
  if (!condition) {
    std::cerr << "[FAIL] " << message << '\n';
    ++g_failures;
  }
}

std::string ComputeTestSocketPath(const std::string& application,
                                  const std::string& display) {
  const std::string session = "x11:" + display;
  std::uint64_t hash = 14695981039346656037ull;
  for (unsigned char byte : application + '\0' + session) {
    hash ^= byte;
    hash *= 1099511628211ull;
  }
  return "/tmp/crossdeck-activation-" + std::to_string(geteuid()) + "/" +
         std::to_string(hash) + ".sock";
}

bool SendRawUnixStream(const std::string& path, const std::string& bytes) {
  const int fd = socket(AF_UNIX, SOCK_STREAM, 0);
  if (fd < 0) return false;
  sockaddr_un addr{};
  addr.sun_family = AF_UNIX;
  std::memcpy(addr.sun_path, path.c_str(), path.size() + 1);
  const auto addr_len =
      static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + path.size() + 1);
  if (connect(fd, reinterpret_cast<const sockaddr*>(&addr), addr_len) != 0) {
    close(fd);
    return false;
  }
  std::size_t sent = 0;
  while (sent < bytes.size()) {
    const ssize_t n = send(fd, bytes.data() + sent, bytes.size() - sent,
                           MSG_NOSIGNAL);
    if (n <= 0) break;
    sent += static_cast<std::size_t>(n);
  }
  shutdown(fd, SHUT_WR);
  close(fd);
  return sent == bytes.size();
}

void TestDeviceIdClassification() {
  using crossdesk::platform::IsNineDigitDeviceIdTarget;
  std::string compact;

  Expect(IsNineDigitDeviceIdTarget("123456789", &compact) &&
             compact == "123456789",
         "Plain 9-digit device ID must match");
  Expect(IsNineDigitDeviceIdTarget("123 456 789", &compact) &&
             compact == "123456789",
         "Spaced 9-digit device ID must match");
  Expect(IsNineDigitDeviceIdTarget("  987-654-321  ", &compact) &&
             compact == "987654321",
         "Hyphenated 9-digit device ID must match");

  Expect(!IsNineDigitDeviceIdTarget("192.168.1.10"),
         "IPv4 address must not be classified as device ID");
  Expect(!IsNineDigitDeviceIdTarget("192.168.1.10:52888"),
         "IPv4:port must not be classified as device ID");
  Expect(!IsNineDigitDeviceIdTarget("[::1]:52888"),
         "Bracketed IPv6 must not be classified as device ID");
  Expect(!IsNineDigitDeviceIdTarget("2001:db8::1"),
         "IPv6 address must not be classified as device ID");
  Expect(!IsNineDigitDeviceIdTarget("host.local:52888"),
         "Hostname:port must not be classified as device ID");
  Expect(!IsNineDigitDeviceIdTarget("123456789:52888"),
         "9-digit host with port must not be classified as device ID");
  Expect(!IsNineDigitDeviceIdTarget("12345678"),
         "8-digit number must not match device ID");
  Expect(!IsNineDigitDeviceIdTarget("1234567890"),
         "10-digit number must not match device ID");
  Expect(!IsNineDigitDeviceIdTarget("-123456789"),
         "Leading hyphen must not match device ID");
  Expect(!IsNineDigitDeviceIdTarget("123456789-"),
         "Trailing hyphen must not match device ID");
  Expect(!IsNineDigitDeviceIdTarget(""), "Empty string must not match");
}

void TestWireCodecAndValidation() {
  using namespace crossdesk::platform;
  std::string payload;
  std::string error;

  // Empty activation uses legacy v1 format.
  InstanceActivationRequest empty_req;
  Expect(EncodeActivationPayload(empty_req, payload, error) &&
             payload == "CrossDeck.Activate.v1",
         "Empty activation must encode to v1 wire format");
  InstanceActivationRequest decoded;
  Expect(DecodeActivationPayload(payload, decoded) &&
             !decoded.HasConnectRequest() && decoded.activation_token.empty(),
         "Legacy empty v1 payload must decode cleanly");

  // Wayland token-only activation uses legacy v1+token format.
  InstanceActivationRequest token_req;
  token_req.activation_token = "wayland-token-abc123";
  Expect(EncodeActivationPayload(token_req, payload, error) &&
             payload.rfind("CrossDeck.Activate.v1", 0) == 0,
         "Token-only activation must stay compatible with v1 wire format");
  Expect(DecodeActivationPayload(payload, decoded) &&
             !decoded.HasConnectRequest() &&
             decoded.activation_token == "wayland-token-abc123",
         "Legacy v1 token payload must decode cleanly");

  // Full v2 connect payload round-trip.
  InstanceActivationRequest connect_req;
  connect_req.activation_token = "xdg-tok-999";
  connect_req.connect_target = "192.168.10.20:52888";
  connect_req.connect_password = "MySecretPassword!123";
  connect_req.view_only = true;
  connect_req.file_transfer = true;
  connect_req.port_forward = true;
  connect_req.remote_app_mode = true;
  connect_req.remote_app = "Terminal";
  Expect(EncodeActivationPayload(connect_req, payload, error),
         "Full v2 connect request must encode");
  Expect(DecodeActivationPayload(payload, decoded) &&
             decoded.HasConnectRequest() &&
             decoded.activation_token == "xdg-tok-999" &&
             decoded.connect_target == "192.168.10.20:52888" &&
             decoded.connect_password == "MySecretPassword!123" &&
             decoded.view_only && decoded.file_transfer &&
             decoded.port_forward && decoded.remote_app_mode &&
             decoded.remote_app == "Terminal",
         "Full v2 connect request must round-trip cleanly");

  // Reject malformed payloads.
  std::string bad_flags = payload;
  bad_flags[22] = static_cast<char>(bad_flags[22] | 0x80);
  Expect(!DecodeActivationPayload(bad_flags, decoded),
         "Unknown flag bits must be rejected");

  std::string bad_reserved = payload;
  bad_reserved[23] = 0x01;
  Expect(!DecodeActivationPayload(bad_reserved, decoded),
         "Non-zero reserved byte must be rejected");

  std::string trailing = payload + "X";
  Expect(!DecodeActivationPayload(trailing, decoded),
         "Trailing bytes must be rejected");

  std::string truncated = payload.substr(0, payload.size() - 2);
  Expect(!DecodeActivationPayload(truncated, decoded),
         "Truncated v2 payload must be rejected");

  std::string oversized(kMaxActivationPayloadSize + 1, 'A');
  Expect(!DecodeActivationPayload(oversized, decoded),
         "Oversized payload must be rejected");

  // Reject control characters in connect_target.
  InstanceActivationRequest ctrl_req;
  ctrl_req.connect_target = "123456789\nEvil";
  Expect(!EncodeActivationPayload(ctrl_req, payload, error),
         "Control characters in connect_target must be rejected");

  // Memory cleanse check.
  char secret_buf[16];
  std::memcpy(secret_buf, "TopSecret123456", 16);
  SecureCleanseMemory(secret_buf, sizeof(secret_buf));
  bool all_zero = true;
  for (char c : secret_buf) {
    if (c != 0) all_zero = false;
  }
  Expect(all_zero, "SecureCleanseMemory must zero all bytes");
}

void TestCliArgumentParsingAndPasswordFd() {
  using namespace crossdesk::platform;
  InstanceActivationRequest req;
  std::string err;

  // No connect flags -> kNone.
  {
    const char* argv[] = {"crossdeck", "--autostart"};
    Expect(ParseCliConnectArguments(2, argv, req, err) ==
               CliConnectParseStatus::kNone,
           "Launch without connect flags must return kNone");
  }

  // Plaintext --password must be rejected (both forms, with or without --connect).
  {
    const char* argv[] = {"crossdeck", "--connect", "123456789", "--password",
                          "secret"};
    Expect(ParseCliConnectArguments(5, argv, req, err) ==
               CliConnectParseStatus::kError,
           "Plaintext --password <plain> must be rejected");
  }
  {
    const char* argv[] = {"crossdeck", "--connect=123456789",
                          "--password=secret"};
    Expect(ParseCliConnectArguments(3, argv, req, err) ==
               CliConnectParseStatus::kError,
           "Plaintext --password=<plain> must be rejected");
  }
  {
    const char* argv[] = {"crossdeck", "--password", "secret"};
    Expect(ParseCliConnectArguments(3, argv, req, err) ==
               CliConnectParseStatus::kError,
           "Standalone --password must be rejected");
  }

  // Mode flags without --connect must fail.
  {
    const char* argv[] = {"crossdeck", "--view-only"};
    Expect(ParseCliConnectArguments(2, argv, req, err) ==
               CliConnectParseStatus::kError,
           "Mode options without --connect must fail");
  }

  // Missing target value.
  {
    const char* argv[] = {"crossdeck", "--connect"};
    Expect(ParseCliConnectArguments(2, argv, req, err) ==
               CliConnectParseStatus::kError,
           "--connect without target must fail");
  }

  // Valid --password-fd reading from a real POSIX pipe and auto-closing fd > 2.
  {
    int pipe_fds[2] = {-1, -1};
    Expect(pipe(pipe_fds) == 0, "pipe() must succeed for --password-fd test");
    const char* secret = "PipeSecret#99\r\n";
    Expect(write(pipe_fds[1], secret, std::strlen(secret)) ==
               static_cast<ssize_t>(std::strlen(secret)),
           "Writing password into pipe must succeed");
    close(pipe_fds[1]);

    setenv("CROSSDECK_PASSWORD", "StaleEnvSecret", 1);
    const std::string fd_arg = std::to_string(pipe_fds[0]);
    const char* argv[] = {"crossdeck",    "--connect",    "123 456 789",
                          "--view-only",  "--remote-app", "CodeEditor",
                          "--password-fd", fd_arg.c_str()};
    const auto status = ParseCliConnectArguments(8, argv, req, err, true);
    Expect(status == CliConnectParseStatus::kOk,
           "Valid --connect with --password-fd must parse");
    Expect(req.connect_target == "123 456 789" &&
               req.connect_password == "PipeSecret#99" && req.view_only &&
               req.remote_app_mode && req.remote_app == "CodeEditor",
           "--password-fd must override env and trim CRLF");
    Expect(std::getenv("CROSSDECK_PASSWORD") == nullptr,
           "CROSSDECK_PASSWORD env var must be cleared after parsing");
    Expect(fcntl(pipe_fds[0], F_GETFD) == -1 && errno == EBADF,
           "Non-stdio password fd must be closed after reading");
  }

  // Standalone --remote-app followed by another flag must not swallow that flag.
  {
    setenv("CROSSDECK_PASSWORD", "EnvPass123\n", 1);
    const char* argv[] = {"crossdeck", "--connect=192.168.1.50:52888",
                          "--remote-app", "--file-transfer", "--port-forward"};
    const auto status = ParseCliConnectArguments(5, argv, req, err, true);
    Expect(status == CliConnectParseStatus::kOk &&
               req.connect_target == "192.168.1.50:52888" &&
               req.remote_app_mode && req.remote_app.empty() &&
               req.file_transfer && req.port_forward &&
               req.connect_password == "EnvPass123",
           "Standalone --remote-app and CROSSDECK_PASSWORD fallback must work");
    Expect(std::getenv("CROSSDECK_PASSWORD") == nullptr,
           "CROSSDECK_PASSWORD must be cleared after env read");
  }

  // Legacy CROSSDESK_PASSWORD env fallback.
  {
    unsetenv("CROSSDECK_PASSWORD");
    setenv("CROSSDESK_PASSWORD", "LegacyEnvPass", 1);
    const char* argv[] = {"crossdeck", "--connect", "[::1]:52888"};
    const auto status = ParseCliConnectArguments(3, argv, req, err, true);
    Expect(status == CliConnectParseStatus::kOk &&
               req.connect_target == "[::1]:52888" &&
               req.connect_password == "LegacyEnvPass",
           "Legacy CROSSDESK_PASSWORD env fallback must work");
    Expect(std::getenv("CROSSDESK_PASSWORD") == nullptr,
           "CROSSDESK_PASSWORD must be cleared after env read");
  }

  // --password-fd rejecting NUL bytes and invalid descriptor specs.
  {
    int pipe_fds[2] = {-1, -1};
    Expect(pipe(pipe_fds) == 0, "pipe() for NUL test must succeed");
    const char bad_secret[] = {'a', 'b', '\0', 'c'};
    Expect(write(pipe_fds[1], bad_secret, sizeof(bad_secret)) ==
               static_cast<ssize_t>(sizeof(bad_secret)),
           "write() for NUL test must succeed");
    close(pipe_fds[1]);
    const std::string fd_arg = std::to_string(pipe_fds[0]);
    const char* argv[] = {"crossdeck", "--connect", "123456789",
                          "--password-fd", fd_arg.c_str()};
    Expect(ParseCliConnectArguments(5, argv, req, err) ==
               CliConnectParseStatus::kError,
           "--password-fd containing NUL bytes must be rejected");
  }
  {
    const char* argv[] = {"crossdeck", "--connect", "123456789",
                          "--password-fd=not-a-fd"};
    Expect(ParseCliConnectArguments(4, argv, req, err) ==
               CliConnectParseStatus::kError,
           "Non-numeric --password-fd must be rejected");
  }

  // Process-local launch handoff.
  {
    InstanceActivationRequest launch;
    launch.connect_target = "987654321";
    launch.connect_password = "ColdLaunchSecret";
    launch.view_only = true;
    SetPendingLaunchActivationRequest(std::move(launch));

    InstanceActivationRequest taken;
    Expect(TakePendingLaunchActivationRequest(taken) &&
               taken.connect_target == "987654321" &&
               taken.connect_password == "ColdLaunchSecret" && taken.view_only,
           "Pending launch handoff must deliver queued connect request");
    Expect(!TakePendingLaunchActivationRequest(taken),
           "Pending launch handoff must be consumed once");
  }
}

void TestRealPosixUnixSocketIpc() {
  using namespace crossdesk::platform;

  unsetenv("CROSSDESK_HEADLESS_ACTIVE");
  unsetenv("WAYLAND_DISPLAY");
  setenv("DISPLAY", ":99", 1);

  const std::string app = "CrossDeckIpcTest-" + std::to_string(getpid());
  const std::string sock_path = ComputeTestSocketPath(app, ":99");
  const std::string dir_path =
      "/tmp/crossdeck-activation-" + std::to_string(geteuid());

  InstanceActivationReceiver receiver(app);
  std::string error;
  Expect(receiver.Start(error), "InstanceActivationReceiver::Start must succeed");
  if (!error.empty()) {
    std::cerr << "  Start error: " << error << '\n';
    return;
  }

  // Verify 0700 directory and 0600 socket owned by current euid.
  struct stat dir_stat{};
  Expect(lstat(dir_path.c_str(), &dir_stat) == 0 && S_ISDIR(dir_stat.st_mode) &&
             dir_stat.st_uid == geteuid() && (dir_stat.st_mode & 0777) == 0700,
         "Activation directory must exist with mode 0700 owned by geteuid()");
  struct stat sock_stat{};
  Expect(lstat(sock_path.c_str(), &sock_stat) == 0 &&
             S_ISSOCK(sock_stat.st_mode) && sock_stat.st_uid == geteuid() &&
             (sock_stat.st_mode & 0777) == 0600,
         "Activation socket must exist with mode 0600 owned by geteuid()");

  // 1. Legacy empty activation and XDG_ACTIVATION_TOKEN compatibility.
  setenv("XDG_ACTIVATION_TOKEN", "xdg-wayland-token-01", 1);
  Expect(RequestInstanceActivation(error, app),
         "Empty RequestInstanceActivation must succeed");
  std::string received_token;
  Expect(receiver.TakeRequest(&received_token) &&
             received_token == "xdg-wayland-token-01",
         "Legacy TakeRequest(string*) must receive XDG_ACTIVATION_TOKEN");
  Expect(!receiver.TakeRequest(&received_token),
         "Queue must be empty after draining empty activation");
  unsetenv("XDG_ACTIVATION_TOKEN");

  // 2. Same-UID cross-process --connect + --password-fd over real Unix socket.
  {
    int pipe_fds[2] = {-1, -1};
    Expect(pipe(pipe_fds) == 0, "pipe() for cross-process IPC test must succeed");
    const char* secret = "CrossProc#Pass42\n";
    Expect(write(pipe_fds[1], secret, std::strlen(secret)) ==
               static_cast<ssize_t>(std::strlen(secret)),
           "Writing password to pipe must succeed");
    close(pipe_fds[1]);

    const pid_t child = fork();
    Expect(child >= 0, "fork() for same-UID sender test must succeed");
    if (child == 0) {
      const std::string fd_arg = std::to_string(pipe_fds[0]);
      const char* argv[] = {"crossdeck",       "--connect",   "987654321",
                            "--port-forward",  "--remote-app", "Terminal",
                            "--password-fd",   fd_arg.c_str()};
      InstanceActivationRequest req;
      std::string child_err;
      if (ParseCliConnectArguments(8, argv, req, child_err, true) !=
          CliConnectParseStatus::kOk) {
        _exit(10);
      }
      if (!RequestInstanceActivation(req, child_err, app)) {
        _exit(11);
      }
      _exit(0);
    }
    close(pipe_fds[0]);
    int wstatus = 0;
    Expect(waitpid(child, &wstatus, 0) == child && WIFEXITED(wstatus) &&
               WEXITSTATUS(wstatus) == 0,
           "Same-UID child sender process must exit 0");

    InstanceActivationRequest received;
    Expect(receiver.TakeRequest(received) && received.HasConnectRequest() &&
               received.connect_target == "987654321" &&
               received.connect_password == "CrossProc#Pass42" &&
               !received.view_only && !received.file_transfer &&
               received.port_forward && received.remote_app_mode &&
               received.remote_app == "Terminal",
           "Receiver must accept same-UID cross-process connect payload");
    Expect(!receiver.TakeRequest(received),
           "Queue must be empty after draining connect payload");
  }

  // 3. Reject oversized, malformed, and truncated payloads on the live socket.
  Expect(SendRawUnixStream(sock_path,
                           std::string(kMaxActivationPayloadSize + 128, 'Z')),
         "Raw oversized write must transmit to socket");
  Expect(SendRawUnixStream(sock_path, "NotCrossDeck.v99\0bad"),
         "Raw malformed write must transmit to socket");
  Expect(SendRawUnixStream(sock_path, std::string("CrossDeck.Activate.v2\0\0\0", 24)),
         "Raw truncated v2 write must transmit to socket");

  InstanceActivationRequest rejected;
  Expect(!receiver.TakeRequest(rejected),
         "Oversized, malformed, and truncated payloads must all be rejected");

  // 4. Stalled peer must not block the UI thread; valid follow-up still works.
  {
    const int stall_fd = socket(AF_UNIX, SOCK_STREAM, 0);
    Expect(stall_fd >= 0, "Stall test socket creation must succeed");
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    std::memcpy(addr.sun_path, sock_path.c_str(), sock_path.size() + 1);
    const auto addr_len = static_cast<socklen_t>(
        offsetof(sockaddr_un, sun_path) + sock_path.size() + 1);
    Expect(connect(stall_fd, reinterpret_cast<const sockaddr*>(&addr),
                   addr_len) == 0,
           "Stall test client must connect");
    const char partial[] = "Cross";
    Expect(send(stall_fd, partial, 5, MSG_NOSIGNAL) == 5,
           "Stall test client partial send must succeed");

    const auto t0 = std::chrono::steady_clock::now();
    InstanceActivationRequest stall_out;
    Expect(!receiver.TakeRequest(stall_out),
           "Incomplete stalled payload must be rejected without crashing");
    const auto elapsed_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - t0)
            .count();
    Expect(elapsed_ms < 250,
           "Stalled peer read must stay bounded (< 250ms) for UI responsiveness");
    close(stall_fd);
  }

  // 5. Valid follow-up request after malicious/stalled peers must still succeed.
  {
    InstanceActivationRequest followup;
    followup.connect_target = "10.0.0.5:52888";
    followup.connect_password = "FollowUpPass";
    followup.file_transfer = true;
    Expect(RequestInstanceActivation(followup, error, app),
           "Valid follow-up IPC request must succeed after rejected peers");
    InstanceActivationRequest received;
    Expect(receiver.TakeRequest(received) &&
               received.connect_target == "10.0.0.5:52888" &&
               received.connect_password == "FollowUpPass" &&
               received.file_transfer,
           "Receiver must remain healthy and deliver valid follow-up payload");
  }
}

}  // namespace

int main() {
  TestDeviceIdClassification();
  TestWireCodecAndValidation();
  TestCliArgumentParsingAndPasswordFd();
  TestRealPosixUnixSocketIpc();

  if (g_failures != 0) {
    std::cerr << "cli_connect_ipc_test FAILED with " << g_failures
              << " failure(s).\n";
    return 1;
  }
  std::cout << "cli_connect_ipc_test PASSED (all checks succeeded).\n";
  return 0;
}
