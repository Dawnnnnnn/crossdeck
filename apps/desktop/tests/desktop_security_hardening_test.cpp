#include <bounded_json.h>
#include <file_transfer_core.h>
#include <port_forward_protocol.h>
#include <remote_app_protocol.h>

#include <cassert>
#include <cmath>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

#include "autostart/autostart.h"
#include "common/desktop_automation.h"
#include "config_center/config_center.h"
#include "features/devices/port_forward_ssh_launcher.h"
#include "platform/autostart_backend.h"
#include "platform/window_drag.h"
#include "runtime/device_login.h"
#include "runtime/port_forward_runtime.h"
#include "runtime/privacy_session_policy.h"
#include "runtime/remote_app_runtime.h"
#include "runtime/trusted_devices.h"
#if defined(__linux__) && !defined(__OHOS__)
#include "platform/linux/runtime_daemon.h"
#endif

#if !__has_include(<slint.h>)
#define CROSSDESK_GALLERY_WINDOW_STATE_CUSTOM_SLINT 1
namespace slint {
template <typename T>
struct Size {
  T width{};
  T height{};
  bool operator==(const Size& other) const = default;
};
template <typename T>
struct Point {
  T x{};
  T y{};
  bool operator==(const Point& other) const = default;
};
struct LogicalSize : Size<float> {
  LogicalSize() = default;
  explicit LogicalSize(Size<float> s) : Size<float>(s) {}
};
struct PhysicalSize : Size<uint32_t> {
  PhysicalSize() = default;
  explicit PhysicalSize(Size<uint32_t> s) : Size<uint32_t>(s) {}
};
struct LogicalPosition : Point<float> {
  LogicalPosition() = default;
  explicit LogicalPosition(Point<float> p) : Point<float>(p) {}
};
struct PhysicalPosition : Point<int32_t> {
  PhysicalPosition() = default;
  explicit PhysicalPosition(Point<int32_t> p) : Point<int32_t>(p) {}
};
class Window {
 public:
  float scale_factor() const { return 1.0f; }
  void set_size(LogicalSize) {}
  void set_position(LogicalPosition) {}
};
}  // namespace slint
#endif
#include "features/gallery/gallery_window_state.h"

namespace crossdesk {

namespace {
int g_launch_calls = 0;
std::string g_last_launch_app;

void SetEnvVar(const char* name, const char* value) {
#if defined(_WIN32)
  _putenv_s(name, value ? value : "");
#else
  if (value) {
    setenv(name, value, 1);
  } else {
    unsetenv(name);
  }
#endif
}
}  // namespace

// Lightweight platform stubs for testing DesktopAutomation::Execute in isolation.
nlohmann::json DesktopCapabilities() { return {{"available", true}}; }
DesktopSnapshot DesktopWindows() { return {}; }
DesktopSnapshot DesktopTree(int, int, int) { return {}; }
nlohmann::json DesktopLaunch(const std::string& application) {
  ++g_launch_calls;
  g_last_launch_app = application;
  return {{"launched", application}};
}
nlohmann::json DesktopOpenUrl(const std::string& url) { return {{"opened", url}}; }

// Lightweight TrustedDevices stubs for testing DeviceLogin::Exchange in isolation.
TrustedDevices::TrustedDevices(const std::filesystem::path&,
                               const std::filesystem::path&, bool)
    : public_key_("test-ed25519-public-key") {}
std::string TrustedDevices::Sign(std::string_view transcript) const {
  return "sig:" + std::to_string(transcript.size());
}

// Lightweight stubs for testing ConfigCenter persistence in isolation.
bool EnableAutostart(const std::string&) { return true; }
bool DisableAutostart(const std::string&) { return true; }
bool IsAutostartEnabled(const std::string&) { return false; }
bool ValidProxySettings(const ProxySettings& proxy) {
  return proxy.mode == ProxyMode::Off || !proxy.url.empty();
}
bool LoadProxyPassword(const ProxySettings&, const std::filesystem::path&,
                       std::string&) {
  return false;
}
bool SaveProxyPassword(ProxySettings&, const std::filesystem::path&,
                       const std::string&) {
  return true;
}
void RemoveProxyPassword(const ProxySettings&, const std::filesystem::path&) {}

namespace platform {
bool MigrateLegacyAutostart(const std::string&) { return false; }
#if defined(__linux__) && !defined(__OHOS__)
LinuxRuntimeDaemon& LinuxRuntimeDaemon::Instance() {
  static LinuxRuntimeDaemon instance;
  return instance;
}
LinuxRuntimeDaemon::~LinuxRuntimeDaemon() = default;
bool LinuxRuntimeDaemon::SetEnabled(bool, std::string&) { return true; }
#endif
}  // namespace platform

}  // namespace crossdesk

extern "C" {
MiniRtcPeerPtr* MiniRtcCreatePeerWithNetworkProxy(const MiniRtcParams*,
                                                  const char*,
                                                  MiniRtcVideoCodec,
                                                  const MiniRtcNetworkProxy*) {
  return nullptr;
}
MiniRtcPeerPtr* MiniRtcCreatePeerWithSignalingProxy(const MiniRtcParams*,
                                                    const char*,
                                                    MiniRtcVideoCodec,
                                                    const char*) {
  return nullptr;
}
int MiniRtcSetIcePathCacheDirectory(MiniRtcPeerPtr*, const char*) { return 0; }
int MiniRtcNormalizeNetworkProxy(const char*, size_t, char*, size_t) {
  return -1;
}
int MiniRtcNormalizeSignalingProxy(const char*, size_t, char*, size_t) {
  return -1;
}
int MiniRtcParseSignalServerAddress(const char*, size_t,
                                    MiniRtcSignalServerAddress*) {
  return -1;
}
}

namespace {

bool Expect(bool condition, const char* message) {
  if (condition) return true;
  std::cerr << "FAIL: " << message << '\n';
  return false;
}

bool TestFileTransferHardening() {
  bool ok = true;
  const auto root = std::filesystem::temp_directory_path() /
                    "crossdeck-file-transfer-sec-test";
  std::error_code ec;
  std::filesystem::remove_all(root, ec);
  std::filesystem::create_directories(root, ec);

  std::deque<crossdesk::FileTransferAck> acks;
  std::string completed_path;
  crossdesk::file_transfer::Session receiver(
      [&](const char*, const char* data, size_t size) {
        crossdesk::FileTransferAck ack{};
        if (crossdesk::DecodeFileTransferAck(data, size, &ack)) {
          acks.push_back(ack);
        }
        return 0;
      },
      [&](const std::string&, double progress, bool, const std::string& path) {
        if (progress == 1.0) completed_path = path;
      },
      {false, false, 16, true});
  receiver.SetDirectory(root);

  // 1. Single-frame huge-offset DoS must be rejected before creating any file on disk.
  {
    const uint64_t huge_offset = 100ULL * 1024 * 1024;
    const std::string payload = "boom";
    const auto packet = crossdesk::EncodeFileChunk(
        1001, huge_offset, huge_offset + payload.size(), payload.data(),
        static_cast<uint32_t>(payload.size()), nullptr, false, true);
    ok &= Expect(!packet.empty(), "huge-offset test packet must encode");
    ok &= Expect(!receiver.Receive(packet.data(), packet.size()),
                 "single-frame huge-offset jump must be rejected");
    ok &= Expect(!acks.empty() && acks.back().file_id == 1001 &&
                     acks.back().flags == 2,
                 "huge-offset rejection must emit reject ACK");
    ok &= Expect(std::filesystem::is_empty(root),
                 "huge-offset single frame must not create staging dir or file on disk");
  }

  // 2. Mid-transfer huge-offset jump (> 16 MiB ahead of contiguous frontier) must fail & clean up.
  {
    const std::string name = "sparse_jump.bin";
    const uint64_t total = 100ULL * 1024 * 1024;
    const std::string first_bytes = "head";
    const auto chunk0 = crossdesk::EncodeFileChunk(
        1002, 0, total, first_bytes.data(),
        static_cast<uint32_t>(first_bytes.size()), &name, true, false);
    ok &= Expect(receiver.Receive(chunk0.data(), chunk0.size()),
                 "initial chunk at offset 0 should be accepted");
    const uint64_t jump_offset = 20ULL * 1024 * 1024;
    const auto chunk_jump = crossdesk::EncodeFileChunk(
        1002, jump_offset, total, "jump", 4, nullptr, false, false);
    ok &= Expect(!receiver.Receive(chunk_jump.data(), chunk_jump.size()),
                 "mid-transfer >16 MiB offset jump must be rejected");
    ok &= Expect(!acks.empty() && acks.back().file_id == 1002 &&
                     acks.back().flags == 2,
                 "mid-transfer offset jump must emit reject ACK");
    ok &= Expect(std::filesystem::is_empty(root),
                 "mid-transfer rejection must remove partial staging file and directory");
  }

  // 3. Declared total_size above 64 GiB cap must be rejected immediately.
  {
    const std::string name = "too_big.bin";
    const uint64_t over_cap = crossdesk::file_transfer::kMaxReceiveFileSize + 1;
    const auto chunk = crossdesk::EncodeFileChunk(
        1003, 0, over_cap, "a", 1, &name, true, false);
    ok &= Expect(!receiver.Receive(chunk.data(), chunk.size()),
                 "declared file size > 64 GiB must be rejected");
    ok &= Expect(std::filesystem::is_empty(root),
                 "oversized file declaration must not touch disk");
  }

  // 4. Reordered chunks within the 16 MiB window must still assemble cleanly.
  {
    const std::string name = "reordered.bin";
    const std::string part0(crossdesk::kFileChunkSize, 'A');
    const std::string part1(crossdesk::kFileChunkSize, 'B');
    const std::string part2 = "tail-bytes";
    const uint64_t total = part0.size() + part1.size() + part2.size();
    const auto c0 = crossdesk::EncodeFileChunk(
        1004, 0, total, part0.data(), static_cast<uint32_t>(part0.size()),
        &name, true, false);
    const auto c1 = crossdesk::EncodeFileChunk(
        1004, part0.size(), total, part1.data(),
        static_cast<uint32_t>(part1.size()), nullptr, false, false);
    const auto c2 = crossdesk::EncodeFileChunk(
        1004, part0.size() + part1.size(), total, part2.data(),
        static_cast<uint32_t>(part2.size()), nullptr, false, true);
    ok &= Expect(receiver.Receive(c2.data(), c2.size()),
                 "reordered final chunk within 16 MiB window should be accepted");
    ok &= Expect(receiver.Receive(c0.data(), c0.size()),
                 "first chunk should be accepted");
    ok &= Expect(receiver.Receive(c1.data(), c1.size()),
                 "middle chunk should complete transfer");
    ok &= Expect(!completed_path.empty() &&
                     std::filesystem::exists(completed_path),
                 "reordered valid transfer must publish completed file");
    std::ifstream in(completed_path, std::ios::binary);
    const std::string assembled((std::istreambuf_iterator<char>(in)), {});
    ok &= Expect(assembled == part0 + part1 + part2,
                 "reordered file contents must match byte-for-byte");
  }

  // 5. max_incoming = 16 concurrency cap rejects the 17th concurrent transfer.
  {
    for (uint32_t id = 2001; id <= 2016; ++id) {
      const std::string name = "slot_" + std::to_string(id) + ".bin";
      const auto chunk =
          crossdesk::EncodeFileChunk(id, 0, 1024, "ab", 2, &name, true, false);
      ok &= Expect(receiver.Receive(chunk.data(), chunk.size()),
                   "concurrent transfer within 16-file cap should succeed");
    }
    const std::string overflow_name = "slot_17.bin";
    const auto overflow = crossdesk::EncodeFileChunk(
        2017, 0, 1024, "ab", 2, &overflow_name, true, false);
    ok &= Expect(!receiver.Receive(overflow.data(), overflow.size()),
                 "17th concurrent incoming transfer must be rejected");
    ok &= Expect(!acks.empty() && acks.back().file_id == 2017 &&
                     acks.back().flags == crossdesk::kFileIncomingLimitAck,
                 "17th concurrent incoming transfer must emit incoming-limit reject ACK");
  }

  receiver.Cancel();
  std::filesystem::remove_all(root, ec);
  return ok;
}

bool TestDesktopLaunchGate() {
  bool ok = true;
  crossdesk::DesktopAutomation automation;
  crossdesk::SetEnvVar("CROSSDECK_ALLOW_REMOTE_LAUNCH", nullptr);
  crossdesk::g_launch_calls = 0;

  bool caught_disabled = false;
  try {
    automation.Execute("peer-1",
                       {{"operation", "launch"}, {"application", "calc"}});
  } catch (const std::exception& error) {
    caught_disabled = std::string(error.what()) == "LAUNCH_DISABLED";
  }
  ok &= Expect(caught_disabled && crossdesk::g_launch_calls == 0,
               "desktop.launch must be disabled by default with LAUNCH_DISABLED");

  crossdesk::SetEnvVar("CROSSDECK_ALLOW_REMOTE_LAUNCH", "0");
  caught_disabled = false;
  try {
    automation.Execute("peer-1",
                       {{"operation", "launch"}, {"application", "calc"}});
  } catch (const std::exception& error) {
    caught_disabled = std::string(error.what()) == "LAUNCH_DISABLED";
  }
  ok &= Expect(caught_disabled && crossdesk::g_launch_calls == 0,
               "desktop.launch must stay disabled when env is 0");

  crossdesk::SetEnvVar("CROSSDECK_ALLOW_REMOTE_LAUNCH", "1");
  const auto result = automation.Execute(
      "peer-1", {{"operation", "launch"}, {"application", "calc"}});
  ok &= Expect(crossdesk::g_launch_calls == 1 &&
                   crossdesk::g_last_launch_app == "calc" &&
                   result.value("launched", "") == "calc",
               "desktop.launch should work when CROSSDECK_ALLOW_REMOTE_LAUNCH=1");
  crossdesk::SetEnvVar("CROSSDECK_ALLOW_REMOTE_LAUNCH", nullptr);
  return ok;
}

bool TestDeviceLoginPasswordChallengeHardening() {
  bool ok = true;
  crossdesk::TrustedDevices identity({}, {}, false);
  const std::string valid_nonce(64, 'a');
  char response[4096]{};

  // 1. Standard Ed25519 challenge (password_required: false) succeeds without password.
  {
    crossdesk::SetEnvVar("CROSSDECK_ALLOW_LEGACY_PASSWORD_LOGIN", nullptr);
    crossdesk::DeviceLogin login;
    const int prep = login.Exchange(
        MiniRtcSignalExchangeStagePrepareLogin,
        {{"type", "login"}, {"user_id", "123456789@654321"}}, &identity,
        response, sizeof(response));
    ok &= Expect(prep > 0, "PrepareLogin should produce initial login frame");
    const auto prep_json =
        nlohmann::json::parse(response, response + prep, nullptr, false);
    ok &= Expect(prep_json.is_object() &&
                     prep_json.value("user_id", "") == "123456789",
                 "PrepareLogin must strip plaintext password from initial login");

    const int chal = login.Exchange(
        MiniRtcSignalExchangeStageIncomingMessage,
        {{"type", "login_challenge"},
         {"device_key_version", 1},
         {"user_id", "123456789"},
         {"nonce", valid_nonce},
         {"password_required", false}},
        &identity, response, sizeof(response));
    ok &= Expect(chal > 0 && !login.UsedPassword(),
                 "Ed25519 challenge without password_required must succeed");
    const auto reply_json =
        nlohmann::json::parse(response, response + chal, nullptr, false);
    ok &= Expect(reply_json.is_object() &&
                     reply_json.value("user_id", "") == "123456789" &&
                     reply_json["device_key"].contains("signature"),
                 "Ed25519 challenge reply must not include plaintext password");
  }

  // 2. Unsolicited password_required: true must be refused by default.
  {
    crossdesk::SetEnvVar("CROSSDECK_ALLOW_LEGACY_PASSWORD_LOGIN", nullptr);
    crossdesk::DeviceLogin login;
    ok &= Expect(login.Exchange(
                     MiniRtcSignalExchangeStagePrepareLogin,
                     {{"type", "login"}, {"user_id", "123456789@654321"}},
                     &identity, response, sizeof(response)) > 0,
                 "PrepareLogin should succeed before password challenge");
    const int chal = login.Exchange(
        MiniRtcSignalExchangeStageIncomingMessage,
        {{"type", "login_challenge"},
         {"device_key_version", 1},
         {"user_id", "123456789"},
         {"nonce", valid_nonce},
         {"password_required", true}},
        &identity, response, sizeof(response));
    ok &= Expect(chal == -1 && !login.UsedPassword() && !login.Pending(),
                 "unsolicited password_required: true must be refused by default");
  }

  // 3. Explicit legacy opt-in allows password_required: true migration.
  {
    crossdesk::SetEnvVar("CROSSDECK_ALLOW_LEGACY_PASSWORD_LOGIN", "1");
    crossdesk::DeviceLogin login;
    ok &= Expect(login.Exchange(
                     MiniRtcSignalExchangeStagePrepareLogin,
                     {{"type", "login"}, {"user_id", "123456789@654321"}},
                     &identity, response, sizeof(response)) > 0,
                 "PrepareLogin should succeed for legacy opt-in");
    const int chal = login.Exchange(
        MiniRtcSignalExchangeStageIncomingMessage,
        {{"type", "login_challenge"},
         {"device_key_version", 1},
         {"user_id", "123456789"},
         {"nonce", valid_nonce},
         {"password_required", true}},
        &identity, response, sizeof(response));
    ok &= Expect(chal > 0 && login.UsedPassword(),
                 "legacy opt-in should allow password_required: true");
    const auto reply_json =
        nlohmann::json::parse(response, response + chal, nullptr, false);
    ok &= Expect(reply_json.is_object() &&
                     reply_json.value("user_id", "") == "123456789@654321",
                 "legacy opt-in should include id@password");
    crossdesk::SetEnvVar("CROSSDECK_ALLOW_LEGACY_PASSWORD_LOGIN", nullptr);
  }
  return ok;
}

bool TestPreAuthLargeNestedJson() {
  bool ok = true;
  // Simulate a 512 KiB pre-auth HostInfo-looking payload with extreme nesting depth.
  std::string payload = R"({"type":3,"host_info":)";
  payload.append(250000, '[');
  payload.append(250000, ']');
  payload += '}';
  ok &= Expect(payload.size() <= 512 * 1024, "test payload within 512 KiB budget");
  ok &= Expect(crossdesk::ParseBoundedJson(payload, 512 * 1024).is_null(),
               "512 KiB deeply nested JSON must be rejected before recursive parse");
  return ok;
}

bool TestPortForwardSshLauncherHardening() {
  using namespace crossdesk::port_forward_ui;
  bool ok = true;

  // 1. Valid copy texts (SSH without user, SSH with user, plain TCP address).
  ok &= Expect(BuildPortForwardCopyText(2222, true, "") ==
                   std::optional<std::string>("ssh -p 2222 127.0.0.1"),
               "SSH copy text without user should format cleanly");
  ok &= Expect(BuildPortForwardCopyText(2222, true, "alice.dev_01") ==
                   std::optional<std::string>("ssh -p 2222 alice.dev_01@127.0.0.1"),
               "SSH copy text with valid user should format cleanly");
  ok &= Expect(BuildPortForwardCopyText(8080, false, "") ==
                   std::optional<std::string>("127.0.0.1:8080"),
               "Non-SSH copy text should format loopback host:port");

  // 2. Reject out-of-range ports.
  ok &= Expect(!BuildPortForwardCopyText(0, true, "root").has_value(),
               "port 0 must be rejected");
  ok &= Expect(!BuildPortForwardCopyText(-1, true, "root").has_value(),
               "negative port must be rejected");
  ok &= Expect(!BuildPortForwardCopyText(65536, true, "root").has_value(),
               "port > 65535 must be rejected");
  ok &= Expect(!BuildWindowsWtCommandLine(0, "root").has_value(),
               "Windows wt launcher must reject port 0");
  ok &= Expect(!BuildMacOsascriptArgv(65536, "root").has_value(),
               "macOS osascript launcher must reject port > 65535");
  ok &= Expect(!BuildLinuxTerminalArgv("xterm", 0, "root").has_value(),
               "Linux terminal launcher must reject port 0");

  // 3. Reject SSH option injection and shell metacharacter injection payloads.
  const std::vector<std::string> malicious_users = {
      "-oProxyCommand=id",
      "-Jjump",
      "--help",
      "root;id",
      "root$(whoami)",
      "root`id`",
      "root\" && calc",
      "root' || true",
      "root\nid",
      "root\rid",
      "root|cat",
      "root&echo",
      "root user",
      "root\\admin",
      "root@evil.com",
      std::string(65, 'a'),
  };
  for (const auto& bad : malicious_users) {
    ok &= Expect(!BuildPortForwardCopyText(2222, true, bad).has_value(),
                 "malicious ssh_user must be rejected for copy command");
    ok &= Expect(!BuildWindowsWtCommandLine(2222, bad).has_value(),
                 "malicious ssh_user must be rejected for Windows wt launcher");
    ok &= Expect(!BuildWindowsSshCommandLine(2222, bad).has_value(),
                 "malicious ssh_user must be rejected for Windows ssh launcher");
    ok &= Expect(!BuildMacOsascriptArgv(2222, bad).has_value(),
                 "malicious ssh_user must be rejected for macOS launcher");
    ok &= Expect(!BuildLinuxTerminalArgv("gnome-terminal", 2222, bad).has_value(),
                 "malicious ssh_user must be rejected for Linux launcher");
  }

  // 4. Secondary target whitelist must enforce loopback-only targets & charset.
  ok &= Expect(IsValidSshTerminalTarget("127.0.0.1"),
               "plain loopback target should be valid");
  ok &= Expect(IsValidSshTerminalTarget("ubuntu_1@127.0.0.1"),
               "valid user@127.0.0.1 target should be valid");
  ok &= Expect(!IsValidSshTerminalTarget("root@192.168.1.10"),
               "non-loopback SSH target must be rejected");
  ok &= Expect(!IsValidSshTerminalTarget("root@evil.com"),
               "external hostname SSH target must be rejected");
  ok &= Expect(!IsValidSshTerminalTarget("-oProxyCommand=x@127.0.0.1"),
               "leading dash SSH target must be rejected");
  ok &= Expect(!IsValidSshTerminalTarget("root@127.0.0.1;id"),
               "shell metacharacter in SSH target must be rejected");
  ok &= Expect(!IsValidSshTerminalTarget("127.0.0.1\""),
               "quote in SSH target must be rejected");

  // 5. Verify zero-shell-concatenation argv/command builders on all 3 platforms.
  const auto wt_cmd = BuildWindowsWtCommandLine(2222, "dev");
  ok &= Expect(wt_cmd == std::optional<std::string>(
                             "wt.exe new-tab -- ssh -p 2222 dev@127.0.0.1") &&
                   wt_cmd->find("cmd") == std::string::npos,
               "Windows wt command must use direct argv without cmd /c");
  const auto ssh_cmd = BuildWindowsSshCommandLine(2222, "");
  ok &= Expect(ssh_cmd == std::optional<std::string>("ssh.exe -p 2222 127.0.0.1"),
               "Windows ssh fallback command must launch ssh.exe directly");

  const auto mac_argv = BuildMacOsascriptArgv(2222, "dev");
  ok &= Expect(mac_argv.has_value() && !mac_argv->empty() &&
                   (*mac_argv)[0] == "/usr/bin/osascript" &&
                   mac_argv->size() >= 3 &&
                   (*mac_argv)[mac_argv->size() - 2] == "2222" &&
                   (*mac_argv)[mac_argv->size() - 1] == "dev@127.0.0.1",
               "macOS launcher must pass port and target via osascript argv array");

  for (std::string_view term : kLinuxTerminalCandidates) {
    const auto argv = BuildLinuxTerminalArgv(term, 2222, "dev");
    ok &= Expect(argv.has_value() && !argv->empty() && (*argv)[0] == term &&
                     argv->size() >= 5 && (*argv)[argv->size() - 4] == "ssh" &&
                     (*argv)[argv->size() - 3] == "-p" &&
                     (*argv)[argv->size() - 2] == "2222" &&
                     (*argv)[argv->size() - 1] == "dev@127.0.0.1",
                 "Linux terminal argv must exec ssh directly without sh -c");
  }
  ok &= Expect(!BuildLinuxTerminalArgv("sh", 2222, "dev").has_value(),
               "unknown/shell binary must not be accepted as Linux terminal");
  return ok;
}

bool TestPortForwardPolicyAndAuditSanitization() {
  using crossdesk::PortForwardRuntime;
  using namespace crossdesk::port_forward;
  bool ok = true;

  // 1. Port-forward mode clamping to 0..2.
  ok &= Expect(PortForwardRuntime::ModeFromInt(-10) == PortForwardMode::Disabled,
               "negative port_forward_mode must clamp to Disabled(0)");
  ok &= Expect(PortForwardRuntime::ModeFromInt(0) == PortForwardMode::Disabled,
               "mode 0 must map to Disabled");
  ok &= Expect(PortForwardRuntime::ModeFromInt(1) == PortForwardMode::LoopbackOnly,
               "mode 1 must map to LoopbackOnly");
  ok &= Expect(PortForwardRuntime::ModeFromInt(2) == PortForwardMode::Lan,
               "mode 2 must map to Lan");
  ok &= Expect(PortForwardRuntime::ModeFromInt(99) == PortForwardMode::Lan,
               "mode > 2 must clamp to Lan(2)");

  // 2. Host policy + reserved loopback ports guard.
  const std::vector<uint16_t> reserved = {2222, 52888};
  ok &= Expect(ValidateTargetRequest(PortForwardMode::LoopbackOnly, "127.0.0.1",
                                     52888, reserved)
                       .error == ErrorCode::TargetForbidden,
               "reserved LAN port on 127.0.0.1 must be blocked");
  ok &= Expect(ValidateTargetRequest(PortForwardMode::LoopbackOnly, "[::1]",
                                     52888, reserved)
                       .error == ErrorCode::TargetForbidden,
               "reserved LAN port on ::1 must be blocked");
  ok &= Expect(ValidateTargetRequest(PortForwardMode::LoopbackOnly, "localhost",
                                     2222, reserved)
                       .error == ErrorCode::TargetForbidden,
               "reserved active client port on localhost must be blocked");
  ok &= Expect(ValidateTargetRequest(PortForwardMode::LoopbackOnly, "127.0.0.1",
                                     22, reserved)
                       .error == ErrorCode::Ok,
               "non-reserved loopback SSH port must be allowed in LoopbackOnly");
  ok &= Expect(ValidateTargetRequest(PortForwardMode::Disabled, "127.0.0.1", 22,
                                     reserved)
                       .error == ErrorCode::PolicyDenied,
               "Disabled policy must deny all targets");
  ok &= Expect(ValidateTargetRequest(PortForwardMode::LoopbackOnly,
                                     "192.168.1.5", 22, reserved)
                       .error == ErrorCode::TargetForbidden,
               "LoopbackOnly must deny LAN targets");
  ok &= Expect(ValidateResolvedIp(PortForwardMode::Lan, "::ffff:127.0.0.1",
                                  52888, reserved) == ErrorCode::TargetForbidden,
               "IPv4-mapped loopback to reserved port must be blocked even in Lan mode");

  // 3. Audit log field sanitization strips passwords and control characters.
  ok &= Expect(PortForwardRuntime::SanitizeLogField("123456789@s3cr3t") ==
                   "123456789",
               "audit sanitizer must strip @password suffix");
  ok &= Expect(PortForwardRuntime::SanitizeLogField("lan/abc\r\ninjected\t!") ==
                   "lan/abc__injected_!",
               "audit sanitizer must neutralize CR/LF/TAB control characters");
  ok &= Expect(PortForwardRuntime::SanitizeLogField(std::string(200, 'x'), 64)
                       .size() == 64,
               "audit sanitizer must enforce maximum field length");
  return ok;
}

bool TestConfigCenterUpdateMirrorAndHudStyle() {
  using crossdesk::ConfigCenter;
  using crossdesk::updater::UpdateMirror;
  bool ok = true;

  const auto root = std::filesystem::temp_directory_path() /
                    "crossdeck-config-center-sec-test";
  std::error_code ec;
  std::filesystem::remove_all(root, ec);
  std::filesystem::create_directories(root, ec);
  const auto ini_path = root / "config.ini";

  // 1. Fresh config defaults: update_mirror=Auto, game_mode_hud_style=0 (Off),
  //    keep_awake=ac, enable_daemon=true, port_forward_mode=0, wayland_notice_suppressed=false.
  {
    ConfigCenter cfg(ini_path, ConfigCenter::LoadMode::RepairFile);
    ok &= Expect(cfg.GetUpdateMirror() == UpdateMirror::Auto,
                 "default update_mirror must be Auto");
    ok &= Expect(cfg.GetGameModeHudStyle() ==
                     ConfigCenter::kGameModeHudStyleOff,
                 "default game_mode_hud_style must be Off (0)");
    ok &= Expect(cfg.GetKeepAwakeMode() == crossdesk::KeepAwakeMode::ac,
                 "default keep_awake must be ac");
    ok &= Expect(cfg.IsEnableDaemon(),
                 "default enable_daemon must be true");
    ok &= Expect(cfg.GetPortForwardMode() == ConfigCenter::kPortForwardModeDisabled,
                 "default port_forward_mode must be Disabled (0)");
    ok &= Expect(!cfg.IsWaylandNoticeSuppressed(),
                 "default wayland_notice_suppressed must be false");
  }

  // 1b. Legacy INI with game_mode_hud_style=1 (without v2 migration flag)
  //     migrates once to Off (0); subsequent explicit user choices persist.
  {
    {
      std::ofstream out(ini_path, std::ios::binary | std::ios::trunc);
      out << "[Settings]\ngame_mode_hud_style = 1\n";
    }
    {
      ConfigCenter migrated(ini_path, ConfigCenter::LoadMode::RepairFile);
      ok &= Expect(migrated.GetGameModeHudStyle() ==
                       ConfigCenter::kGameModeHudStyleOff,
                   "legacy unmigrated game_mode_hud_style=1 must migrate once to Off (0)");
      ok &= Expect(migrated.SetGameModeHudStyle(
                       ConfigCenter::kGameModeHudStyleTranslucent) == 0 &&
                       migrated.GetGameModeHudStyle() ==
                           ConfigCenter::kGameModeHudStyleTranslucent,
                   "explicit game_mode_hud_style=1 after migration must succeed");
    }
    {
      ConfigCenter reloaded(ini_path, ConfigCenter::LoadMode::ReadOnly);
      ok &= Expect(reloaded.GetGameModeHudStyle() ==
                       ConfigCenter::kGameModeHudStyleTranslucent,
                   "post-migration explicit game_mode_hud_style=1 must be preserved");
    }
    // KeepAwakeMode invalid fallback to ac, plus wayland_notice_suppressed roundtrip.
    {
      std::ofstream out(ini_path, std::ios::binary | std::ios::trunc);
      out << "[Settings]\nkeep_awake = bogus_mode\n";
    }
    {
      ConfigCenter cfg(ini_path, ConfigCenter::LoadMode::RepairFile);
      ok &= Expect(cfg.GetKeepAwakeMode() == crossdesk::KeepAwakeMode::ac,
                   "invalid keep_awake must fall back to ac");
      ok &= Expect(cfg.SetKeepAwakeMode(crossdesk::KeepAwakeMode::off) == 0 &&
                       cfg.SetWaylandNoticeSuppressed(true) == 0,
                   "setting keep_awake=off and wayland_notice_suppressed=true must succeed");
    }
    {
      ConfigCenter reloaded(ini_path, ConfigCenter::LoadMode::ReadOnly);
      ok &= Expect(reloaded.GetKeepAwakeMode() == crossdesk::KeepAwakeMode::off &&
                       reloaded.IsWaylandNoticeSuppressed(),
                   "persisted keep_awake=off and wayland_notice_suppressed=true must reload");
    }
    std::filesystem::remove(ini_path, ec);
  }

  // 2. All 7 built-in UpdateMirror values persist and reload cleanly.
  const std::vector<UpdateMirror> builtin_mirrors = {
      UpdateMirror::Auto,         UpdateMirror::Direct,
      UpdateMirror::GhProxyCom,   UpdateMirror::GhProxyOrg,
      UpdateMirror::HkGhProxyOrg, UpdateMirror::GhProxyIcu,
      UpdateMirror::WgetLa,
  };
  for (const auto mirror : builtin_mirrors) {
    {
      ConfigCenter cfg(ini_path, ConfigCenter::LoadMode::RepairFile);
      ok &= Expect(cfg.SetUpdateMirror(mirror) == 0,
                   "SetUpdateMirror must succeed for built-in mirror");
      ok &= Expect(cfg.GetUpdateMirror() == mirror,
                   "GetUpdateMirror must immediately reflect built-in mirror");
    }
    {
      ConfigCenter reloaded(ini_path, ConfigCenter::LoadMode::ReadOnly);
      ok &= Expect(reloaded.GetUpdateMirror() == mirror,
                   "reloaded update_mirror must match persisted built-in value");
    }
  }

  // 3. Out-of-range UpdateMirror enum safely falls back to Auto.
  {
    ConfigCenter cfg(ini_path, ConfigCenter::LoadMode::RepairFile);
    ok &= Expect(cfg.SetUpdateMirror(UpdateMirror::Direct) == 0,
                 "precondition SetUpdateMirror(Direct) should succeed");
    ok &= Expect(cfg.SetUpdateMirror(static_cast<UpdateMirror>(99)) == 0,
                 "out-of-range UpdateMirror must safely fall back");
    ok &= Expect(cfg.GetUpdateMirror() == UpdateMirror::Auto,
                 "out-of-range UpdateMirror must resolve to Auto");
    ok &= Expect(cfg.SetUpdateMirror(static_cast<UpdateMirror>(-3)) == 0 &&
                     cfg.GetUpdateMirror() == UpdateMirror::Auto,
                 "negative UpdateMirror must resolve to Auto");
  }

  // 4. Custom/illegal URLs written to config.ini are rejected and fall back to Auto.
  const std::vector<std::string> illegal_mirrors = {
      "https://evil.example.com/",
      "https://gh-proxy.com/custom",
      "http://gh-proxy.com",
      "custom_source",
      "gh-proxy.com@evil.test",
      "",
  };
  for (const auto& bad_value : illegal_mirrors) {
    {
      std::ofstream out(ini_path, std::ios::binary | std::ios::trunc);
      out << "[Settings]\nupdate_mirror = " << bad_value << "\n";
    }
    {
      ConfigCenter ro(ini_path, ConfigCenter::LoadMode::ReadOnly);
      ok &= Expect(ro.GetUpdateMirror() == UpdateMirror::Auto,
                   "ReadOnly load must reject illegal/custom update_mirror URL");
    }
    {
      ConfigCenter repaired(ini_path, ConfigCenter::LoadMode::RepairFile);
      ok &= Expect(repaired.GetUpdateMirror() == UpdateMirror::Auto,
                   "RepairFile load must fall back to Auto on illegal mirror");
    }
    {
      std::ifstream in(ini_path, std::ios::binary);
      const std::string content((std::istreambuf_iterator<char>(in)), {});
      ok &= Expect(content.find("update_mirror = auto") != std::string::npos,
                   "RepairFile load must rewrite illegal update_mirror to auto");
    }
  }

  // 5. game_mode_hud_style valid roundtrip (0/1/2) & out-of-range fallback to 0 (Off).
  for (int style : {0, 1, 2}) {
    {
      ConfigCenter cfg(ini_path, ConfigCenter::LoadMode::RepairFile);
      ok &= Expect(cfg.SetGameModeHudStyle(style) == 0 &&
                       cfg.GetGameModeHudStyle() == style,
                   "valid game_mode_hud_style must persist");
    }
    {
      ConfigCenter reloaded(ini_path, ConfigCenter::LoadMode::ReadOnly);
      ok &= Expect(reloaded.GetGameModeHudStyle() == style,
                   "reloaded game_mode_hud_style must match");
    }
  }
  {
    ConfigCenter cfg(ini_path, ConfigCenter::LoadMode::RepairFile);
    ok &= Expect(cfg.SetGameModeHudStyle(1) == 0 &&
                     cfg.GetGameModeHudStyle() == 1,
                 "setting style 1 before fallback test should succeed");
    ok &= Expect(cfg.SetGameModeHudStyle(-1) == 0 &&
                     cfg.GetGameModeHudStyle() ==
                         ConfigCenter::kGameModeHudStyleOff,
                 "negative game_mode_hud_style must fall back to Off (0)");
    ok &= Expect(cfg.SetGameModeHudStyle(2) == 0 &&
                     cfg.SetGameModeHudStyle(99) == 0 &&
                     cfg.GetGameModeHudStyle() ==
                         ConfigCenter::kGameModeHudStyleOff,
                 "out-of-range high game_mode_hud_style must fall back to Off (0)");
  }
  for (const char* bad_hud : {"-2", "3", "999", "invalid", "1abc", ""}) {
    {
      std::ofstream out(ini_path, std::ios::binary | std::ios::trunc);
      out << "[Settings]\ngame_mode_hud_style = " << bad_hud << "\n";
    }
    ConfigCenter repaired(ini_path, ConfigCenter::LoadMode::RepairFile);
    ok &= Expect(repaired.GetGameModeHudStyle() ==
                     ConfigCenter::kGameModeHudStyleOff,
                 "corrupt/out-of-range game_mode_hud_style in ini must fall back to Off (0)");
  }

  std::filesystem::remove_all(root, ec);
  return ok;
}

bool TestGalleryWindowStateResizableMainWindow() {
  using crossdesk::gallery::WindowState;
  bool ok = true;

  WindowState state;
  const slint::PhysicalPosition pos({120, 80});

  // 1. Default main window size stays 640x472 when no custom size was observed.
  const auto def1x = state.RestoreSize(false, 1.0f, 472.0f, 640.0f);
  ok &= Expect(def1x.width == 640 && def1x.height == 472,
               "default main window RestoreSize at 1x must be 640x472");
  const auto def2x = state.RestoreSize(false, 2.0f, 472.0f, 640.0f);
  ok &= Expect(def2x.width == 1280 && def2x.height == 944,
               "default main window RestoreSize at 2x must be 1280x944");

  // 2. Enlarging main window is remembered and NEVER snapped back by RecoverSizeMismatch.
  const slint::PhysicalSize enlarged({960, 700});
  state.Observe(false, pos, enlarged, 1.0f, false, false, 472.0f, 640.0f);
  ok &= Expect(state.connection_size.has_value() &&
                   std::abs(state.connection_size->width - 960.0f) < 0.5f &&
                   std::abs(state.connection_size->height - 700.0f) < 0.5f &&
                   !state.connection_maximized,
               "Observe(false) must remember enlarged main window size");
  ok &= Expect(!state.RecoverSizeMismatch(false, pos, enlarged, 1.0f, true,
                                          false, false, false, 472.0f, 640.0f),
               "RecoverSizeMismatch(false) must not snap enlarged window back to 640x472");
  const auto restored = state.RestoreSize(false, 1.0f, 472.0f, 640.0f);
  ok &= Expect(restored.width == 960 && restored.height == 700,
               "RestoreSize(false) must return remembered connection_size");

  // 3. Maximized main window records connection_maximized without clobbering normal size.
  state.Observe(false, pos, slint::PhysicalSize({1920, 1040}), 1.0f, false,
                true, 472.0f, 640.0f);
  ok &= Expect(state.connection_maximized && state.connection_size.has_value() &&
                   std::abs(state.connection_size->width - 960.0f) < 0.5f &&
                   std::abs(state.connection_size->height - 700.0f) < 0.5f,
               "maximized main window must preserve normal connection_size");

  // 4. Undersized main window (< 640x472) triggers recovery without overwriting connection_size.
  const slint::PhysicalSize undersized({500, 400});
  ok &= Expect(state.RecoverSizeMismatch(false, pos, undersized, 1.0f, true,
                                         false, false, false, 472.0f, 640.0f),
               "RecoverSizeMismatch(false) must recover when smaller than minimum");
  ok &= Expect(state.Restoring() && !state.connection_maximized &&
                   state.RestoreSize(false, 1.0f, 472.0f, 640.0f).width == 960,
               "undersized recovery must begin restore to last valid size");

  // 5. X11 8-direction resize bounds validation (0..7 valid, outside invalid).
  for (int dir = 0; dir <= 7; ++dir) {
    ok &= Expect(crossdesk::IsValidX11ResizeDirection(dir),
                 "X11 resize direction 0..7 must be valid");
  }
  ok &= Expect(!crossdesk::IsValidX11ResizeDirection(-1) &&
                   !crossdesk::IsValidX11ResizeDirection(8) &&
                   !crossdesk::IsValidX11ResizeDirection(99),
               "X11 resize directions outside 0..7 must be rejected");
  return ok;
}

bool TestRemoteAppRuntimeSecurityPolicy() {
  using namespace crossdesk;
  bool ok = true;

  RemoteAppAccessContext base{};
  base.host_supported = true;
  base.authorized_controller = true;

  const auto list_req = MakeListWindowsRequest(1, 0);
  const auto select_req = MakeSelectWindowRequest(101, 2, 0);
  const auto close_req = MakeCloseWindowRequest(101, 3, 0);
  const auto maximize_req = MakeMaximizeWindowRequest(101, 10, 0);
  const auto restore_req = MakeRestoreWindowRequest(101, 11, 0);
  const auto local_move_event = MakeBeginLocalMoveEvent(101, 12, 0);
  const auto exit_req = MakeExitRemoteAppRequest(4, 0);

  // 1. Authorized interactive user-session controller is allowed.
  ok &= Expect(EvaluateRemoteAppPolicy(base, list_req).allowed &&
                   EvaluateRemoteAppPolicy(base, select_req).allowed &&
                   EvaluateRemoteAppPolicy(base, close_req).allowed &&
                   EvaluateRemoteAppPolicy(base, maximize_req).allowed &&
                   EvaluateRemoteAppPolicy(base, restore_req).allowed &&
                   EvaluateRemoteAppPolicy(base, exit_req).allowed,
               "authorized interactive controller must be allowed RemoteApp actions");

  // 1b. Host-only BeginLocalMove event must be rejected if received from a controller,
  // and MaximizeWindow requires a non-zero window_id and active unlocked session.
  {
    const auto d_move = EvaluateRemoteAppPolicy(base, local_move_event);
    ok &= Expect(!d_move.allowed && d_move.reason == "invalid_action",
                 "controller-originated BeginLocalMove must be rejected");
    auto zero_max = MakeMaximizeWindowRequest(0, 13, 0);
    const auto d_zero = EvaluateRemoteAppPolicy(base, zero_max);
    ok &= Expect(!d_zero.allowed && d_zero.reason == "invalid_window_id",
                 "MaximizeWindow with window_id == 0 must be rejected");
    auto locked = base;
    locked.screen_locked = true;
    ok &= Expect(!EvaluateRemoteAppPolicy(locked, maximize_req).allowed,
                 "screen lock must deny MaximizeWindow");
  }

  // 2. Unauthorized controller is rejected silently (no error oracle).
  {
    auto ctx = base;
    ctx.authorized_controller = false;
    const auto d = EvaluateRemoteAppPolicy(ctx, select_req);
    ok &= Expect(!d.allowed && !d.should_reply_error &&
                     d.reason == "unauthorized_controller",
                 "unauthorized controller must be silently rejected");
  }

  // 3. View-only controller is rejected for all RemoteApp actions.
  {
    auto ctx = base;
    ctx.view_only = true;
    const auto d1 = EvaluateRemoteAppPolicy(ctx, list_req);
    const auto d2 = EvaluateRemoteAppPolicy(ctx, select_req);
    const auto d3 = EvaluateRemoteAppPolicy(ctx, exit_req);
    ok &= Expect(!d1.allowed && d1.reason == "view_only_forbidden" &&
                     !d2.allowed && d2.reason == "view_only_forbidden" &&
                     !d3.allowed && d3.reason == "view_only_forbidden",
                 "view-only controller must be refused RemoteApp access");
  }

  // 4. LocalSystem and unattended service contexts are strictly forbidden.
  {
    auto ctx = base;
    ctx.is_local_system = true;
    const auto d = EvaluateRemoteAppPolicy(ctx, select_req);
    ok &= Expect(!d.allowed && d.reason == "local_system_forbidden",
                 "LocalSystem context must strictly deny RemoteApp");
  }
  {
    auto ctx = base;
    ctx.unattended_host = true;
    const auto d = EvaluateRemoteAppPolicy(ctx, list_req);
    ok &= Expect(!d.allowed && d.reason == "unattended_host_forbidden",
                 "unattended host service must strictly deny RemoteApp");
  }

  // 5. Unsupported host (e.g. Wayland), host mirror, and no-screen-only denied.
  {
    auto ctx = base;
    ctx.host_supported = false;
    ok &= Expect(!EvaluateRemoteAppPolicy(ctx, list_req).allowed,
                 "unsupported host must deny RemoteApp");
  }
  {
    auto ctx = base;
    ctx.uses_host_mirror = true;
    ok &= Expect(!EvaluateRemoteAppPolicy(ctx, select_req).allowed,
                 "host mirror must deny RemoteApp");
  }
  {
    auto ctx = base;
    ctx.no_screen_only = true;
    ok &= Expect(!EvaluateRemoteAppPolicy(ctx, select_req).allowed,
                 "no-screen-only controller must deny RemoteApp");
  }

  // 6. Screen lock and privacy remote pause deny window ops, allow ExitRemoteApp;
  // host-local privacy input blocking must not deny RemoteApp.
  {
    auto ctx = base;
    ctx.screen_locked = true;
    ok &= Expect(!EvaluateRemoteAppPolicy(ctx, list_req).allowed &&
                     !EvaluateRemoteAppPolicy(ctx, select_req).allowed &&
                     EvaluateRemoteAppPolicy(ctx, exit_req).allowed,
                 "screen lock must deny window ops while allowing ExitRemoteApp");
  }
  {
    auto ctx = base;
    ctx.privacy_remote_paused = true;
    ok &= Expect(!EvaluateRemoteAppPolicy(ctx, select_req).allowed &&
                     EvaluateRemoteAppPolicy(ctx, exit_req).allowed,
                 "privacy pause must deny window ops while allowing ExitRemoteApp");
  }
  {
    auto ctx = base;
    ctx.privacy_input_blocked = true;
    ok &= Expect(EvaluateRemoteAppPolicy(ctx, list_req).allowed &&
                     EvaluateRemoteAppPolicy(ctx, select_req).allowed,
                 "privacy local input block must still allow RemoteApp");
  }

  // 7. Illegal window IDs, invalid slot/version, and forged target IDs rejected.
  {
    auto zero_select = MakeSelectWindowRequest(0, 5, 0);
    const auto d = EvaluateRemoteAppPolicy(base, zero_select);
    ok &= Expect(!d.allowed && d.reason == "invalid_window_id",
                 "window_id == 0 must be rejected for select_window");

    auto bad_slot = MakeSelectWindowRequest(101, 6, kMaxRemoteAppSlots);
    auto neg_slot = MakeSelectWindowRequest(101, 7, -1);
    ok &= Expect(!EvaluateRemoteAppPolicy(base, bad_slot).allowed &&
                     !EvaluateRemoteAppPolicy(base, neg_slot).allowed,
                 "out-of-range RemoteApp slot must be rejected");

    auto bad_ver = select_req;
    bad_ver.version = 99;
    ok &= Expect(!EvaluateRemoteAppPolicy(base, bad_ver).allowed,
                 "unsupported protocol version must be rejected");

    RemoteAppWindowInfo valid_win{};
    valid_win.window_id = 4242;
    valid_win.title = "Editor";
    valid_win.app_name = "editor";
    valid_win.width = 800;
    valid_win.height = 600;
    const std::vector<RemoteAppWindowInfo> allowed = {valid_win};
    ok &= Expect(!ValidateRemoteAppTargetWindowId(0, allowed),
                 "target validator must reject window_id 0");
    ok &= Expect(!ValidateRemoteAppTargetWindowId(0xFFFF, allowed),
                 "target validator must reject unenumerated/forged window ID");
    ok &= Expect(ValidateRemoteAppTargetWindowId(4242, allowed),
                 "target validator must accept enumerated capturable window ID");
    ok &= Expect(ValidateRemoteAppTargetWindowId(7777, allowed, 7777),
                 "target validator must accept controller's active window ID");
  }

  // 8. PrivacySessionPolicy RemoteApp admission and disconnect cleanup.
  {
    PrivacySessionPolicy policy;
    policy.RememberRemoteAppOnly("peer-ra", true);
    policy.Connected("peer-ra", false);
    ok &= Expect(policy.IsRemoteAppOnly("peer-ra"),
                 "PrivacySessionPolicy must retain early remote_app_only flag");
    ok &= Expect(policy.AllowsRemoteApp("peer-ra", false, false, false),
                 "connected interactive peer should be allowed RemoteApp");
    ok &= Expect(policy.AllowsRemoteApp("peer-ra", false, true, false),
                 "privacy local input block must allow RemoteApp");
    ok &= Expect(!policy.AllowsRemoteApp("peer-ra", true, false, false) &&
                     !policy.AllowsRemoteApp("peer-ra", false, false, true),
                 "privacy pause or lock screen must block RemoteApp");
    policy.SetRemoteAppActive("peer-ra", true);
    ok &= Expect(policy.IsRemoteAppActive("peer-ra") &&
                     policy.HasActiveRemoteAppControllers(),
                 "SetRemoteAppActive must track active controller");
    policy.Disconnected("peer-ra");
    ok &= Expect(!policy.IsRemoteAppActive("peer-ra") &&
                     !policy.IsRemoteAppOnly("peer-ra") &&
                     !policy.HasActiveRemoteAppControllers(),
                 "Disconnected must clear RemoteApp privacy policy state");
  }

  // 9. Multi-monitor screen-point to normalized display mapping.
  {
    std::vector<DisplayInfo> displays;
    displays.emplace_back(nullptr, "Display1", true, 0, 0, 1920, 1080);
    displays.emplace_back(nullptr, "Display2", false, -1920, 0, 0, 1080);
    int disp = -1;
    float nx = 0.0f;
    float ny = 0.0f;
    ok &= Expect(MapScreenPointToDisplayNormalized(-960.0, 540.0, displays,
                                                   &disp, &nx, &ny) &&
                     disp == 1 && std::abs(nx - 0.5f) < 1e-4f &&
                     std::abs(ny - 0.5f) < 1e-4f,
                 "negative multi-monitor coordinates must map to secondary display");
    ok &= Expect(MapScreenPointToDisplayNormalized(2500.0, 540.0, displays,
                                                   &disp, &nx, &ny) &&
                     disp == 0 && std::abs(nx - 1.0f) < 1e-4f,
                 "out-of-bounds screen point must clamp to nearest display");
  }

  return ok;
}

}  // namespace

int main() {
  bool ok = true;
  ok &= TestFileTransferHardening();
  ok &= TestDesktopLaunchGate();
  ok &= TestDeviceLoginPasswordChallengeHardening();
  ok &= TestPreAuthLargeNestedJson();
  ok &= TestPortForwardSshLauncherHardening();
  ok &= TestPortForwardPolicyAndAuditSanitization();
  ok &= TestConfigCenterUpdateMirrorAndHudStyle();
  ok &= TestGalleryWindowStateResizableMainWindow();
  ok &= TestRemoteAppRuntimeSecurityPolicy();
  if (ok) {
    std::cout << "PASS: desktop security hardening tests\n";
  }
  return ok ? 0 : 1;
}
