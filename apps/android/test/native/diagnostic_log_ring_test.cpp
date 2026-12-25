#include "diagnostic_log_ring.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#if !defined(_WIN32)
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace {

int g_failures = 0;

#define EXPECT_TRUE(cond)                                                    \
  do {                                                                       \
    if (!(cond)) {                                                           \
      std::fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, #cond); \
      ++g_failures;                                                          \
    }                                                                        \
  } while (0)

#define EXPECT_EQ(a, b)                                                   \
  do {                                                                    \
    const auto _a = (a);                                                  \
    const auto _b = (b);                                                  \
    if (!(_a == _b)) {                                                    \
      std::fprintf(stderr, "FAIL [%s:%d]: %s != %s\n", __FILE__, __LINE__, \
                   #a, #b);                                               \
      ++g_failures;                                                       \
    }                                                                     \
  } while (0)

void TestCredentialRedaction() {
  using crossdesk::android_controller::RedactDiagnosticMessage;

  // Key-value secrets (query, logfmt, JSON, SDP, HTTP Authorization).
  {
    const std::string s = RedactDiagnosticMessage(
        "login password=MySecret123 pwd:abc999 token=tok_xyz789 "
        "secret=\"top_secret\" pin=482910 turn_password=turn_pw_88 "
        "Authorization: Bearer eyJhbGciOiJIUzI1NiJ9.payload.sig "
        "Proxy-Authorization: Basic dXNlcjpwYXNz "
        "a=ice-pwd:AbCdEfGh1234567890 "
        "{\"password\":\"json_pw\",\"pin_code\":\"9988\",\"api_key\":\"k123\"}");
    EXPECT_TRUE(s.find("MySecret123") == std::string::npos);
    EXPECT_TRUE(s.find("abc999") == std::string::npos);
    EXPECT_TRUE(s.find("tok_xyz789") == std::string::npos);
    EXPECT_TRUE(s.find("top_secret") == std::string::npos);
    EXPECT_TRUE(s.find("482910") == std::string::npos);
    EXPECT_TRUE(s.find("turn_pw_88") == std::string::npos);
    EXPECT_TRUE(s.find("eyJhbGciOiJIUzI1NiJ9") == std::string::npos);
    EXPECT_TRUE(s.find("dXNlcjpwYXNz") == std::string::npos);
    EXPECT_TRUE(s.find("AbCdEfGh1234567890") == std::string::npos);
    EXPECT_TRUE(s.find("json_pw") == std::string::npos);
    EXPECT_TRUE(s.find("9988") == std::string::npos);
    EXPECT_TRUE(s.find("k123") == std::string::npos);
    EXPECT_TRUE(s.find("Authorization: Bearer [REDACTED]") != std::string::npos);
    EXPECT_TRUE(s.find("Proxy-Authorization: Basic [REDACTED]") != std::string::npos);
  }

  // URI user:pass@ and MiniRTC <device_id>@<password> forms.
  {
    const std::string s = RedactDiagnosticMessage(
        "proxy=socks5://alice:s3cr3t@10.0.0.1:1080 "
        "alt=bob:rawpass@relay.example:443 "
        "join [C-123456789@DevicePass!] target=987654321@RemotePass#");
    EXPECT_TRUE(s.find("s3cr3t") == std::string::npos);
    EXPECT_TRUE(s.find("rawpass") == std::string::npos);
    EXPECT_TRUE(s.find("DevicePass!") == std::string::npos);
    EXPECT_TRUE(s.find("RemotePass#") == std::string::npos);
    EXPECT_TRUE(s.find("socks5://alice:[REDACTED]@10.0.0.1:1080") != std::string::npos);
    EXPECT_TRUE(s.find("bob:[REDACTED]@relay.example:443") != std::string::npos);
    EXPECT_TRUE(s.find("[C-123456789@[REDACTED]]") != std::string::npos);
    EXPECT_TRUE(s.find("target=987654321@[REDACTED]") != std::string::npos);
  }

  // Non-sensitive diagnostic fields must remain actionable.
  {
    const std::string s = RedactDiagnosticMessage(
        "Signaling join failed: error_code=PASSWORD_REQUIRED "
        "diagnostic_id=12345678-1234-4123-8123-123456789abc "
        "diagnostic_ref=abc.123 host=api.crossdesk.cn:9099");
    EXPECT_TRUE(s.find("error_code=PASSWORD_REQUIRED") != std::string::npos);
    EXPECT_TRUE(s.find("diagnostic_id=12345678-1234-4123-8123-123456789abc") !=
                std::string::npos);
    EXPECT_TRUE(s.find("diagnostic_ref=abc.123") != std::string::npos);
    EXPECT_TRUE(s.find("host=api.crossdesk.cn:9099") != std::string::npos);
  }

  // Control characters / CRLF injection and invalid UTF-8 bytes are sanitized.
  {
    std::string raw("line1\r\nFAKE_HEADER\0tail", 23);
    raw.push_back(static_cast<char>(0xFF));
    const std::string s = RedactDiagnosticMessage(raw);
    EXPECT_TRUE(s.find('\r') == std::string::npos);
    EXPECT_TRUE(s.find('\n') == std::string::npos);
    EXPECT_TRUE(s.find('\0') == std::string::npos);
    EXPECT_TRUE(s.find('?') != std::string::npos);
  }
}

void TestRingBoundsAndUtf8Truncation() {
  using crossdesk::android_controller::DiagnosticLogRing;

  // Entry truncation <= 512 bytes preserving valid UTF-8 boundaries.
  {
    DiagnosticLogRing ring;
    std::string long_zh;
    for (int i = 0; i < 300; ++i) long_zh.append("\xE4\xB8\xAD");  // "中" (3 bytes)
    ring.PushFormatted(MiniRtcLogInfo, 1735133600123456LL,
                       "/build/src/ice/ice_agent.cpp", 2174, long_zh);
    EXPECT_EQ(ring.Size(), 1u);
    EXPECT_TRUE(ring.TotalBytes() <= DiagnosticLogRing::kMaxEntryBytes);
    const std::string snap = ring.Snapshot();
    EXPECT_TRUE(snap.find("[INFO] [ice_agent.cpp:2174]") != std::string::npos);
    EXPECT_TRUE(snap.find("/build/src/") == std::string::npos);
    EXPECT_TRUE(snap.find("...\n") != std::string::npos);
  }

  // Entry count ceiling (512) and byte ceiling (128 KiB).
  {
    DiagnosticLogRing ring;
    for (int i = 0; i < 900; ++i) {
      std::string msg = "event=" + std::to_string(i) + " " + std::string(300, 'x');
      ring.PushFormatted(MiniRtcLogWarn, 1735133600000000LL + i * 1000LL,
                         "ws_client.cpp", 1061, msg);
    }
    EXPECT_TRUE(ring.Size() <= DiagnosticLogRing::kMaxEntries);
    EXPECT_TRUE(ring.TotalBytes() <= DiagnosticLogRing::kMaxTotalBytes);
    EXPECT_TRUE(ring.DroppedCount() > 0);
    const std::string snap = ring.Snapshot();
    EXPECT_TRUE(snap.find("event=899 ") != std::string::npos);
    EXPECT_TRUE(snap.find("event=0 ") == std::string::npos);
  }

  // Empty ring returns empty snapshot.
  {
    DiagnosticLogRing empty_ring;
    EXPECT_TRUE(empty_ring.Snapshot().empty());
  }
}

void TestConcurrentPushAndSnapshot() {
  using crossdesk::android_controller::DiagnosticLogRing;

  DiagnosticLogRing ring;
  std::atomic<bool> start{false};
  std::vector<std::thread> workers;
  for (int t = 0; t < 8; ++t) {
    workers.emplace_back([t, &start, &ring]() {
      while (!start.load(std::memory_order_acquire)) {
      }
      for (int i = 0; i < 200; ++i) {
        const std::string msg = "worker=" + std::to_string(t) +
                                " seq=" + std::to_string(i) +
                                " password=secret_" + std::to_string(i);
        MiniRtcLogRecord rec{};
        rec.level = MiniRtcLogInfo;
        rec.timestamp_us = 1735133600000000LL + i * 1000LL;
        rec.source_file = "ice_agent.cpp";
        rec.source_line = 90;
        rec.message = msg.data();
        rec.message_size = msg.size();
        ring.Push(rec);
        if ((i & 31) == 0) {
          const std::string snap = ring.Snapshot();
          if (snap.find("secret_") != std::string::npos) {
            std::fprintf(stderr, "FAIL: leaked secret in concurrent snapshot\n");
            std::_Exit(1);
          }
        }
      }
    });
  }
  start.store(true, std::memory_order_release);
  for (auto& w : workers) w.join();

  EXPECT_TRUE(ring.Size() <= DiagnosticLogRing::kMaxEntries);
  EXPECT_TRUE(ring.TotalBytes() <= DiagnosticLogRing::kMaxTotalBytes);
  const std::string final_snap = ring.Snapshot();
  EXPECT_TRUE(!final_snap.empty());
  EXPECT_TRUE(final_snap.find("secret_") == std::string::npos);
}

#if !defined(_WIN32)
std::string ReadWholeFile(const std::filesystem::path& path) {
  std::ifstream in(path, std::ios::binary);
  if (!in.is_open()) return {};
  std::ostringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

void TestPersistenceRedactionRotationAndRestart() {
  using crossdesk::android_controller::DiagnosticLogRing;

  EXPECT_EQ(DiagnosticLogRing::kMaxPersistFileBytes, 256u * 1024u);

  const std::filesystem::path root =
      std::filesystem::temp_directory_path() /
      ("crossdeck_diag_ring_persist_" +
       std::to_string(static_cast<long long>(::getpid())));
  std::error_code ec;
  std::filesystem::remove_all(root, ec);

  struct CleanupGuard {
    std::filesystem::path dir;
    ~CleanupGuard() {
      std::error_code cleanup_ec;
      std::filesystem::remove_all(dir, cleanup_ec);
    }
  } cleanup{root};

  const std::filesystem::path log_file = root / "logs" / "connection-events.log";
  const std::filesystem::path prev_file =
      root / "logs" / "connection-events.prev.log";

  // 1. Pre-bind buffered entry + first bind writes --- process-start --- once,
  //    enforces 0600 permissions, redacts secrets, and re-binding same path is
  //    idempotent.
  {
    DiagnosticLogRing ring;
    ring.PushFormatted(MiniRtcLogInfo, 1735133600000000LL, "ice_agent.cpp", 42,
                       "early-event password=EarlySecret99");
    EXPECT_TRUE(ring.SetPersistencePath(log_file.string(), 2048));
    EXPECT_EQ(ring.PersistencePath(), log_file.string());
    EXPECT_EQ(ring.RotatedPersistencePath(), prev_file.string());
    // Idempotent re-bind must not duplicate --- process-start ---.
    EXPECT_TRUE(ring.SetPersistencePath(log_file.string(), 2048));

    ring.PushEvent("session-start token=TopSecretTok target=123456789@Pass!");
    ring.PushEvent("connected direct=false");

    struct stat st{};
    EXPECT_EQ(::lstat(log_file.c_str(), &st), 0);
    EXPECT_TRUE(S_ISREG(st.st_mode));
    EXPECT_EQ(static_cast<unsigned>(st.st_mode & 0777), 0600u);
    EXPECT_EQ(static_cast<unsigned long>(st.st_nlink), 1u);

    const std::string text = ReadWholeFile(log_file);
    const size_t first_marker = text.find("--- process-start ---");
    EXPECT_TRUE(first_marker != std::string::npos);
    EXPECT_TRUE(text.find("--- process-start ---", first_marker + 1) ==
                std::string::npos);
    EXPECT_TRUE(text.find("early-event") != std::string::npos);
    EXPECT_TRUE(text.find("session-start") != std::string::npos);
    EXPECT_TRUE(text.find("connected direct=false") != std::string::npos);
    EXPECT_TRUE(text.find("EarlySecret99") == std::string::npos);
    EXPECT_TRUE(text.find("TopSecretTok") == std::string::npos);
    EXPECT_TRUE(text.find("Pass!") == std::string::npos);

    // 2. Exceed file ceiling -> rotates via rename(2) (no hard links) to
    //    connection-events.prev.log while keeping both files 0600 & redacted.
    for (int i = 0; i < 40; ++i) {
      ring.PushFormatted(MiniRtcLogWarn, 1735133601000000LL + i * 1000LL,
                         "android_media_codec.cpp", 900,
                         "frame_event=" + std::to_string(i) +
                             " pin=998877 " + std::string(80, 'a'));
    }
    EXPECT_TRUE(std::filesystem::exists(prev_file));
    struct stat active_st{};
    struct stat prev_st{};
    EXPECT_EQ(::lstat(log_file.c_str(), &active_st), 0);
    EXPECT_EQ(::lstat(prev_file.c_str(), &prev_st), 0);
    EXPECT_EQ(static_cast<unsigned>(active_st.st_mode & 0777), 0600u);
    EXPECT_EQ(static_cast<unsigned>(prev_st.st_mode & 0777), 0600u);
    EXPECT_EQ(static_cast<unsigned long>(active_st.st_nlink), 1u);
    EXPECT_EQ(static_cast<unsigned long>(prev_st.st_nlink), 1u);
    EXPECT_TRUE(active_st.st_ino != prev_st.st_ino);
    EXPECT_TRUE(static_cast<size_t>(active_st.st_size) <= 2048u);
    EXPECT_TRUE(static_cast<size_t>(prev_st.st_size) <= 2048u);

    const std::string active_text = ReadWholeFile(log_file);
    const std::string prev_text = ReadWholeFile(prev_file);
    EXPECT_TRUE(active_text.find("frame_event=39 ") != std::string::npos);
    EXPECT_TRUE(active_text.find("998877") == std::string::npos);
    EXPECT_TRUE(prev_text.find("998877") == std::string::npos);
  }

  // 3. Cross-restart persistence: a brand-new DiagnosticLogRing opening the
  //    same file preserves prior session logs across process restart and adds
  //    a new --- process-start --- marker.
  {
    DiagnosticLogRing restarted_ring;
    EXPECT_TRUE(restarted_ring.SetPersistencePath(
        log_file.string(), DiagnosticLogRing::kMaxPersistFileBytes));
    restarted_ring.PushEvent("post-restart-export-check");
    const std::string combined = ReadWholeFile(log_file);
    EXPECT_TRUE(combined.find("frame_event=39 ") != std::string::npos);
    EXPECT_TRUE(combined.find("--- process-start ---") != std::string::npos);
    EXPECT_TRUE(combined.find("post-restart-export-check") != std::string::npos);
  }

  // 4. Symlink rejection: pre-existing symlink must be refused via O_NOFOLLOW
  //    without modifying the target file.
  {
    const std::filesystem::path victim = root / "victim.txt";
    {
      std::ofstream out(victim, std::ios::binary);
      out << "keep-intact";
    }
    const std::filesystem::path symlink_log = root / "logs" / "symlink.log";
    std::filesystem::create_symlink(victim, symlink_log, ec);
    EXPECT_TRUE(!ec);

    DiagnosticLogRing sym_ring;
    EXPECT_TRUE(!sym_ring.SetPersistencePath(symlink_log.string()));
    sym_ring.PushEvent("must-not-overwrite-victim");
    EXPECT_EQ(ReadWholeFile(victim), std::string("keep-intact"));
  }
}
#endif

}  // namespace

int main() {
  TestCredentialRedaction();
  TestRingBoundsAndUtf8Truncation();
  TestConcurrentPushAndSnapshot();
#if !defined(_WIN32)
  TestPersistenceRedactionRotationAndRestart();
#endif
  if (g_failures == 0) {
    std::printf("PASS: Android diagnostic log ring & redaction tests\n");
    return 0;
  }
  std::fprintf(stderr, "FAIL: %d failure(s)\n", g_failures);
  return 1;
}
