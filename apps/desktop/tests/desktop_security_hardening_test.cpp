#include <bounded_json.h>
#include <file_transfer_core.h>
#include <port_forward_protocol.h>
#include <remote_app_protocol.h>

#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <vector>

#include "autostart/autostart.h"
#include "common/credential_cache.h"
#include "common/credential_cache_codec.h"
#include "common/desktop_automation.h"
#include "common/private_file.h"
#include "config_center/config_center.h"
#include "config_center/video_quality_preset.h"
#include "features/devices/port_forward_ssh_launcher.h"
#include "platform/autostart_backend.h"
#include "platform/window_drag.h"
#include "runtime/device_login.h"
#include "runtime/port_forward_runtime.h"
#include "runtime/privacy_control_state.h"
#include "runtime/privacy_session_policy.h"
#include "runtime/remote_app_runtime.h"
#include "runtime/trusted_devices.h"
#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <Aclapi.h>
#include <sddl.h>
#else
#include <sys/stat.h>
#include <unistd.h>
#include "platform/macos/macos_vault_core.h"
#endif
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
    // Legacy stutter_hint_suppressed key must be cleaned out on RepairFile load.
    {
      std::ofstream out(ini_path, std::ios::binary | std::ios::trunc);
      out << "[Settings]\nstutter_hint_suppressed = true\n";
    }
    {
      ConfigCenter cleaned(ini_path, ConfigCenter::LoadMode::RepairFile);
      std::ifstream in(ini_path, std::ios::binary);
      const std::string content((std::istreambuf_iterator<char>(in)), {});
      ok &= Expect(content.find("stutter_hint_suppressed") == std::string::npos,
                   "ConfigCenter::Load must remove legacy stutter_hint_suppressed key");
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

#if !defined(_WIN32)
bool TestMacOsVaultHardeningAndIssue5Recovery() {
  using namespace crossdesk::credential_store::macos_vault;
  bool ok = true;

  const auto root =
      std::filesystem::temp_directory_path() / "crossdeck-macos-vault-sec-test";
  std::error_code ec;
  std::filesystem::remove_all(root, ec);

  const uint32_t uid = static_cast<uint32_t>(getuid());
  const std::string uuid_a = "11111111-2222-3333-4444-555555555555";
  const std::string uuid_b = "99999999-8888-7777-6666-555555555555";
  const std::string conn_key = "connection/CrossDeck/Connection/422460417";

  // 1. Keyfile wrap/unwrap roundtrip, tamper rejection, wrong-machine rejection,
  //    and uid-only fallback when hardware UUID is empty.
  {
    CleansedKey master{};
    ok &= Expect(RAND_bytes(master.bytes.data(), static_cast<int>(kVaultKeySize)) == 1,
                 "RAND_bytes should generate test master key");
    std::vector<uint8_t> wrapped;
    ok &= Expect(WrapMasterKeyBlob(master, uuid_a, uid, &wrapped) &&
                     wrapped.size() == kKeyFileTotalSize,
                 "WrapMasterKeyBlob must produce fixed-size authenticated blob");

    CleansedKey unwrapped{};
    ok &= Expect(UnwrapMasterKeyBlob(wrapped, uuid_a, uid, &unwrapped) &&
                     CRYPTO_memcmp(master.bytes.data(), unwrapped.bytes.data(),
                                   kVaultKeySize) == 0,
                 "UnwrapMasterKeyBlob must recover exact master key on same machine");
    ok &= Expect(!UnwrapMasterKeyBlob(wrapped, uuid_b, uid, &unwrapped),
                 "UnwrapMasterKeyBlob must reject different machine hardware UUID");
    ok &= Expect(!UnwrapMasterKeyBlob(wrapped, uuid_a, uid + 1, &unwrapped),
                 "UnwrapMasterKeyBlob must reject different UID");

    auto tampered_aad = wrapped;
    tampered_aad[12] ^= 0x01;
    ok &= Expect(!UnwrapMasterKeyBlob(tampered_aad, uuid_a, uid, &unwrapped),
                 "UnwrapMasterKeyBlob must reject tampered header AAD");
    auto tampered_ct = wrapped;
    tampered_ct[kKeyFileHeaderSize] ^= 0x80;
    ok &= Expect(!UnwrapMasterKeyBlob(tampered_ct, uuid_a, uid, &unwrapped),
                 "UnwrapMasterKeyBlob must reject tampered ciphertext");

    std::vector<uint8_t> uid_only_wrapped;
    ok &= Expect(WrapMasterKeyBlob(master, "", uid, &uid_only_wrapped) &&
                     UnwrapMasterKeyBlob(uid_only_wrapped, "", uid, &unwrapped) &&
                     CRYPTO_memcmp(master.bytes.data(), unwrapped.bytes.data(),
                                   kVaultKeySize) == 0,
                 "uid-only fallback wrap/unwrap must succeed when hardware UUID is empty");
    ok &= Expect(!UnwrapMasterKeyBlob(uid_only_wrapped, "", uid + 1, &unwrapped),
                 "uid-only fallback must still reject different UID");
  }

  // 2. Exact Issue #5 regression: v1.7.13-39 created vault.v2.enc + Keychain
  //    master key (no vault.v2.key); after self-signed update to v1.8.0,
  //    macOS securityd rejects the old Keychain ACL with -25293 errSecAuthFailed.
  //    Verify Load fails conservatively without destroying vault.v2.enc, while
  //    foreground Save recovers cleanly using a fresh 32-byte CSPRNG key in
  //    0600 vault.v2.key without deleting the locked Keychain item, and survives
  //    all subsequent self-signed updates.
  {
    const auto dir = root / "issue5_self_signed_upgrade";
    CleansedKey old_v1713_key{};
    ok &= Expect(RAND_bytes(old_v1713_key.bytes.data(), static_cast<int>(kVaultKeySize)) == 1,
                 "RAND_bytes should generate simulated v1.7.13-39 master key");

    std::vector<uint8_t> old_blob;
    ok &= Expect(EncryptV2VaultBlob({{conn_key, "OldPwd"}}, old_v1713_key.bytes.data(), &old_blob),
                 "EncryptV2VaultBlob should create simulated v1.7.13-39 vault.v2.enc");
    ok &= Expect(WritePrivateFileAtomic(dir / "vault.v2.enc", old_blob.data(), old_blob.size()),
                 "writing simulated v1.7.13-39 vault.v2.enc should succeed");

    bool locked_kc_item_touched_or_deleted = false;
    std::string last_error;
    VaultBackendHooks blocked_hooks;
    blocked_hooks.vault_dir = dir;
    blocked_hooks.hardware_uuid = uuid_a;
    blocked_hooks.uid = uid;
    blocked_hooks.load_keychain_master_key =
        [](bool, CleansedKey*, int* out_status) {
          if (out_status) *out_status = -25293;  // errSecAuthFailed
          return KeychainReadStatus::kUnavailable;
        };
    blocked_hooks.store_keychain_master_key =
        [&](const CleansedKey&, bool allow_interactive, int* out_status) {
          // Best-effort sync must stay silent and never delete locked items.
          if (allow_interactive) locked_kc_item_touched_or_deleted = true;
          if (out_status) *out_status = -25293;  // errSecAuthFailed
          return false;
        };
    blocked_hooks.set_last_error = [&](const std::string& msg) { last_error = msg; };

    VaultEngine v180(blocked_hooks);
    std::string loaded;
    bool missing = false;
    ok &= Expect(!v180.LoadEntry(conn_key, /*allow_interactive=*/true, &loaded, &missing) &&
                     !missing && last_error.find("-25293") != std::string::npos,
                 "Load with -25293 Keychain error must fail conservatively and report OSStatus");
    ok &= Expect(FileExistsNoFollow(dir / "vault.v2.enc"),
                 "Load failure must preserve existing vault.v2.enc");

    // Foreground Save must recover instead of permanently deadlocking!
    ok &= Expect(v180.SaveEntry(conn_key, "NewPwd", /*allow_interactive=*/true),
                 "foreground Save must recover when Keychain ACL returns -25293");
    ok &= Expect(!locked_kc_item_touched_or_deleted,
                 "recovery must not run interactive Keychain prompts or delete locked entries");
    ok &= Expect(FileExistsNoFollow(dir / "vault.v2.key"),
                 "recovery must persist 0600 wrapped vault.v2.key");

    // Verify 0600 file mode on vault.v2.key and vault.v2.enc.
    struct stat key_st{};
    struct stat enc_st{};
    ok &= Expect(lstat((dir / "vault.v2.key").c_str(), &key_st) == 0 &&
                     (key_st.st_mode & 0777) == 0600 &&
                     lstat((dir / "vault.v2.enc").c_str(), &enc_st) == 0 &&
                     (enc_st.st_mode & 0777) == 0600,
                 "vault.v2.key and vault.v2.enc must enforce strict 0600 permissions");

    // Verify newly generated key is distinct from old key and non-zero.
    CleansedKey recovered_key{};
    ok &= Expect(v180.ReadKeyFile(&recovered_key) == FileVaultStatus::kOk &&
                     CRYPTO_memcmp(recovered_key.bytes.data(), old_v1713_key.bytes.data(),
                                   kVaultKeySize) != 0,
                 "recovered CSPRNG master key must be freshly generated");

    // Simulate next self-signed update (v1.8.1 -> v1.8.2): Keychain STILL returns -25293,
    // yet Load and Save both work seamlessly via vault.v2.key with zero password loss!
    VaultEngine v182(blocked_hooks);
    ok &= Expect(v182.LoadEntry(conn_key, /*allow_interactive=*/false, &loaded, &missing) &&
                     loaded == "NewPwd" && !missing,
                 "post-update Load must succeed silently via vault.v2.key even when Keychain fails");
    ok &= Expect(v182.SaveEntry("connection/second", "Sec123", /*allow_interactive=*/true) &&
                     v182.LoadEntry("connection/second", /*allow_interactive=*/true, &loaded) &&
                     loaded == "Sec123" &&
                     v182.LoadEntry(conn_key, /*allow_interactive=*/true, &loaded) &&
                     loaded == "NewPwd",
                 "subsequent saves must preserve existing entries across updates");
    ok &= Expect(v182.RemoveEntry(conn_key, /*allow_interactive=*/true) &&
                     !v182.LoadEntry(conn_key, /*allow_interactive=*/true, &loaded, &missing) &&
                     missing,
                 "RemoveEntry must delete target while keeping other entries intact");
  }

  // 3. Self-healing mirror: when upgrading from v1.7.13-39 and Keychain IS readable
  //    (e.g. user approves once), Load decrypts vault.v2.enc AND mirrors master key
  //    into 0600 vault.v2.key so future self-signed updates survive Keychain lockout.
  {
    const auto dir = root / "self_heal_mirror";
    CleansedKey kc_key{};
    ok &= Expect(RAND_bytes(kc_key.bytes.data(), static_cast<int>(kVaultKeySize)) == 1,
                 "RAND_bytes should generate Keychain master key");
    std::vector<uint8_t> blob;
    ok &= Expect(EncryptV2VaultBlob({{conn_key, "KeepMe"}}, kc_key.bytes.data(), &blob) &&
                     WritePrivateFileAtomic(dir / "vault.v2.enc", blob.data(), blob.size()),
                 "writing pre-existing vault.v2.enc should succeed");

    bool keychain_blocked = false;
    VaultBackendHooks hooks;
    hooks.vault_dir = dir;
    hooks.hardware_uuid = uuid_a;
    hooks.uid = uid;
    hooks.load_keychain_master_key = [&](bool, CleansedKey* out, int* out_status) {
      if (keychain_blocked) {
        if (out_status) *out_status = -25293;
        return KeychainReadStatus::kUnavailable;
      }
      std::memcpy(out->bytes.data(), kc_key.bytes.data(), kVaultKeySize);
      if (out_status) *out_status = 0;
      return KeychainReadStatus::kOk;
    };

    VaultEngine engine(hooks);
    std::string loaded;
    ok &= Expect(engine.LoadEntry(conn_key, /*allow_interactive=*/true, &loaded) &&
                     loaded == "KeepMe",
                 "Load should recover existing v2 password from readable Keychain");
    ok &= Expect(FileExistsNoFollow(dir / "vault.v2.key"),
                 "successful Keychain load must mirror master key into vault.v2.key");

    // Now lock out Keychain to simulate a future self-signed update.
    keychain_blocked = true;
    loaded.clear();
    ok &= Expect(engine.LoadEntry(conn_key, /*allow_interactive=*/false, &loaded) &&
                     loaded == "KeepMe",
                 "mirrored vault.v2.key must keep passwords readable after Keychain lockout");
  }

  // 4. Legacy v1 -> v2 migration works even when Keychain is completely unavailable,
  //    and securely erases vault.v1.enc after verifying vault.v2.enc.
  {
    const auto dir = root / "v1_to_v2_no_keychain";
    std::vector<uint8_t> v1_blob;
    ok &= Expect(EncryptLegacyV1VaultBlobForTest({{conn_key, "V1Pass"}}, uuid_a, uid, &v1_blob) &&
                     WritePrivateFileAtomic(dir / "vault.v1.enc", v1_blob.data(), v1_blob.size()),
                 "writing legacy vault.v1.enc for migration test should succeed");

    VaultBackendHooks hooks;
    hooks.vault_dir = dir;
    hooks.hardware_uuid = uuid_a;
    hooks.uid = uid;
    hooks.load_keychain_master_key = [](bool, CleansedKey*, int* out_status) {
      if (out_status) *out_status = -25300;  // errSecItemNotFound
      return KeychainReadStatus::kNotFound;
    };
    hooks.store_keychain_master_key = [](const CleansedKey&, bool, int* out_status) {
      if (out_status) *out_status = -34018;  // errSecMissingEntitlement
      return false;
    };

    VaultEngine engine(hooks);
    std::string loaded;
    ok &= Expect(engine.LoadEntry(conn_key, /*allow_interactive=*/true, &loaded) &&
                     loaded == "V1Pass",
                 "v1 -> v2 migration must preserve saved passwords even when Keychain rejects writes");
    ok &= Expect(FileExistsNoFollow(dir / "vault.v2.enc") &&
                     FileExistsNoFollow(dir / "vault.v2.key") &&
                     !FileExistsNoFollow(dir / "vault.v1.enc"),
                 "v1 -> v2 migration must create v2 files and securely erase vault.v1.enc");
  }

  // 5. Background deferred guard: when vault.v2.enc exists without vault.v2.key
  //    and Keychain returns kDeferred (-25308) in background mode, Save must NOT
  //    overwrite the recoverable vault.
  {
    const auto dir = root / "bg_deferred_guard";
    CleansedKey existing_key{};
    ok &= Expect(RAND_bytes(existing_key.bytes.data(), static_cast<int>(kVaultKeySize)) == 1,
                 "RAND_bytes should generate existing key");
    std::vector<uint8_t> blob;
    ok &= Expect(EncryptV2VaultBlob({{conn_key, "Protected"}}, existing_key.bytes.data(), &blob) &&
                     WritePrivateFileAtomic(dir / "vault.v2.enc", blob.data(), blob.size()),
                 "writing protected vault.v2.enc should succeed");

    VaultBackendHooks hooks;
    hooks.vault_dir = dir;
    hooks.hardware_uuid = uuid_a;
    hooks.uid = uid;
    hooks.load_keychain_master_key = [](bool allow_interactive, CleansedKey*, int* out_status) {
      if (out_status) *out_status = -25308;  // errSecInteractionNotAllowed
      return allow_interactive ? KeychainReadStatus::kUnavailable : KeychainReadStatus::kDeferred;
    };

    VaultEngine engine(hooks);
    ok &= Expect(!engine.SaveEntry("connection/other", "TmpPwd", /*allow_interactive=*/false),
                 "background Save must defer rather than clobber recoverable v2 vault");
    // Verify original vault.v2.enc is completely intact.
    CleansedEntryMap check;
    ok &= Expect(engine.OpenV2Vault(existing_key, &check) == FileVaultStatus::kOk &&
                     check.entries[conn_key] == "Protected",
                 "deferred background Save must leave original vault.v2.enc untouched");
  }

  // 6. Corrupt vault.v1.enc + valid Keychain master key must NOT fail Save
  //    (regression for previous `if (probe != kNotFound) return false` bug).
  {
    const auto dir = root / "corrupt_v1_valid_kc";
    const uint8_t junk[] = {'b', 'a', 'd', 'v', '1'};
    ok &= Expect(WritePrivateFileAtomic(dir / "vault.v1.enc", junk, sizeof(junk)),
                 "writing corrupt vault.v1.enc should succeed");

    CleansedKey kc_key{};
    ok &= Expect(RAND_bytes(kc_key.bytes.data(), static_cast<int>(kVaultKeySize)) == 1,
                 "RAND_bytes should generate valid Keychain key");
    VaultBackendHooks hooks;
    hooks.vault_dir = dir;
    hooks.hardware_uuid = uuid_a;
    hooks.uid = uid;
    hooks.load_keychain_master_key = [&](bool, CleansedKey* out, int* out_status) {
      std::memcpy(out->bytes.data(), kc_key.bytes.data(), kVaultKeySize);
      if (out_status) *out_status = 0;
      return KeychainReadStatus::kOk;
    };

    VaultEngine engine(hooks);
    std::string loaded;
    ok &= Expect(engine.SaveEntry(conn_key, "Fresh1", /*allow_interactive=*/true) &&
                     engine.LoadEntry(conn_key, /*allow_interactive=*/true, &loaded) &&
                     loaded == "Fresh1",
                 "Save must succeed when vault.v1.enc is corrupt and Keychain master key is valid");
  }

  // 7. Non-static CSPRNG entropy check: two fresh vaults produce distinct 32-byte
  //    master keys (must never regress to hardcoded/hardware-only key derivation).
  {
    const auto dir1 = root / "entropy_1";
    const auto dir2 = root / "entropy_2";
    VaultBackendHooks h1{dir1, uuid_a, uid, nullptr, nullptr, nullptr, nullptr};
    VaultBackendHooks h2{dir2, uuid_a, uid, nullptr, nullptr, nullptr, nullptr};
    VaultEngine e1(h1);
    VaultEngine e2(h2);
    ok &= Expect(e1.SaveEntry(conn_key, "SamePw", true) &&
                     e2.SaveEntry(conn_key, "SamePw", true),
                 "fresh vaults should initialize and save cleanly");
    CleansedKey k1{}, k2{};
    ok &= Expect(e1.ReadKeyFile(&k1) == FileVaultStatus::kOk &&
                     e2.ReadKeyFile(&k2) == FileVaultStatus::kOk &&
                     CRYPTO_memcmp(k1.bytes.data(), k2.bytes.data(), kVaultKeySize) != 0,
                 "independent vaults on same hardware must generate distinct CSPRNG master keys");
  }

  // 8. Reject permissive permissions (0644) and symlinks on private files.
  {
    const auto dir = root / "perm_symlink_check";
    VaultBackendHooks h{dir, uuid_a, uid, nullptr, nullptr, nullptr, nullptr};
    VaultEngine engine(h);
    ok &= Expect(engine.SaveEntry(conn_key, "SecPw1", true), "initial save should succeed");
    ok &= Expect(chmod((dir / "vault.v2.key").c_str(), 0644) == 0, "chmod 0644 for test");
    CleansedKey rejected{};
    ok &= Expect(engine.ReadKeyFile(&rejected) == FileVaultStatus::kIoError,
                 "ReadKeyFile must reject world/group-readable 0644 keyfile");

    const auto link_path = dir / "symlink.key";
    std::filesystem::create_symlink(dir / "vault.v2.key", link_path, ec);
    std::vector<uint8_t> out;
    ok &= Expect(ReadPrivateFile(link_path, &out) == FileReadStatus::kError,
                 "ReadPrivateFile must reject symlinks via O_NOFOLLOW");
  }

  std::filesystem::remove_all(root, ec);
  return ok;
}
#endif

bool TestWindowsCredentialCacheAndMissingPathStatus() {
  using crossdesk::private_file::HasAnyExistingCacheFile;
  using crossdesk::private_file::IsMissingPathStatus;
  using crossdesk::private_file::IsPathMissingOrThrow;
  using crossdesk::private_file::ReadPrivateCacheIfPresent;
  namespace fs = std::filesystem;

  bool ok = true;
  const std::error_code ok_ec{};
  const std::error_code enoent_ec =
      std::make_error_code(std::errc::no_such_file_or_directory);
  const std::error_code eacces_ec =
      std::make_error_code(std::errc::permission_denied);
  const std::error_code eio_ec = std::make_error_code(std::errc::io_error);
  const std::error_code eagain_ec =
      std::make_error_code(std::errc::resource_unavailable_try_again);

  // 0. Truth table for MSVC STL vs POSIX STL symlink_status semantics.
  ok &= Expect(IsMissingPathStatus(fs::file_status(fs::file_type::not_found), ok_ec),
               "POSIX not_found with empty ec must be treated as missing");
  ok &= Expect(IsMissingPathStatus(fs::file_status(fs::file_type::not_found), enoent_ec),
               "MSVC not_found with errc::no_such_file_or_directory must be treated as missing");
  ok &= Expect(!IsMissingPathStatus(fs::file_status(fs::file_type::none), eacces_ec),
               "permission_denied with file_type::none must never be treated as missing");
  ok &= Expect(!IsMissingPathStatus(fs::file_status(fs::file_type::not_found), eacces_ec),
               "permission_denied even with file_type::not_found must never be treated as missing");
  ok &= Expect(!IsMissingPathStatus(fs::file_status(fs::file_type::not_found), eio_ec),
               "I/O error must never be treated as missing");
  ok &= Expect(!IsMissingPathStatus(fs::file_status(fs::file_type::not_found), eagain_ec),
               "non-ENOENT error (e.g. ERROR_NOT_READY) must never be treated as missing");
  ok &= Expect(!IsMissingPathStatus(fs::file_status(fs::file_type::regular), ok_ec) &&
                   !IsMissingPathStatus(fs::file_status(fs::file_type::symlink), ok_ec) &&
                   !IsMissingPathStatus(fs::file_status(fs::file_type::directory), ok_ec),
               "existing regular/symlink/directory paths must never be treated as missing");

  // Cross-check file_transfer::detail::IsMissingPathStatus matches identical semantics.
  ok &= Expect(
      crossdesk::file_transfer::detail::IsMissingPathStatus(
          fs::file_status(fs::file_type::not_found), ok_ec) &&
          crossdesk::file_transfer::detail::IsMissingPathStatus(
              fs::file_status(fs::file_type::not_found), enoent_ec) &&
          !crossdesk::file_transfer::detail::IsMissingPathStatus(
              fs::file_status(fs::file_type::none), eacces_ec) &&
          !crossdesk::file_transfer::detail::IsMissingPathStatus(
              fs::file_status(fs::file_type::not_found), eagain_ec),
      "file_transfer::detail::IsMissingPathStatus must enforce MSVC-safe missing semantics");

#if defined(_WIN32)
  // On Windows MSVC, verify actual Win32 ERROR_FILE_NOT_FOUND (2) and
  // ERROR_PATH_NOT_FOUND (3) both match std::errc::no_such_file_or_directory,
  // while ERROR_ACCESS_DENIED (5) and ERROR_NOT_READY (21) are rejected.
  const std::error_code win_file_not_found(
      static_cast<int>(ERROR_FILE_NOT_FOUND), std::system_category());
  const std::error_code win_path_not_found(
      static_cast<int>(ERROR_PATH_NOT_FOUND), std::system_category());
  const std::error_code win_access_denied(
      static_cast<int>(ERROR_ACCESS_DENIED), std::system_category());
  const std::error_code win_not_ready(
      static_cast<int>(ERROR_NOT_READY), std::system_category());
  ok &= Expect(IsMissingPathStatus(fs::file_status(fs::file_type::not_found), win_file_not_found),
               "Win32 ERROR_FILE_NOT_FOUND (2) must be recognized as missing");
  ok &= Expect(IsMissingPathStatus(fs::file_status(fs::file_type::not_found), win_path_not_found),
               "Win32 ERROR_PATH_NOT_FOUND (3) must be recognized as missing");
  ok &= Expect(!IsMissingPathStatus(fs::file_status(fs::file_type::none), win_access_denied) &&
                   !IsMissingPathStatus(fs::file_status(fs::file_type::not_found), win_access_denied) &&
                   !IsMissingPathStatus(fs::file_status(fs::file_type::not_found), win_not_ready),
               "Win32 ERROR_ACCESS_DENIED (5) and ERROR_NOT_READY (21) must not be treated as missing");
#endif

  // Helper simulating Windows SettingsManager::Load() v3 -> v2 -> v1 lookup + guard.
  struct SimulatedEntry {
    fs::file_type type = fs::file_type::not_found;
    std::error_code stat_ec{};
    std::string payload;
    std::error_code read_ec{};
    bool reject_non_regular = false;
  };
  struct LookupOutcome {
    std::string loaded_tier;
    std::string loaded_payload;
    bool allowed_first_run_create = false;
    bool threw_system_error = false;
    std::error_code thrown_ec{};
    bool threw_runtime_error = false;
    int read_calls = 0;
  };

  auto run_windows_cache_lookup =
      [&](const fs::path& cache_dir,
          const std::unordered_map<std::string, SimulatedEntry>& entries,
          const std::error_code& missing_ec) -> LookupOutcome {
    LookupOutcome out;
    auto stat_fn = [&](const fs::path& p, std::error_code& ec) -> fs::file_status {
      const auto it = entries.find(p.filename().string());
      if (it == entries.end()) {
        ec = missing_ec;
        return fs::file_status(fs::file_type::not_found);
      }
      ec = it->second.stat_ec;
      return fs::file_status(it->second.type);
    };
    auto read_fn = [&](const fs::path& p) -> std::string {
      ++out.read_calls;
      const auto it = entries.find(p.filename().string());
      if (it == entries.end()) {
        throw std::system_error(missing_ec, "Cannot open private path");
      }
      if (it->second.read_ec) {
        throw std::system_error(it->second.read_ec, "Cannot open private path");
      }
      if (it->second.reject_non_regular || it->second.type != fs::file_type::regular) {
        throw std::runtime_error("Unexpected private path type");
      }
      return it->second.payload;
    };
    auto valid_payload = [](const std::string& raw, const std::string& expected_prefix) {
      return raw.rfind(expected_prefix, 0) == 0;
    };

    try {
      std::string raw;
      if (ReadPrivateCacheIfPresent(cache_dir / "secure_cache_v3.enc", raw, stat_fn, read_fn) &&
          valid_payload(raw, "V3:")) {
        out.loaded_tier = "v3";
        out.loaded_payload = raw;
        return out;
      }
      raw.clear();
      if (ReadPrivateCacheIfPresent(cache_dir / "secure_cache_v2.enc", raw, stat_fn, read_fn) &&
          valid_payload(raw, "V2:")) {
        out.loaded_tier = "v2";
        out.loaded_payload = raw;
        return out;
      }
      raw.clear();
      if (ReadPrivateCacheIfPresent(cache_dir / "secure_cache.enc", raw, stat_fn, read_fn) &&
          valid_payload(raw, "V1:")) {
        out.loaded_tier = "v1";
        out.loaded_payload = raw;
        return out;
      }
      if (HasAnyExistingCacheFile(cache_dir, stat_fn)) {
        throw std::runtime_error(
            "Cannot read existing Windows credential cache; existing data was kept");
      }
      out.allowed_first_run_create = true;
    } catch (const std::system_error& e) {
      out.threw_system_error = true;
      out.thrown_ec = e.code();
    } catch (const std::runtime_error&) {
      out.threw_runtime_error = true;
    }
    return out;
  };

  const fs::path fake_cache = fs::path("fake_win_cache_dir");

  // Scenario 1 (Issue #5): Empty/missing cache dir with NO cache files.
  // MSVC symlink_status returns {file_type::not_found, errc::no_such_file_or_directory}
  // (covering both ERROR_FILE_NOT_FOUND=2 and ERROR_PATH_NOT_FOUND=3).
  // Must NOT call private_file::Read and must allow first-run creation cleanly.
  {
    std::unordered_map<std::string, SimulatedEntry> files;
    const auto res = run_windows_cache_lookup(fake_cache, files, enoent_ec);
    ok &= Expect(res.allowed_first_run_create && !res.threw_system_error &&
                     !res.threw_runtime_error && res.read_calls == 0,
                 "Issue #5 scenario 1: absent v3/v2/v1 with MSVC not_found+ENOENT must allow first-run creation without calling Read");

    // Simulate first-run creation persisting secure_cache_v3.enc, then re-loading.
    files["secure_cache_v3.enc"] = {fs::file_type::regular, ok_ec, "V3:fresh-id", ok_ec, false};
    const auto reloaded = run_windows_cache_lookup(fake_cache, files, enoent_ec);
    ok &= Expect(reloaded.loaded_tier == "v3" && reloaded.loaded_payload == "V3:fresh-id" &&
                     reloaded.read_calls == 1,
                 "after first-run creation, subsequent load must read created v3 cache");
  }

  // Scenario 2: Legacy v2-only and v1-only caches with missing v3 (MSVC not_found+ENOENT).
  // Must skip absent v3 and migrate from v2 or v1 seamlessly.
  {
    std::unordered_map<std::string, SimulatedEntry> v2_only;
    v2_only["secure_cache_v2.enc"] = {fs::file_type::regular, ok_ec, "V2:legacy-id-2", ok_ec, false};
    const auto res_v2 = run_windows_cache_lookup(fake_cache, v2_only, enoent_ec);
    ok &= Expect(res_v2.loaded_tier == "v2" && res_v2.loaded_payload == "V2:legacy-id-2" &&
                     !res_v2.allowed_first_run_create && res_v2.read_calls == 1,
                 "Issue #5 scenario 2a: v2-only install must skip missing v3 and load v2 for migration");

    std::unordered_map<std::string, SimulatedEntry> v1_only;
    v1_only["secure_cache.enc"] = {fs::file_type::regular, ok_ec, "V1:legacy-id-1", ok_ec, false};
    const auto res_v1 = run_windows_cache_lookup(fake_cache, v1_only, enoent_ec);
    ok &= Expect(res_v1.loaded_tier == "v1" && res_v1.loaded_payload == "V1:legacy-id-1" &&
                     !res_v1.allowed_first_run_create && res_v1.read_calls == 1,
                 "Issue #5 scenario 2b: v1-only install must skip missing v3/v2 and load v1 for migration");
  }

  // Scenario 3: Existing cache with permission_denied, symlink, directory, or corrupt payload.
  // Must strictly fail and NEVER fall through to first-run identity creation/overwrite.
  {
    // 3a. symlink_status itself fails with permission_denied.
    std::unordered_map<std::string, SimulatedEntry> stat_denied;
    stat_denied["secure_cache_v3.enc"] = {fs::file_type::none, eacces_ec, "", ok_ec, false};
    const auto res_stat_denied = run_windows_cache_lookup(fake_cache, stat_denied, enoent_ec);
    ok &= Expect(res_stat_denied.threw_system_error &&
                     res_stat_denied.thrown_ec == std::errc::permission_denied &&
                     !res_stat_denied.allowed_first_run_create &&
                     res_stat_denied.read_calls == 0,
                 "Issue #5 scenario 3a: permission_denied from symlink_status must throw and block recreation");

    // 3b. symlink_status succeeds (regular), but private_file::Read hits permission_denied.
    std::unordered_map<std::string, SimulatedEntry> read_denied;
    read_denied["secure_cache_v3.enc"] = {fs::file_type::regular, ok_ec, "", eacces_ec, false};
    const auto res_read_denied = run_windows_cache_lookup(fake_cache, read_denied, enoent_ec);
    ok &= Expect(res_read_denied.threw_system_error &&
                     res_read_denied.thrown_ec == std::errc::permission_denied &&
                     !res_read_denied.allowed_first_run_create &&
                     res_read_denied.read_calls == 1,
                 "Issue #5 scenario 3b: permission_denied from private_file::Read must throw and block recreation");

    // 3c. Existing cache path is a symlink or directory -> strictly rejected.
    std::unordered_map<std::string, SimulatedEntry> symlink_cache;
    symlink_cache["secure_cache_v3.enc"] = {fs::file_type::symlink, ok_ec, "V3:evil", ok_ec, true};
    const auto res_symlink = run_windows_cache_lookup(fake_cache, symlink_cache, enoent_ec);
    ok &= Expect(res_symlink.threw_runtime_error && !res_symlink.allowed_first_run_create,
                 "Issue #5 scenario 3c: symlink cache must be rejected and never overwritten");

    // 3d. Existing v3 file is corrupt -> HasAnyExistingCacheFile guard must block first-run recreation.
    std::unordered_map<std::string, SimulatedEntry> corrupt_v3;
    corrupt_v3["secure_cache_v3.enc"] = {fs::file_type::regular, ok_ec, "CORRUPT", ok_ec, false};
    const auto res_corrupt = run_windows_cache_lookup(fake_cache, corrupt_v3, enoent_ec);
    ok &= Expect(res_corrupt.threw_runtime_error && !res_corrupt.allowed_first_run_create,
                 "Issue #5 scenario 3d: corrupt existing v3 cache must fail closed and never recreate");

    // 3e. Non-ENOENT stat error paired with file_type::not_found (e.g. offline drive) must fail closed.
    std::unordered_map<std::string, SimulatedEntry> not_ready;
    not_ready["secure_cache_v3.enc"] = {fs::file_type::not_found, eagain_ec, "", ok_ec, false};
    const auto res_not_ready = run_windows_cache_lookup(fake_cache, not_ready, enoent_ec);
    ok &= Expect(res_not_ready.threw_system_error &&
                     res_not_ready.thrown_ec == std::errc::resource_unavailable_try_again &&
                     !res_not_ready.allowed_first_run_create,
                 "Issue #5 scenario 3e: non-ENOENT stat error must never be mistaken for missing cache");
  }

  // 4. Real filesystem integration tests for IsPathMissingOrThrow & file_transfer helpers.
  {
    std::error_code ec;
    const fs::path root =
        fs::temp_directory_path() / "crossdeck-win-cache-stl-test";
    fs::remove_all(root, ec);
    fs::create_directories(root, ec);

    const fs::path missing_file = root / "secure_cache_v3.enc";
    const fs::path missing_nested = root / "nonexistent_dir" / "secure_cache_v3.enc";
    const fs::path regular_file = root / "existing.enc";
    {
      std::ofstream f(regular_file, std::ios::binary);
      f << "hello";
    }

    ok &= Expect(IsPathMissingOrThrow(missing_file),
                 "IsPathMissingOrThrow must return true for missing file in existing dir");
    ok &= Expect(IsPathMissingOrThrow(missing_nested),
                 "IsPathMissingOrThrow must return true for missing file in absent dir");
    ok &= Expect(!IsPathMissingOrThrow(regular_file),
                 "IsPathMissingOrThrow must return false for existing regular file");
    ok &= Expect(crossdesk::file_transfer::detail::IsNotFound(missing_file) &&
                     crossdesk::file_transfer::detail::IsNotFound(missing_nested) &&
                     !crossdesk::file_transfer::detail::IsNotFound(regular_file),
                 "file_transfer::detail::IsNotFound must classify real missing and existing files");
    ok &= Expect(crossdesk::file_transfer::detail::IsNotSymlinkIfPresent(missing_file) &&
                     crossdesk::file_transfer::detail::IsNotSymlinkIfPresent(regular_file),
                 "file_transfer::detail::IsNotSymlinkIfPresent must accept missing and regular files");

#if !defined(_WIN32)
    const fs::path dangling_link = root / "dangling.enc";
    fs::create_symlink(root / "does_not_exist_target", dangling_link, ec);
    ok &= Expect(!ec && !IsPathMissingOrThrow(dangling_link),
                 "IsPathMissingOrThrow must not treat dangling symlink as missing");
    ok &= Expect(!crossdesk::file_transfer::detail::IsNotSymlinkIfPresent(dangling_link),
                 "file_transfer::detail::IsNotSymlinkIfPresent must reject dangling symlink");

    if (geteuid() != 0) {
      const fs::path locked_dir = root / "locked";
      fs::create_directories(locked_dir, ec);
      {
        std::ofstream f(locked_dir / "secure_cache_v3.enc", std::ios::binary);
        f << "secret";
      }
      if (chmod(locked_dir.c_str(), 0000) == 0) {
        bool threw_perm = false;
        try {
          (void)IsPathMissingOrThrow(locked_dir / "secure_cache_v3.enc");
        } catch (const std::filesystem::filesystem_error& e) {
          threw_perm = (e.code() == std::errc::permission_denied);
        }
        const bool existing_guard = HasAnyExistingCacheFile(
            locked_dir, [](const fs::path& p, std::error_code& st_ec) {
              return fs::symlink_status(p, st_ec);
            });
        (void)chmod(locked_dir.c_str(), 0700);
        ok &= Expect(threw_perm,
                     "IsPathMissingOrThrow must throw filesystem_error(permission_denied) on unreadable dir");
        ok &= Expect(existing_guard,
                     "HasAnyExistingCacheFile must fail closed on unreadable dir");
      }
    }
#endif

    fs::remove_all(root, ec);
  }

  return ok;
}

bool TestWindowsPrivateFileLegacyAclPolicyAndDiagnostics() {
  using namespace crossdesk::private_file;
  namespace fs = std::filesystem;
  bool ok = true;

  auto make_protected_parent = []() {
    WindowsSecuritySnapshot dir{};
    dir.is_directory = true;
    dir.is_reparse_point = false;
    dir.number_of_links = 1;
    dir.owner = WindowsOwnerKind::kCurrentUser;
    dir.has_dacl = true;
    dir.dacl_protected = true;
    dir.aces = {
        {WindowsAceType::kAccessAllowed, WindowsTrusteeKind::kCurrentUser,
         kWindowsFileAllAccess,
         static_cast<uint8_t>(windows_ace_flags::kObjectInherit |
                              windows_ace_flags::kContainerInherit)},
    };
    return dir;
  };

  auto make_legacy_inherited_file = []() {
    WindowsSecuritySnapshot file{};
    file.is_directory = false;
    file.is_reparse_point = false;
    file.number_of_links = 1;
    file.owner = WindowsOwnerKind::kBuiltinAdministrators;
    file.has_dacl = true;
    file.dacl_protected = false;
    file.aces = {
        {WindowsAceType::kAccessAllowed, WindowsTrusteeKind::kCurrentUser,
         kWindowsFileAllAccess, windows_ace_flags::kInherited},
    };
    return file;
  };

  // 1. Valid legacy v1.7.13-39 -> v1.8.2 upgrade combination:
  //    protected current-user-owned parent + Administrators-owned single-link
  //    regular file inheriting current-user full-control ACE (INHERITED_ACE).
  {
    const auto parent = make_protected_parent();
    const auto legacy_file = make_legacy_inherited_file();
    const auto eval =
        EvaluateWindowsPrivatePathPolicy(legacy_file, false, parent);
    ok &= Expect(eval.allowed() && eval.needs_hardening() &&
                     eval.verdict ==
                         WindowsPrivatePathVerdict::
                             kLegacyInheritedFromProtectedParent,
                 "Issue #5 legacy admin-owned inherited file in protected current-user dir must be allowed and flagged for hardening");

    // Parent directory with split FA (this folder) + OICI|IO GA (child objects)
    // is also a valid protected current-user-only parent directory.
    auto split_parent = make_protected_parent();
    split_parent.aces = {
        {WindowsAceType::kAccessAllowed, WindowsTrusteeKind::kCurrentUser,
         kWindowsFileAllAccess, 0},
        {WindowsAceType::kAccessAllowed, WindowsTrusteeKind::kCurrentUser,
         kWindowsGenericAll,
         static_cast<uint8_t>(windows_ace_flags::kObjectInherit |
                              windows_ace_flags::kContainerInherit |
                              windows_ace_flags::kInheritOnly)},
    };
    const auto eval_split =
        EvaluateWindowsPrivatePathPolicy(legacy_file, false, split_parent);
    ok &= Expect(eval_split.allowed() && eval_split.needs_hardening(),
                 "protected current-user parent with split FA + OICI|IO GA ACEs must allow legacy transition");

    // Existing protected Administrators-owned legacy file/dir stays accepted.
    auto legacy_protected_file = legacy_file;
    legacy_protected_file.dacl_protected = true;
    legacy_protected_file.aces[0].flags = 0;
    const auto eval_prot_file =
        EvaluateWindowsPrivatePathPolicy(legacy_protected_file, false);
    ok &= Expect(eval_prot_file.allowed() && !eval_prot_file.needs_hardening() &&
                     eval_prot_file.verdict ==
                         WindowsPrivatePathVerdict::kLegacyProtectedAdminOwner,
                 "existing protected Administrators-owned file must remain accepted");

    auto legacy_protected_dir = parent;
    legacy_protected_dir.owner = WindowsOwnerKind::kBuiltinAdministrators;
    const auto eval_prot_dir =
        EvaluateWindowsPrivatePathPolicy(legacy_protected_dir, true);
    ok &= Expect(eval_prot_dir.allowed() &&
                     eval_prot_dir.verdict ==
                         WindowsPrivatePathVerdict::kLegacyProtectedAdminOwner,
                 "existing protected Administrators-owned directory must remain accepted");

    // Post-hardening strict current-user file passes without needing hardening.
    auto strict_file = legacy_protected_file;
    strict_file.owner = WindowsOwnerKind::kCurrentUser;
    const auto eval_strict =
        EvaluateWindowsPrivatePathPolicy(strict_file, false);
    ok &= Expect(eval_strict.allowed() && !eval_strict.needs_hardening() &&
                     eval_strict.verdict ==
                         WindowsPrivatePathVerdict::kStrictCurrentUser,
                 "hardened current-user protected file must satisfy strict policy without re-hardening");
  }

  // 2. Unprotected or untrusted parent directory must be strictly rejected
  //    and NEVER treated as missing.
  {
    const auto legacy_file = make_legacy_inherited_file();

    // 2a. Missing parent snapshot.
    const auto no_parent =
        EvaluateWindowsPrivatePathPolicy(legacy_file, false, std::nullopt);
    ok &= Expect(!no_parent.allowed() &&
                     no_parent.verdict ==
                         WindowsPrivatePathVerdict::kRejectInsecureParent &&
                     no_parent.error_category() ==
                         ErrorCategory::kPermissionOrOwnership,
                 "legacy admin-owned inherited file without verified parent must be rejected");

    // 2b. Unprotected parent (missing SE_DACL_PROTECTED).
    auto unprotected_parent = make_protected_parent();
    unprotected_parent.dacl_protected = false;
    ok &= Expect(!EvaluateWindowsPrivatePathPolicy(legacy_file, false,
                                                   unprotected_parent)
                      .allowed(),
                 "unprotected parent directory (no SE_DACL_PROTECTED) must be rejected");

    // 2c. Parent owned by another user or Administrators.
    auto foreign_owner_parent = make_protected_parent();
    foreign_owner_parent.owner = WindowsOwnerKind::kOther;
    ok &= Expect(!EvaluateWindowsPrivatePathPolicy(legacy_file, false,
                                                   foreign_owner_parent)
                      .allowed(),
                 "parent directory owned by another user must be rejected");

    auto admin_owner_parent = make_protected_parent();
    admin_owner_parent.owner = WindowsOwnerKind::kBuiltinAdministrators;
    ok &= Expect(!EvaluateWindowsPrivatePathPolicy(legacy_file, false,
                                                   admin_owner_parent)
                      .allowed(),
                 "parent directory owned by Administrators must be rejected for inherited transition");

    // 2d. Parent with shared Users/Everyone ACE, DENY ACE, NULL/empty DACL,
    //     inherited ACE, reparse point, or non-directory type.
    auto shared_parent = make_protected_parent();
    shared_parent.aces.push_back(
        {WindowsAceType::kAccessAllowed, WindowsTrusteeKind::kOther,
         kWindowsFileAllAccess, 0});
    ok &= Expect(!EvaluateWindowsPrivatePathPolicy(legacy_file, false,
                                                   shared_parent)
                      .allowed(),
                 "parent directory granting Users/Everyone access must be rejected");

    auto deny_parent = make_protected_parent();
    deny_parent.aces.push_back(
        {WindowsAceType::kAccessDenied, WindowsTrusteeKind::kCurrentUser,
         kWindowsFileAllAccess, 0});
    ok &= Expect(!EvaluateWindowsPrivatePathPolicy(legacy_file, false,
                                                   deny_parent)
                      .allowed(),
                 "parent directory containing DENY ACE must be rejected");

    auto null_dacl_parent = make_protected_parent();
    null_dacl_parent.has_dacl = false;
    ok &= Expect(!EvaluateWindowsPrivatePathPolicy(legacy_file, false,
                                                   null_dacl_parent)
                      .allowed(),
                 "parent directory with NULL DACL must be rejected");

    auto inherited_ace_parent = make_protected_parent();
    inherited_ace_parent.aces[0].flags |= windows_ace_flags::kInherited;
    ok &= Expect(!EvaluateWindowsPrivatePathPolicy(legacy_file, false,
                                                   inherited_ace_parent)
                      .allowed(),
                 "parent directory containing inherited ACE must be rejected");

    auto reparse_parent = make_protected_parent();
    reparse_parent.is_reparse_point = true;
    ok &= Expect(!EvaluateWindowsPrivatePathPolicy(legacy_file, false,
                                                   reparse_parent)
                      .allowed(),
                 "reparse-point/junction parent directory must be rejected");

    auto readonly_parent = make_protected_parent();
    readonly_parent.aces[0].access_mask = 0x00120089u;  // FILE_GENERIC_READ only
    ok &= Expect(!EvaluateWindowsPrivatePathPolicy(legacy_file, false,
                                                   readonly_parent)
                      .allowed(),
                 "parent directory without full current-user control must be rejected");

    // Unprotected admin-owned directory itself must NEVER be allowed.
    auto unprotected_admin_dir = make_protected_parent();
    unprotected_admin_dir.owner = WindowsOwnerKind::kBuiltinAdministrators;
    unprotected_admin_dir.dacl_protected = false;
    ok &= Expect(!EvaluateWindowsPrivatePathPolicy(unprotected_admin_dir, true)
                      .allowed(),
                 "unprotected Administrators-owned directory must be strictly rejected");
  }

  // 3. Unsafe file attributes / ACLs must be strictly rejected even inside a
  //    protected current-user parent directory.
  {
    const auto parent = make_protected_parent();

    // 3a. Shared group / other user ACE on file.
    auto shared_file = make_legacy_inherited_file();
    shared_file.aces.push_back(
        {WindowsAceType::kAccessAllowed, WindowsTrusteeKind::kOther,
         0x00120089u, windows_ace_flags::kInherited});
    const auto eval_shared =
        EvaluateWindowsPrivatePathPolicy(shared_file, false, parent);
    ok &= Expect(!eval_shared.allowed() &&
                     eval_shared.verdict ==
                         WindowsPrivatePathVerdict::kRejectUnsafeAcl &&
                     eval_shared.error_category() ==
                         ErrorCategory::kPermissionOrOwnership,
                 "file with foreign/Users/Everyone ACE must be rejected");

    // 3b. DENY ACE or unknown ACE type on file.
    auto deny_file = make_legacy_inherited_file();
    deny_file.aces.push_back(
        {WindowsAceType::kAccessDenied, WindowsTrusteeKind::kCurrentUser,
         kWindowsFileAllAccess, 0});
    ok &= Expect(!EvaluateWindowsPrivatePathPolicy(deny_file, false, parent)
                      .allowed(),
                 "file containing DENY ACE must be rejected");

    auto unknown_ace_file = make_legacy_inherited_file();
    unknown_ace_file.aces.push_back(
        {WindowsAceType::kOther, WindowsTrusteeKind::kCurrentUser,
         kWindowsFileAllAccess, 0});
    ok &= Expect(!EvaluateWindowsPrivatePathPolicy(unknown_ace_file, false, parent)
                      .allowed(),
                 "file containing unknown ACE type must be rejected");

    // 3c. Disallowed ACE flags (OBJECT_INHERIT, CONTAINER_INHERIT,
    //     NO_PROPAGATE_INHERIT, INHERIT_ONLY) and contradictory protected+inherited.
    for (uint8_t bad_flag : {windows_ace_flags::kObjectInherit,
                             windows_ace_flags::kContainerInherit,
                             windows_ace_flags::kNoPropagateInherit,
                             windows_ace_flags::kInheritOnly}) {
      auto bad_flag_file = make_legacy_inherited_file();
      bad_flag_file.aces[0].flags =
          static_cast<uint8_t>(windows_ace_flags::kInherited | bad_flag);
      const auto eval_flag =
          EvaluateWindowsPrivatePathPolicy(bad_flag_file, false, parent);
      ok &= Expect(!eval_flag.allowed() &&
                       eval_flag.verdict ==
                           WindowsPrivatePathVerdict::kRejectUnsafeAcl,
                   "file with OBJECT_INHERIT/CONTAINER_INHERIT/NO_PROPAGATE/INHERIT_ONLY ACE flag must be rejected");
    }
    auto contradictory_file = make_legacy_inherited_file();
    contradictory_file.dacl_protected = true;
    ok &= Expect(!EvaluateWindowsPrivatePathPolicy(contradictory_file, false,
                                                   parent)
                      .allowed(),
                 "contradictory protected DACL with INHERITED_ACE must be rejected");

    // 3d. NULL DACL and empty DACL.
    auto null_dacl_file = make_legacy_inherited_file();
    null_dacl_file.has_dacl = false;
    const auto eval_null_dacl =
        EvaluateWindowsPrivatePathPolicy(null_dacl_file, false, parent);
    ok &= Expect(!eval_null_dacl.allowed() &&
                     eval_null_dacl.verdict ==
                         WindowsPrivatePathVerdict::kRejectNullOrEmptyDacl,
                 "file with NULL DACL must be rejected");

    auto empty_dacl_file = make_legacy_inherited_file();
    empty_dacl_file.aces.clear();
    ok &= Expect(!EvaluateWindowsPrivatePathPolicy(empty_dacl_file, false, parent)
                      .allowed(),
                 "file with empty DACL must be rejected");

    // 3e. Reparse point / symlink, unexpected directory type, multiple hard links,
    //     and untrusted owner.
    auto reparse_file = make_legacy_inherited_file();
    reparse_file.is_reparse_point = true;
    const auto eval_reparse =
        EvaluateWindowsPrivatePathPolicy(reparse_file, false, parent);
    ok &= Expect(!eval_reparse.allowed() &&
                     eval_reparse.verdict ==
                         WindowsPrivatePathVerdict::kRejectReparsePoint &&
                     eval_reparse.error_category() ==
                         ErrorCategory::kReparsePointOrType,
                 "reparse-point file must be rejected with kReparsePointOrType");

    auto dir_as_file = make_legacy_inherited_file();
    dir_as_file.is_directory = true;
    const auto eval_dir_as_file =
        EvaluateWindowsPrivatePathPolicy(dir_as_file, false, parent);
    ok &= Expect(!eval_dir_as_file.allowed() &&
                     eval_dir_as_file.verdict ==
                         WindowsPrivatePathVerdict::kRejectUnexpectedType &&
                     eval_dir_as_file.error_category() ==
                         ErrorCategory::kReparsePointOrType,
                 "directory opened as private file must be rejected with kReparsePointOrType");

    auto hardlink_file = make_legacy_inherited_file();
    hardlink_file.number_of_links = 2;
    const auto eval_hardlink =
        EvaluateWindowsPrivatePathPolicy(hardlink_file, false, parent);
    ok &= Expect(!eval_hardlink.allowed() &&
                     eval_hardlink.verdict ==
                         WindowsPrivatePathVerdict::kRejectMultipleLinks &&
                     eval_hardlink.error_category() == ErrorCategory::kHardLink,
                 "file with nNumberOfLinks > 1 must be rejected with kHardLink");

    auto foreign_file = make_legacy_inherited_file();
    foreign_file.owner = WindowsOwnerKind::kOther;
    const auto eval_foreign =
        EvaluateWindowsPrivatePathPolicy(foreign_file, false, parent);
    ok &= Expect(!eval_foreign.allowed() &&
                     eval_foreign.verdict ==
                         WindowsPrivatePathVerdict::kRejectUntrustedOwner,
                 "file owned by foreign user must be rejected");
  }

  // 4. End-to-end upgrade hardening & fail-closed cache pipeline simulation
  //    (verifies hardening rewrite to strict current-user + SE_DACL_PROTECTED,
  //     cleanup of legacy v2/v1, and strict non-missing rejection on bad ACL).
  {
    struct VirtualFile {
      WindowsSecuritySnapshot security;
      std::string payload;
    };
    const auto parent = make_protected_parent();
    const auto enoent_ec =
        std::make_error_code(std::errc::no_such_file_or_directory);

    auto run_upgrade = [&](std::unordered_map<std::string, VirtualFile>& store,
                           const WindowsSecuritySnapshot& dir_security,
                           bool& hardened_rewritten,
                           CredentialLoadFailureKind& failure_kind,
                           std::string& failure_summary) -> bool {
      hardened_rewritten = false;
      failure_kind = CredentialLoadFailureKind::kOther;
      failure_summary.clear();

      auto stat_fn = [&](const fs::path& p,
                         std::error_code& ec) -> fs::file_status {
        const auto it = store.find(p.filename().string());
        if (it == store.end()) {
          ec = enoent_ec;
          return fs::file_status(fs::file_type::not_found);
        }
        ec.clear();
        return fs::file_status(it->second.security.is_reparse_point
                                   ? fs::file_type::symlink
                                   : (it->second.security.is_directory
                                          ? fs::file_type::directory
                                          : fs::file_type::regular));
      };
      auto read_fn = [&](const fs::path& p,
                         bool* needs_hardening) -> std::string {
        const auto it = store.find(p.filename().string());
        if (it == store.end()) {
          throw std::system_error(enoent_ec, "Cannot open private path");
        }
        auto eval = EvaluateWindowsPrivatePathPolicy(it->second.security, false,
                                                     std::nullopt);
        if (eval.verdict == WindowsPrivatePathVerdict::kRejectInsecureParent) {
          eval = EvaluateWindowsPrivatePathPolicy(it->second.security, false,
                                                  dir_security);
        }
        if (!eval.allowed()) {
          throw PrivateFileError(eval.error_category(), eval.reason());
        }
        if (needs_hardening) {
          *needs_hardening = eval.needs_hardening();
        }
        return it->second.payload;
      };

      const fs::path cache_dir("sim_cache");
      try {
        std::string raw;
        bool acl_needs_hardening = false;
        if (ReadPrivateCacheIfPresent(cache_dir / "secure_cache_v3.enc", raw,
                                      &acl_needs_hardening, stat_fn, read_fn)) {
          const bool is_dpapi = raw.rfind("DPAPI:V3:", 0) == 0;
          const bool is_plain_v3 = raw.rfind("V3:", 0) == 0;
          if (is_dpapi || is_plain_v3) {
            if (acl_needs_hardening || !is_dpapi) {
              WindowsSecuritySnapshot strict{};
              strict.is_directory = false;
              strict.is_reparse_point = false;
              strict.number_of_links = 1;
              strict.owner = WindowsOwnerKind::kCurrentUser;
              strict.has_dacl = true;
              strict.dacl_protected = true;
              strict.aces = {{WindowsAceType::kAccessAllowed,
                              WindowsTrusteeKind::kCurrentUser,
                              kWindowsFileAllAccess, 0}};
              store["secure_cache_v3.enc"] = {
                  strict, is_dpapi ? raw : ("DPAPI:" + raw)};
              store.erase("secure_cache_v2.enc");
              store.erase("secure_cache.enc");
              hardened_rewritten = true;
            }
            return true;
          }
        }
        if (HasAnyExistingCacheFile(cache_dir, stat_fn)) {
          throw CacheDataError(
              "Existing Windows credential cache is corrupted or cannot be decrypted; existing data was kept");
        }
        return false;
      } catch (const std::exception& e) {
        failure_kind = ClassifyCredentialLoadException(e);
        failure_summary = FormatCredentialLoadFailureSummary(e);
        return false;
      }
    };

    // 4a. Valid v1.7.13-39 upgrade: reads legacy v3, hardens in place, removes v2/v1.
    std::unordered_map<std::string, VirtualFile> legacy_store;
    const std::string secret_marker = "987654321@SuperSecretPwd";
    legacy_store["secure_cache_v3.enc"] = {make_legacy_inherited_file(),
                                           "V3:" + secret_marker};
    legacy_store["secure_cache_v2.enc"] = {make_legacy_inherited_file(),
                                           "V2:" + secret_marker};
    legacy_store["secure_cache.enc"] = {make_legacy_inherited_file(),
                                        "V1:" + secret_marker};
    bool rewritten = false;
    CredentialLoadFailureKind kind = CredentialLoadFailureKind::kOther;
    std::string summary;
    ok &= Expect(run_upgrade(legacy_store, parent, rewritten, kind, summary) &&
                     rewritten,
                 "legacy v3 in protected parent must load and trigger atomic hardening rewrite");
    ok &= Expect(legacy_store.count("secure_cache_v3.enc") == 1 &&
                     legacy_store.count("secure_cache_v2.enc") == 0 &&
                     legacy_store.count("secure_cache.enc") == 0,
                 "hardening rewrite must preserve v3 and clean up legacy v2/v1 files");
    const auto post_eval = EvaluateWindowsPrivatePathPolicy(
        legacy_store["secure_cache_v3.enc"].security, false);
    ok &= Expect(post_eval.verdict ==
                         WindowsPrivatePathVerdict::kStrictCurrentUser &&
                     !post_eval.needs_hardening(),
                 "rewritten v3 file must satisfy strict current-user + SE_DACL_PROTECTED policy");

    // Subsequent launch does not re-trigger hardening.
    bool second_rewrite = true;
    ok &= Expect(
        run_upgrade(legacy_store, parent, second_rewrite, kind, summary) &&
            !second_rewrite,
        "subsequent load after hardening must pass strictly without rewriting again");

    // 4b. Unprotected parent: strictly rejected with kPermissionOrOwnership,
    //     original files preserved untouched (never treated as missing).
    std::unordered_map<std::string, VirtualFile> bad_parent_store;
    bad_parent_store["secure_cache_v3.enc"] = {make_legacy_inherited_file(),
                                               "V3:" + secret_marker};
    auto unprotected_parent = parent;
    unprotected_parent.dacl_protected = false;
    ok &= Expect(!run_upgrade(bad_parent_store, unprotected_parent, rewritten,
                              kind, summary) &&
                     !rewritten &&
                     kind == CredentialLoadFailureKind::kPermissionOrOwnership &&
                     summary.find("permission_or_ownership_rejected") !=
                         std::string::npos &&
                     summary.find(secret_marker) == std::string::npos,
                 "unprotected parent must fail with permission_or_ownership_rejected without leaking secrets");
    ok &= Expect(bad_parent_store.count("secure_cache_v3.enc") == 1 &&
                     bad_parent_store["secure_cache_v3.enc"].payload ==
                         "V3:" + secret_marker,
                 "rejected legacy cache file must remain intact and never be overwritten");

    // 4c. Corrupted ciphertext/payload produces distinct kCacheDataCorrupted
    //     classification separate from ACL/ownership denial, without leaking secrets.
    std::unordered_map<std::string, VirtualFile> corrupt_store;
    auto strict_security = make_legacy_inherited_file();
    strict_security.owner = WindowsOwnerKind::kCurrentUser;
    strict_security.dacl_protected = true;
    strict_security.aces[0].flags = 0;
    corrupt_store["secure_cache_v3.enc"] = {strict_security,
                                            "CORRUPT:" + secret_marker};
    CredentialLoadFailureKind corrupt_kind = CredentialLoadFailureKind::kOther;
    std::string corrupt_summary;
    ok &= Expect(!run_upgrade(corrupt_store, parent, rewritten, corrupt_kind,
                              corrupt_summary) &&
                     corrupt_kind ==
                         CredentialLoadFailureKind::kCacheDataCorrupted &&
                     corrupt_kind != kind &&
                     corrupt_summary.find("cache_data_corrupted") !=
                         std::string::npos &&
                     corrupt_summary.find(secret_marker) == std::string::npos,
                 "corrupt cache payload must produce distinct cache_data_corrupted classification without leaking secrets");
  }

  // 5. Explicit error-classification diagnostics matrix across all categories.
  {
    const PrivateFileError perm_err(
        ErrorCategory::kPermissionOrOwnership,
        "private file security check rejected untrusted owner");
    const PrivateFileError reparse_err(
        ErrorCategory::kReparsePointOrType,
        "private path security check rejected reparse point or symlink");
    const PrivateFileError link_err(
        ErrorCategory::kHardLink,
        "private file security check rejected file with multiple hard links");
    const CacheDataError data_err(
        "Existing Windows credential cache is corrupted or cannot be decrypted");
    const std::system_error io_err(
        std::make_error_code(std::errc::permission_denied),
        "Cannot open private path");

    ok &= Expect(ClassifyCredentialLoadException(perm_err) ==
                         CredentialLoadFailureKind::kPermissionOrOwnership &&
                     ClassifyCredentialLoadException(reparse_err) ==
                         CredentialLoadFailureKind::kReparsePointOrType &&
                     ClassifyCredentialLoadException(link_err) ==
                         CredentialLoadFailureKind::kHardLink &&
                     ClassifyCredentialLoadException(data_err) ==
                         CredentialLoadFailureKind::kCacheDataCorrupted &&
                     ClassifyCredentialLoadException(io_err) ==
                         CredentialLoadFailureKind::kSystemIo,
                 "ClassifyCredentialLoadException must map every failure class distinctly");
    ok &= Expect(
        FormatCredentialLoadFailureSummary(perm_err).find(
            "[permission_or_ownership_rejected]:") == 0 &&
            FormatCredentialLoadFailureSummary(reparse_err).find(
                "[reparse_point_or_type_rejected]:") == 0 &&
            FormatCredentialLoadFailureSummary(link_err).find(
                "[hard_link_rejected]:") == 0 &&
            FormatCredentialLoadFailureSummary(data_err).find(
                "[cache_data_corrupted]:") == 0 &&
            FormatCredentialLoadFailureSummary(io_err).find(
                "[system_io_error]:") == 0,
        "FormatCredentialLoadFailureSummary must emit distinct machine-parseable category tags");
  }

  // 6. Real filesystem integration tests for private_file::Read / Write.
#if defined(_WIN32)
  {
    std::error_code ec;
    const fs::path root =
        fs::temp_directory_path() / "crossdeck-win-legacy-acl-test";
    fs::remove_all(root, ec);
    EnsureDirectory(root, true);
    const fs::path cache_dir = root / "cache";
    EnsureDirectory(cache_dir, true);

    // Retrieve current user SID string for real Win32 DACL construction.
    HANDLE raw_token = nullptr;
    ok &= Expect(
        OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &raw_token) != FALSE,
        "Windows test must open process token");
    std::unique_ptr<void, decltype(&CloseHandle)> token(raw_token, CloseHandle);
    DWORD token_size = 0;
    GetTokenInformation(token.get(), TokenUser, nullptr, 0, &token_size);
    std::vector<unsigned char> token_buf(token_size);
    ok &= Expect(GetTokenInformation(token.get(), TokenUser, token_buf.data(),
                                     token_size, &token_size) != FALSE,
                 "Windows test must query TokenUser");
    PSID user_sid = reinterpret_cast<TOKEN_USER*>(token_buf.data())->User.Sid;
    LPWSTR raw_sid_str = nullptr;
    ok &= Expect(ConvertSidToStringSidW(user_sid, &raw_sid_str) != FALSE,
                 "Windows test must format user SID");
    std::unique_ptr<void, decltype(&LocalFree)> sid_str_guard(raw_sid_str,
                                                              LocalFree);
    const std::wstring user_sid_str(raw_sid_str);

    // 6a. Hardlink rejection (nNumberOfLinks > 1).
    {
      const fs::path target = cache_dir / "hardlink_src.enc";
      const fs::path alias = cache_dir / "hardlink_alias.enc";
      Write(target, "single-link-payload");
      if (CreateHardLinkW(alias.c_str(), target.c_str(), nullptr) != FALSE) {
        bool threw_hardlink = false;
        try {
          (void)Read(target);
        } catch (const PrivateFileError& err) {
          threw_hardlink = (err.category() == ErrorCategory::kHardLink);
        }
        ok &= Expect(threw_hardlink,
                     "Windows real hardlink (nNumberOfLinks > 1) must be rejected with kHardLink");
        fs::remove(alias, ec);
      }
      fs::remove(target, ec);
    }

    // 6b. Shared Everyone ACE and NULL DACL rejection on real file.
    {
      const fs::path shared_file = cache_dir / "shared_ace.enc";
      Write(shared_file, "keep-me-intact");
      const std::wstring shared_sddl =
          L"D:P(A;;FA;;;" + user_sid_str + L")(A;;FR;;;WD)";
      PSECURITY_DESCRIPTOR raw_sd = nullptr;
      if (ConvertStringSecurityDescriptorToSecurityDescriptorW(
              shared_sddl.c_str(), SDDL_REVISION_1, &raw_sd, nullptr) != FALSE) {
        std::unique_ptr<void, decltype(&LocalFree)> sd_guard(raw_sd, LocalFree);
        BOOL present = FALSE;
        BOOL defaulted = FALSE;
        PACL dacl = nullptr;
        if (GetSecurityDescriptorDacl(raw_sd, &present, &dacl, &defaulted) !=
                FALSE &&
            present != FALSE) {
          std::wstring shared_path = shared_file.wstring();
          SetNamedSecurityInfoW(
              shared_path.data(), SE_FILE_OBJECT,
              DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION,
              nullptr, nullptr, dacl, nullptr);
          bool threw_perm = false;
          try {
            (void)Read(shared_file);
          } catch (const PrivateFileError& err) {
            threw_perm =
                (err.category() == ErrorCategory::kPermissionOrOwnership);
          }
          ok &= Expect(threw_perm && fs::exists(shared_file, ec),
                       "Windows file with Everyone ACE must be rejected with kPermissionOrOwnership and preserved");
        }
      }
      // Also test NULL DACL rejection.
      std::wstring shared_null_path = shared_file.wstring();
      if (SetNamedSecurityInfoW(
              shared_null_path.data(), SE_FILE_OBJECT,
              DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION,
              nullptr, nullptr, nullptr, nullptr) == ERROR_SUCCESS) {
        bool threw_null_dacl = false;
        try {
          (void)Read(shared_file);
        } catch (const PrivateFileError& err) {
          threw_null_dacl =
              (err.category() == ErrorCategory::kPermissionOrOwnership);
        }
        ok &= Expect(threw_null_dacl,
                     "Windows file with NULL DACL must be rejected with kPermissionOrOwnership");
      }
      fs::remove(shared_file, ec);
    }

    // 6c. Real Issue #5 legacy upgrade ACL test (when running elevated so
    //     SetNamedSecurityInfoW can assign BUILTIN\Administrators as owner).
    {
      BYTE admin_sid_buf[SECURITY_MAX_SID_SIZE]{};
      DWORD admin_sid_size = sizeof(admin_sid_buf);
      if (CreateWellKnownSid(WinBuiltinAdministratorsSid, nullptr, admin_sid_buf,
                             &admin_sid_size) != FALSE) {
        const fs::path v3_file = cache_dir / "secure_cache_v3.enc";
        const fs::path v2_file = cache_dir / "secure_cache_v2.enc";
        const fs::path v1_file = cache_dir / "secure_cache.enc";
        {
          std::ofstream f3(v3_file, std::ios::binary);
          f3 << "LEGACY-V3-DATA";
          std::ofstream f2(v2_file, std::ios::binary);
          f2 << "LEGACY-V2-DATA";
          std::ofstream f1(v1_file, std::ios::binary);
          f1 << "LEGACY-V1-DATA";
        }
        // Set Administrators owner + unprotected DACL inheriting protected
        // current-user parent ACE (reproducing v1.7.13-39 elevated _wfopen).
        ACL empty_acl{};
        InitializeAcl(&empty_acl, sizeof(empty_acl), ACL_REVISION);
        std::wstring v3_path_buf = v3_file.wstring();
        const DWORD set_err = SetNamedSecurityInfoW(
            v3_path_buf.data(), SE_FILE_OBJECT,
            OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION |
                UNPROTECTED_DACL_SECURITY_INFORMATION,
            admin_sid_buf, nullptr, &empty_acl, nullptr);
        if (set_err == ERROR_SUCCESS) {
          bool needs_hardening = false;
          const std::string loaded = Read(v3_file, &needs_hardening);
          ok &= Expect(loaded == "LEGACY-V3-DATA" && needs_hardening,
                       "Windows real legacy Administrators-owned inherited file in protected parent must read and flag needs_hardening");

          // Verify unprotected parent rejects the exact same legacy file even
          // when the file's own DACL only contains the current user's inherited ACE.
          const fs::path unprotected_dir = root / "unprotected_cache";
          fs::create_directories(unprotected_dir, ec);
          const fs::path bad_v3 = unprotected_dir / "secure_cache_v3.enc";
          {
            std::ofstream fb(bad_v3, std::ios::binary);
            fb << "UNPROTECTED-PARENT-DATA";
          }
          // root is protected current-user-only, so setting UNPROTECTED DACL on
          // unprotected_dir makes unprotected_dir inherit only current-user FA
          // while lacking SE_DACL_PROTECTED itself.
          std::wstring unprot_dir_buf = unprotected_dir.wstring();
          std::wstring bad_v3_buf = bad_v3.wstring();
          if (SetNamedSecurityInfoW(
                  unprot_dir_buf.data(), SE_FILE_OBJECT,
                  DACL_SECURITY_INFORMATION |
                      UNPROTECTED_DACL_SECURITY_INFORMATION,
                  nullptr, nullptr, &empty_acl, nullptr) == ERROR_SUCCESS &&
              SetNamedSecurityInfoW(
                  bad_v3_buf.data(), SE_FILE_OBJECT,
                  OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION |
                      UNPROTECTED_DACL_SECURITY_INFORMATION,
                  admin_sid_buf, nullptr, &empty_acl, nullptr) == ERROR_SUCCESS) {
            bool rejected_unprot = false;
            try {
              (void)Read(bad_v3);
            } catch (const PrivateFileError& err) {
              rejected_unprot =
                  (err.category() == ErrorCategory::kPermissionOrOwnership);
            }
            ok &= Expect(rejected_unprot && fs::exists(bad_v3, ec),
                         "Windows real legacy file in unprotected parent must be rejected with kPermissionOrOwnership");
          }

          // Now harden v3_file in place via private_file::Write and remove v2/v1.
          Write(v3_file, "HARDENED-V3-DATA");
          fs::remove(v2_file, ec);
          fs::remove(v1_file, ec);

          bool after_hardening = true;
          const std::string reloaded = Read(v3_file, &after_hardening);
          ok &= Expect(reloaded == "HARDENED-V3-DATA" && !after_hardening &&
                           !fs::exists(v2_file, ec) && !fs::exists(v1_file, ec),
                       "Windows hardened rewrite must clear needs_hardening and remove legacy v2/v1");

          // Inspect real Win32 security descriptor of rewritten v3_file.
          PSID new_owner = nullptr;
          PSECURITY_DESCRIPTOR new_sd = nullptr;
          if (GetNamedSecurityInfoW(
                  v3_file.c_str(), SE_FILE_OBJECT,
                  OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION,
                  &new_owner, nullptr, nullptr, nullptr,
                  &new_sd) == ERROR_SUCCESS &&
              new_sd != nullptr) {
            std::unique_ptr<void, decltype(&LocalFree)> new_sd_guard(new_sd,
                                                                     LocalFree);
            SECURITY_DESCRIPTOR_CONTROL ctrl{};
            DWORD rev = 0;
            const bool ctrl_ok =
                GetSecurityDescriptorControl(new_sd, &ctrl, &rev) != FALSE;
            ok &= Expect(new_owner != nullptr &&
                             EqualSid(new_owner, user_sid) != FALSE && ctrl_ok &&
                             (ctrl & SE_DACL_PROTECTED) != 0,
                         "Windows hardened v3 file must be owned by current user with SE_DACL_PROTECTED");
          } else {
            ok &= Expect(false, "GetNamedSecurityInfoW must succeed on hardened v3 file");
          }
        }
      }
    }

    fs::remove_all(root, ec);
  }
#else
  {
    std::error_code ec;
    const fs::path root =
        fs::temp_directory_path() / "crossdeck-posix-private-file-diag-test";
    fs::remove_all(root, ec);
    EnsureDirectory(root, true);

    const fs::path good_file = root / "secure_cache_v3.enc";
    Write(good_file, "posix-strict-data");
    bool needs_hardening = true;
    ok &= Expect(Read(good_file, &needs_hardening) == "posix-strict-data" &&
                     !needs_hardening,
                 "POSIX private_file Write/Read roundtrip must succeed with needs_hardening=false");

    // Permissive mode 0644 -> kPermissionOrOwnership.
    ok &= Expect(chmod(good_file.c_str(), 0644) == 0, "chmod 0644 for test");
    bool caught_perm = false;
    try {
      (void)Read(good_file);
    } catch (const PrivateFileError& err) {
      caught_perm =
          (err.category() == ErrorCategory::kPermissionOrOwnership &&
           ClassifyCredentialLoadException(err) ==
               CredentialLoadFailureKind::kPermissionOrOwnership);
    }
    ok &= Expect(caught_perm,
                 "POSIX 0644 private file must throw PrivateFileError(kPermissionOrOwnership)");

    // Symlink -> kReparsePointOrType.
    const fs::path link_file = root / "symlink_cache.enc";
    fs::create_symlink(good_file, link_file, ec);
    bool caught_symlink = false;
    try {
      (void)Read(link_file);
    } catch (const PrivateFileError& err) {
      caught_symlink =
          (err.category() == ErrorCategory::kReparsePointOrType &&
           ClassifyCredentialLoadException(err) ==
               CredentialLoadFailureKind::kReparsePointOrType);
    }
    ok &= Expect(caught_symlink,
                 "POSIX symlink private file must throw PrivateFileError(kReparsePointOrType)");

    fs::remove_all(root, ec);
  }
#endif

  return ok;
}

bool TestUx3QualityPresetsAndPrivacyControlState() {
  using namespace crossdesk;
  bool ok = true;

  // 1. VideoQualityPreset removes LowBandwidth (4) and migrates it to SmartBalanced (0)
  //    with MaintainResolution (1) while keeping Custom == 5.
  {
    ok &= Expect(NormalizeVideoQualityPreset(kLegacyLowBandwidthPresetValue) ==
                     VideoQualityPreset::SmartBalanced &&
                 NormalizeVideoQualityPreset(0) == VideoQualityPreset::SmartBalanced &&
                 NormalizeVideoQualityPreset(1) == VideoQualityPreset::OfficeText &&
                 NormalizeVideoQualityPreset(2) == VideoQualityPreset::CinemaOriginal &&
                 NormalizeVideoQualityPreset(3) == VideoQualityPreset::Esports &&
                 NormalizeVideoQualityPreset(5) == VideoQualityPreset::Custom &&
                 static_cast<int>(VideoQualityPreset::Custom) == 5,
                 "legacy LowBandwidth(4) must map to SmartBalanced while preserving Custom(5)");

    VideoQualityPresetContext ctx{};
    ctx.extended_quality_supported = true;
    ctx.true_color_444_supported = false;
    const auto migrated = ResolveVideoQualityPreset(
        NormalizeVideoQualityPreset(kLegacyLowBandwidthPresetValue), ctx);
    ok &= Expect(migrated.quality == 2 && migrated.frame_rate_index == 1 &&
                     migrated.adaptation_policy == 1 && !migrated.prefer_true_color_444,
                 "resolved legacy LowBandwidth(4) must produce SmartBalanced + MaintainResolution(1)");

    ok &= Expect(InferVideoQualityPreset(2, 1, 1, false, false, 1, ctx) ==
                     VideoQualityPreset::SmartBalanced &&
                 InferVideoQualityPreset(0, 0, 2, false, false, 0, ctx) ==
                     VideoQualityPreset::Custom,
                 "old low-bandwidth tuple {0,30fps,balanced} must no longer infer LowBandwidth");
  }

  // 2. PrivacyControlState (3A): no 5s heartbeat timeout grey-out; stale heartbeat
  //    triggers silent needs_query while preserving confirmed On state; explicit
  //    host unsupported/failed or command timeout still marks unsupported.
  {
    PrivacyStatus on_status{};
    on_status.state = PrivacyState::on;
    on_status.supported = true;
    on_status.overlay_active = true;
    on_status.remote_paused = false;

    auto st = GetPrivacyControlState(on_status, /*received=*/true,
                                     /*command_pending=*/false,
                                     /*status_age_ms=*/2000, /*command_age_ms=*/0);
    ok &= Expect(st.enabled && st.active && st.can_lock && !st.unsupported && !st.needs_query,
                 "fresh on privacy status must stay enabled without query");

    // 3.5s, 6s, and 15s without heartbeat: keep confirmed enabled state and request silent query.
    for (uint64_t age : {3500ull, 6000ull, 15000ull}) {
      st = GetPrivacyControlState(on_status, true, false, age, 0);
      ok &= Expect(st.enabled && st.active && st.can_lock && !st.unsupported && st.needs_query,
                   "stale privacy heartbeat must keep confirmed state and set needs_query instead of marking unsupported");
    }

    // Explicit host unsupported -> unsupported=true, can_lock=false.
    PrivacyStatus unsup{};
    unsup.state = PrivacyState::unsupported;
    unsup.supported = false;
    st = GetPrivacyControlState(unsup, true, false, 100, 0);
    ok &= Expect(st.unsupported && !st.can_lock && !st.enabled,
                 "explicit host unsupported status must disable privacy control");

    // Explicit host failure -> unsupported=true, can_lock=false.
    PrivacyStatus failed{};
    failed.state = PrivacyState::failed;
    failed.supported = true;
    st = GetPrivacyControlState(failed, true, false, 100, 0);
    ok &= Expect(st.unsupported && !st.can_lock && !st.enabled,
                 "explicit host failure must mark privacy control unsupported");

    // Command timeout (>15s while command_pending) -> unsupported=true.
    st = GetPrivacyControlState(on_status, true, true, 100, kPrivacyCommandTimeoutMs + 1);
    ok &= Expect(st.unsupported, "command timeout must still surface unsupported");

    // Initial state without received status requests silent query without greying out.
    PrivacyStatus empty{};
    st = GetPrivacyControlState(empty, false, false, 0, 0);
    ok &= Expect(!st.unsupported && st.needs_query,
                 "initial unreceived privacy state must trigger query without false unsupported");
  }

  return ok;
}

bool TestCredentialCacheCodecAndSharedIdentityFlow() {
  using namespace crossdesk::credential_cache;
  bool ok = true;

  auto make_v3 = [](const char* client_id, unsigned char key_seed,
                    unsigned char iv_seed) {
    CacheV3 cache{};
    cache.magic = kMagic;
    cache.version = kVersion;
    const size_t id_len = std::strlen(client_id);
    const size_t copy_len =
        id_len < (sizeof(cache.base.client_id_with_password) - 1)
            ? id_len
            : (sizeof(cache.base.client_id_with_password) - 1);
    std::memcpy(cache.base.client_id_with_password, client_id, copy_len);
    for (size_t i = 0; i < sizeof(cache.base.key); ++i) {
      cache.base.key[i] = static_cast<unsigned char>(key_seed + i);
      cache.base.iv[i] = static_cast<unsigned char>(iv_seed + i);
    }
    cache.checksum = Checksum(&cache, offsetof(CacheV3, checksum));
    return cache;
  };

  auto mock_protect = [](const void* data, size_t size,
                         std::string& ciphertext) -> bool {
    const auto* src = static_cast<const unsigned char*>(data);
    ciphertext.resize(size + 4);
    ciphertext[0] = 'M';
    ciphertext[1] = 'O';
    ciphertext[2] = 'C';
    ciphertext[3] = 'K';
    for (size_t i = 0; i < size; ++i) {
      ciphertext[4 + i] = static_cast<char>(src[i] ^ static_cast<unsigned char>(0xA5u + (i & 0x1Fu)));
    }
    return true;
  };

  auto mock_unprotect = [](const void* cipher, size_t cipher_size,
                           std::string& plaintext) -> bool {
    if (cipher_size < 4 || std::memcmp(cipher, "MOCK", 4) != 0) {
      return false;
    }
    const auto* src = static_cast<const unsigned char*>(cipher) + 4;
    const size_t plain_size = cipher_size - 4;
    plaintext.resize(plain_size);
    for (size_t i = 0; i < plain_size; ++i) {
      plaintext[i] = static_cast<char>(src[i] ^ static_cast<unsigned char>(0xA5u + (i & 0x1Fu)));
    }
    return true;
  };

  auto unavailable_protect = [](const void*, size_t, std::string&) -> bool {
    return false;
  };

  // 1. CDDPAPI1 wrap/unwrap roundtrip for CacheV3, CacheV2, and CacheV1.
  {
    const CacheV3 v3 = make_v3("123456789@abc123", 0x10u, 0x80u);
    std::string encoded;
    ok &= Expect(EncodeProtectedPayload(&v3, sizeof(v3), encoded, mock_protect),
                 "EncodeProtectedPayload must succeed for CacheV3");
    ok &= Expect(HasDpapiMagicPrefix(encoded) &&
                     encoded.size() > kDpapiCacheMagicSize + sizeof(v3),
                 "encoded payload must carry CDDPAPI1 magic prefix");
    ok &= Expect(encoded.find("123456789@abc123") == std::string::npos,
                 "protected payload must not contain plaintext device credentials");

    CacheV3 decoded{};
    bool was_dpapi = false;
    const char* reason = "stale";
    ok &= Expect(DecodePayloadExact(encoded, &decoded, sizeof(decoded),
                                    &was_dpapi, &reason, mock_unprotect) &&
                     was_dpapi && reason == nullptr && Valid(decoded) &&
                     std::memcmp(&decoded, &v3, sizeof(v3)) == 0,
                 "DecodePayloadExact must roundtrip CDDPAPI1 CacheV3");

    CacheV2 v2 = v3.base;
    std::string encoded_v2;
    CacheV2 decoded_v2{};
    ok &= Expect(EncodeProtectedPayload(&v2, sizeof(v2), encoded_v2, mock_protect) &&
                     DecodePayloadExact(encoded_v2, &decoded_v2, sizeof(decoded_v2),
                                        &was_dpapi, &reason, mock_unprotect) &&
                     was_dpapi && std::memcmp(&decoded_v2, &v2, sizeof(v2)) == 0,
                 "DecodePayloadExact must roundtrip CDDPAPI1 CacheV2");

    CacheV1 v1{};
    const char* v1_id = "987654321@xyz789";
    std::memcpy(v1.client_id_with_password, v1_id, std::strlen(v1_id));
    std::memcpy(v1.key, v3.base.key, sizeof(v1.key));
    std::memcpy(v1.iv, v3.base.iv, sizeof(v1.iv));
    std::string encoded_v1;
    CacheV1 decoded_v1{};
    ok &= Expect(EncodeProtectedPayload(&v1, sizeof(v1), encoded_v1, mock_protect) &&
                     DecodePayloadExact(encoded_v1, &decoded_v1, sizeof(decoded_v1),
                                        &was_dpapi, &reason, mock_unprotect) &&
                     was_dpapi && std::memcmp(&decoded_v1, &v1, sizeof(v1)) == 0,
                 "DecodePayloadExact must roundtrip CDDPAPI1 CacheV1");
  }

  // 2. Legacy raw plaintext fallback (without invoking unprotect_fn).
  {
    const CacheV3 legacy_v3 = make_v3("555666777@legacy", 0x22u, 0x99u);
    const std::string raw(reinterpret_cast<const char*>(&legacy_v3), sizeof(legacy_v3));
    bool unprotect_called = false;
    bool was_dpapi = true;
    const char* reason = "stale";
    CacheV3 decoded{};
    ok &= Expect(!HasDpapiMagicPrefix(raw) &&
                     DecodePayloadExact(raw, &decoded, sizeof(decoded), &was_dpapi, &reason,
                                        [&](const void*, size_t, std::string&) {
                                          unprotect_called = true;
                                          return false;
                                        }) &&
                     !was_dpapi && !unprotect_called && reason == nullptr &&
                     Valid(decoded) && std::memcmp(&decoded, &legacy_v3, sizeof(legacy_v3)) == 0,
                 "legacy raw plaintext CacheV3 must decode without calling DPAPI unprotect");
  }

  // 3. Reject truncated CDDPAPI1 header, corrupt ciphertext, size mismatch, and bad raw size.
  {
    const std::string truncated_magic(kDpapiCacheMagic, kDpapiCacheMagicSize);
    bool unprotect_called = false;
    bool was_dpapi = false;
    const char* reason = nullptr;
    CacheV3 decoded{};
    ok &= Expect(!DecodePayloadExact(truncated_magic, &decoded, sizeof(decoded),
                                     &was_dpapi, &reason,
                                     [&](const void*, size_t, std::string&) {
                                       unprotect_called = true;
                                       return true;
                                     }) &&
                     was_dpapi && !unprotect_called &&
                     reason != nullptr &&
                     std::string_view(reason) == "truncated DPAPI cache payload",
                 "truncated 8-byte CDDPAPI1 header must be rejected without calling unprotect");

    const CacheV3 v3 = make_v3("111222333@pass00", 0x31u, 0x42u);
    std::string corrupt;
    ok &= Expect(EncodeProtectedPayload(&v3, sizeof(v3), corrupt, mock_protect),
                 "encode valid payload before corrupting");
    corrupt[kDpapiCacheMagicSize] ^= 0xFF;  // Break MOCK header so unprotect fails.
    CacheV3 sentinel{};
    std::memset(&sentinel, 0x5A, sizeof(sentinel));
    CacheV3 out = sentinel;
    ok &= Expect(!DecodePayloadExact(corrupt, &out, sizeof(out), &was_dpapi, &reason,
                                     mock_unprotect) &&
                     was_dpapi && reason != nullptr &&
                     std::string_view(reason) == "DPAPI decryption failed" &&
                     std::memcmp(&out, &sentinel, sizeof(out)) == 0,
                 "corrupt CDDPAPI1 ciphertext must fail decryption and leave output untouched");

    // Decrypted size mismatch (CacheV2 wrapped inside CDDPAPI1, decoded as CacheV3).
    std::string wrong_type;
    ok &= Expect(EncodeProtectedPayload(&v3.base, sizeof(v3.base), wrong_type, mock_protect) &&
                     !DecodePayloadExact(wrong_type, &decoded, sizeof(decoded),
                                         &was_dpapi, &reason, mock_unprotect) &&
                     was_dpapi && reason != nullptr &&
                     std::string_view(reason) == "decrypted cache payload size mismatch",
                 "CDDPAPI1 payload with mismatched decrypted size must be rejected");

    // Raw non-DPAPI payload of unexpected length.
    ok &= Expect(!DecodePayloadExact("too-short", &decoded, sizeof(decoded),
                                     &was_dpapi, &reason, mock_unprotect) &&
                     !was_dpapi && reason != nullptr &&
                     std::string_view(reason) == "unexpected cache payload size",
                 "unexpected raw plaintext size must be rejected");
  }

  // 4. EncodePayloadWithFallback: DPAPI available vs SYSTEM/no-profile fallback.
  {
    const CacheV3 v3 = make_v3("222333444@sys001", 0x55u, 0xAAu);
    std::string fallback_payload;
    bool used_dpapi = true;
    ok &= Expect(EncodePayloadWithFallback(&v3, sizeof(v3), fallback_payload,
                                           &used_dpapi, unavailable_protect) &&
                     !used_dpapi && !HasDpapiMagicPrefix(fallback_payload) &&
                     fallback_payload.size() == sizeof(v3),
                 "EncodePayloadWithFallback must fall back to raw plaintext when protect fails");

    CacheV3 decoded{};
    bool was_dpapi = true;
    ok &= Expect(DecodePayloadExact(fallback_payload, &decoded, sizeof(decoded),
                                    &was_dpapi, nullptr, mock_unprotect) &&
                     !was_dpapi && Valid(decoded) &&
                     std::memcmp(&decoded, &v3, sizeof(v3)) == 0,
                 "fallback raw plaintext payload must decode cleanly via DecodePayloadExact");
  }

  // 5. ScopedCleanse and ScopedStringCleanse zero sensitive memory on normal & exception exits.
  {
    CacheV3 sensitive = make_v3("999888777@secret", 0x77u, 0x88u);
    try {
      ScopedCleanse<CacheV3> guard(sensitive);
      throw std::runtime_error("forced unwind");
    } catch (const std::runtime_error&) {
    }
    const auto* raw_bytes = reinterpret_cast<const unsigned char*>(&sensitive);
    bool all_zero = true;
    for (size_t i = 0; i < sizeof(sensitive); ++i) {
      if (raw_bytes[i] != 0) {
        all_zero = false;
        break;
      }
    }
    ok &= Expect(all_zero, "ScopedCleanse must zero CacheV3 bytes even across exceptions");

    unsigned char raw_key[32]{};
    std::memset(raw_key, 0x5Au, sizeof(raw_key));
    SecureCleanse(raw_key, sizeof(raw_key));
    bool key_zeroed = true;
    for (unsigned char byte : raw_key) {
      if (byte != 0) {
        key_zeroed = false;
        break;
      }
    }
    ok &= Expect(key_zeroed, "SecureCleanse must zero every byte of a raw buffer");

    std::string secret(64, 'S');
    try {
      ScopedStringCleanse guard(secret);
      throw std::runtime_error("forced unwind");
    } catch (const std::runtime_error&) {
    }
    ok &= Expect(secret.empty(),
                 "ScopedStringCleanse must cleanse and clear std::string across exceptions");
  }

  // 6. ExtractLocalCipherFromPayload + simulated SerializeSnapshot / PreserveLocalCipher / Import.
  {
    const CacheV3 initial = make_v3("444555666@host99", 0x11u, 0x61u);
    std::string on_disk_v3;
    bool used_dpapi = false;
    ok &= Expect(EncodePayloadWithFallback(&initial, sizeof(initial), on_disk_v3,
                                           &used_dpapi, mock_protect) && used_dpapi,
                 "initial save must DPAPI-wrap secure_cache_v3.enc");

    // 6a. SerializeSnapshot: unwrap CDDPAPI1, validate, strip local key/iv.
    CacheV3 snapshot_cache{};
    bool was_dpapi = false;
    ok &= Expect(DecodePayloadExact(on_disk_v3, &snapshot_cache, sizeof(snapshot_cache),
                                    &was_dpapi, nullptr, mock_unprotect) &&
                     was_dpapi && Valid(snapshot_cache),
                 "SerializeSnapshot must unwrap CDDPAPI1 secure_cache_v3.enc before ValidateCache");
    std::memset(snapshot_cache.base.key, 0, sizeof(snapshot_cache.base.key));
    std::memset(snapshot_cache.base.iv, 0, sizeof(snapshot_cache.base.iv));
    snapshot_cache.checksum = Checksum(&snapshot_cache, offsetof(CacheV3, checksum));
    ok &= Expect(Valid(snapshot_cache), "stripped snapshot CacheV3 must have valid checksum");

    // 6b. PreserveLocalCipher + Import (GUI): extract key/iv from DPAPI v3, write DPAPI v3, drop v2/v1.
    std::unordered_map<std::string, std::string> gui_store;
    gui_store["secure_cache_v3.enc"] = on_disk_v3;
    gui_store["secure_cache_v2.enc"] = std::string(reinterpret_cast<const char*>(&initial.base), sizeof(initial.base));
    gui_store["secure_cache.enc"] = "obsolete-v1";

    CacheV3 imported = snapshot_cache;
    const char* extract_error = nullptr;
    ok &= Expect(ExtractLocalCipherFromPayload("secure_cache_v3.enc",
                                               gui_store["secure_cache_v3.enc"],
                                               imported.base.key, imported.base.iv,
                                               &extract_error, mock_unprotect) &&
                     extract_error == nullptr &&
                     std::memcmp(imported.base.key, initial.base.key, sizeof(initial.base.key)) == 0 &&
                     std::memcmp(imported.base.iv, initial.base.iv, sizeof(initial.base.iv)) == 0,
                 "PreserveLocalCipher must recover local key/iv from CDDPAPI1 secure_cache_v3.enc");
    imported.checksum = Checksum(&imported, offsetof(CacheV3, checksum));

    std::string rewritten_v3;
    ok &= Expect(EncodePayloadWithFallback(&imported, sizeof(imported), rewritten_v3,
                                           &used_dpapi, mock_protect) &&
                     used_dpapi && HasDpapiMagicPrefix(rewritten_v3),
                 "Import must re-write secure_cache_v3.enc with CDDPAPI1 protection");
    gui_store["secure_cache_v3.enc"] = rewritten_v3;
    gui_store.erase("secure_cache_v2.enc");
    gui_store.erase("secure_cache.enc");

    // 6c. Subsequent Publish (SerializeSnapshot) succeeds and v2/v1 remain absent.
    CacheV3 published{};
    ok &= Expect(gui_store.count("secure_cache_v2.enc") == 0 &&
                     gui_store.count("secure_cache.enc") == 0 &&
                     DecodePayloadExact(gui_store["secure_cache_v3.enc"], &published,
                                        sizeof(published), &was_dpapi, nullptr, mock_unprotect) &&
                     was_dpapi && Valid(published) &&
                     std::strcmp(published.base.client_id_with_password, "444555666@host99") == 0,
                 "Publish after Import must unwrap CDDPAPI1 v3 with no legacy plaintext revival");

    // 6d. ExtractLocalCipherFromPayload also supports v2 and v1 (both DPAPI and plaintext)
    //     and rejects corrupted v3 checksum or undecryptable CDDPAPI1 without clobbering output.
    unsigned char key_out[16]{};
    unsigned char iv_out[16]{};
    CacheV3 bad_checksum = initial;
    bad_checksum.checksum ^= 0x1u;
    std::string bad_checksum_dpapi;
    ok &= Expect(EncodeProtectedPayload(&bad_checksum, sizeof(bad_checksum),
                                        bad_checksum_dpapi, mock_protect) &&
                     !ExtractLocalCipherFromPayload("secure_cache_v3.enc", bad_checksum_dpapi,
                                                    key_out, iv_out, &extract_error, mock_unprotect) &&
                     extract_error != nullptr &&
                     std::string_view(extract_error) == "invalid v3 cache checksum",
                 "ExtractLocalCipherFromPayload must reject v3 cache with bad checksum");

    const std::string raw_v2(reinterpret_cast<const char*>(&initial.base), sizeof(initial.base));
    ok &= Expect(ExtractLocalCipherFromPayload("secure_cache_v2.enc", raw_v2,
                                               key_out, iv_out, &extract_error, mock_unprotect) &&
                     std::memcmp(key_out, initial.base.key, sizeof(key_out)) == 0 &&
                     std::memcmp(iv_out, initial.base.iv, sizeof(iv_out)) == 0,
                 "ExtractLocalCipherFromPayload must support legacy plaintext v2");

    CacheV1 v1{};
    std::memcpy(v1.key, initial.base.key, sizeof(v1.key));
    std::memcpy(v1.iv, initial.base.iv, sizeof(v1.iv));
    std::string dpapi_v1;
    std::memset(key_out, 0, sizeof(key_out));
    std::memset(iv_out, 0, sizeof(iv_out));
    ok &= Expect(EncodeProtectedPayload(&v1, sizeof(v1), dpapi_v1, mock_protect) &&
                     ExtractLocalCipherFromPayload("secure_cache.enc", dpapi_v1,
                                                   key_out, iv_out, &extract_error, mock_unprotect) &&
                     std::memcmp(key_out, initial.base.key, sizeof(key_out)) == 0 &&
                     std::memcmp(iv_out, initial.base.iv, sizeof(iv_out)) == 0,
                 "ExtractLocalCipherFromPayload must support DPAPI-wrapped v1");
  }

#if defined(_WIN32)
  // 7. Real Win32 DPAPI (CryptProtectData / CryptUnprotectData) roundtrip.
  {
    const CacheV3 real_v3 = make_v3("777888999@win001", 0x33u, 0x93u);
    std::string dpapi_blob;
    bool used_dpapi = false;
    ok &= Expect(EncodeWindowsPayloadWithFallback(&real_v3, sizeof(real_v3),
                                                  dpapi_blob, &used_dpapi) &&
                     used_dpapi && HasDpapiMagicPrefix(dpapi_blob),
                 "real Win32 CryptProtectData must wrap CacheV3 with CDDPAPI1 prefix");

    CacheV3 decoded{};
    bool was_dpapi = false;
    const char* decode_error = nullptr;
    ok &= Expect(DecodeWindowsPayloadExact(dpapi_blob, &decoded, sizeof(decoded),
                                           &was_dpapi, &decode_error) &&
                     was_dpapi && decode_error == nullptr && Valid(decoded) &&
                     std::memcmp(&decoded, &real_v3, sizeof(real_v3)) == 0,
                 "real Win32 CryptUnprotectData must recover exact CacheV3");

    unsigned char key_out[16]{};
    unsigned char iv_out[16]{};
    ok &= Expect(ExtractLocalCipherFromWindowsPayload("secure_cache_v3.enc", dpapi_blob,
                                                      key_out, iv_out, &decode_error) &&
                     std::memcmp(key_out, real_v3.base.key, sizeof(key_out)) == 0 &&
                     std::memcmp(iv_out, real_v3.base.iv, sizeof(iv_out)) == 0,
                 "real Win32 ExtractLocalCipherFromWindowsPayload must recover local key/iv");

    // Flip a ciphertext byte and verify real DPAPI rejects tampering.
    std::string tampered = dpapi_blob;
    tampered.back() ^= 0xFF;
    ok &= Expect(!DecodeWindowsPayloadExact(tampered, &decoded, sizeof(decoded),
                                            &was_dpapi, &decode_error) &&
                     was_dpapi && decode_error != nullptr,
                 "real Win32 DPAPI must reject tampered CDDPAPI1 ciphertext");

    // Raw legacy plaintext must still decode cleanly via DecodeWindowsPayloadExact.
    const std::string legacy_raw(reinterpret_cast<const char*>(&real_v3), sizeof(real_v3));
    CacheV3 legacy_decoded{};
    ok &= Expect(DecodeWindowsPayloadExact(legacy_raw, &legacy_decoded,
                                           sizeof(legacy_decoded), &was_dpapi, &decode_error) &&
                     !was_dpapi && Valid(legacy_decoded) &&
                     std::memcmp(&legacy_decoded, &real_v3, sizeof(real_v3)) == 0,
                 "real Win32 DecodeWindowsPayloadExact must accept legacy raw plaintext CacheV3");
  }
#endif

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
  ok &= TestWindowsCredentialCacheAndMissingPathStatus();
  ok &= TestWindowsPrivateFileLegacyAclPolicyAndDiagnostics();
  ok &= TestUx3QualityPresetsAndPrivacyControlState();
  ok &= TestCredentialCacheCodecAndSharedIdentityFlow();
#if !defined(_WIN32)
  ok &= TestMacOsVaultHardeningAndIssue5Recovery();
#endif
  if (ok) {
    std::cout << "PASS: desktop security hardening tests\n";
  }
  return ok ? 0 : 1;
}
