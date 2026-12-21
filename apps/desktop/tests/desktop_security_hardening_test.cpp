#include <bounded_json.h>
#include <file_transfer_core.h>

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
#include "runtime/device_login.h"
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

}  // namespace

int main() {
  bool ok = true;
  ok &= TestFileTransferHardening();
  ok &= TestDesktopLaunchGate();
  ok &= TestDeviceLoginPasswordChallengeHardening();
  ok &= TestPreAuthLargeNestedJson();
  if (ok) {
    std::cout << "PASS: desktop security hardening tests\n";
  }
  return ok ? 0 : 1;
}
