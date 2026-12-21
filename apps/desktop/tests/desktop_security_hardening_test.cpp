#include <bounded_json.h>
#include <file_transfer_core.h>
#include <port_forward_protocol.h>

#include <cassert>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

#include "common/desktop_automation.h"
#include "features/devices/port_forward_ssh_launcher.h"
#include "runtime/device_login.h"
#include "runtime/port_forward_runtime.h"
#include "runtime/trusted_devices.h"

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

}  // namespace crossdesk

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

}  // namespace

int main() {
  bool ok = true;
  ok &= TestFileTransferHardening();
  ok &= TestDesktopLaunchGate();
  ok &= TestDeviceLoginPasswordChallengeHardening();
  ok &= TestPreAuthLargeNestedJson();
  ok &= TestPortForwardSshLauncherHardening();
  ok &= TestPortForwardPolicyAndAuditSanitization();
  if (ok) {
    std::cout << "PASS: desktop security hardening tests\n";
  }
  return ok ? 0 : 1;
}
