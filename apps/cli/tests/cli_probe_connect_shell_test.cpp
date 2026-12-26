/*
 * Copyright (c) 2026 by CrossDeck contributors, All Rights Reserved.
 */

#define CROSSDESK_CLI_PROBE_CORE_ONLY
#define CROSSDESK_CLI_SHELL_CORE_ONLY
#define CROSSDESK_CLI_TUNNEL_CORE_ONLY

#include "connect_command.h"
#include "probe_command.h"
#include "secure_wipe.h"
#include "shell_command.h"
#include "tunnel_command.h"
#include <controller_session.h>

#include <cassert>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <termios.h>
#include <unistd.h>
#include <vector>

namespace {

int g_tests_run = 0;

#define CHECK(cond)                                                            \
  do {                                                                         \
    if (!(cond)) {                                                             \
      std::cerr << "FAIL at " << __FILE__ << ":" << __LINE__ << ": " << #cond  \
                << "\n";                                                       \
      std::exit(1);                                                            \
    }                                                                          \
  } while (0)

template <typename Fn> void ExpectThrows(Fn &&fn, const char *desc) {
  bool threw = false;
  try {
    fn();
  } catch (const std::exception &) {
    threw = true;
  }
  if (!threw) {
    std::cerr << "FAIL: expected exception for: " << desc << "\n";
    std::exit(1);
  }
}

void TestLatestFrameProbeModeZeroCopyAndSlidingFps() {
  using namespace crossdesk;
  using Clock = std::chrono::steady_clock;

  LatestFrame lf;
  const auto t0 = Clock::now();
  lf.SetProbeMode(true);
  CHECK(lf.ProbeMode());
  lf.MarkSessionStart(t0);
  lf.Reset(1);

  static int copy_invocations = 0;
  copy_invocations = 0;
  MiniRtcNativeVideoFrame native{};
  native.struct_size = sizeof(native);
  native.type = MiniRtcNativeVideoFrameD3D11DecodedNv12;
  native.width = 1920;
  native.height = 1080;
  native.owner = &copy_invocations;
  native.copy_to_nv12 = [](void *owner, uint8_t *, size_t) -> int {
    ++(*static_cast<int *>(owner));
    return 0;
  };

  // Submit 30 frames across [t0 + 200ms, t0 + 1166ms] (~30 FPS)
  for (int i = 0; i < 30; ++i) {
    MiniRtcVideoFrame f{};
    f.data = nullptr;
    f.size = 1920 * 1080 * 3 / 2;
    f.width = 1920;
    f.height = 1080;
    f.received_timestamp = 1000000ULL + static_cast<uint64_t>(i) * 33333ULL;
    f.decoded_timestamp = f.received_timestamp + 4500ULL; // 4.5 ms decode time
    f.native_frame = &native;
    const auto ts =
        t0 + std::chrono::milliseconds(200) + std::chrono::milliseconds(i * 33);
    CHECK(lf.SubmitAt(f, 1, ts));
  }

  // Zero NV12 memcpy / native readback in probe mode!
  CHECK(copy_invocations == 0);
  CHECK(!lf.Take().has_value());

  const auto t_at_1200 = t0 + std::chrono::milliseconds(1200);
  const auto tel = lf.TelemetryAt(t_at_1200);
  CHECK(tel.probe_mode);
  CHECK(tel.received == 30);
  CHECK(tel.invalid == 0);
  CHECK(tel.width == 1920);
  CHECK(tel.height == 1080);
  CHECK(std::fabs(tel.first_frame_ms - 200.0) < 0.01);
  CHECK(std::fabs(tel.decode_ms - 4.5) < 0.01);
  CHECK(std::fabs(tel.avg_decode_ms - 4.5) < 0.01);
  // All 30 frames fall within [t_at_1200 - 1000ms, t_at_1200]
  CHECK(tel.rx_fps >= 29.0 && tel.rx_fps <= 31.0);
  CHECK(tel.decode_fps >= 29.0 && tel.decode_fps <= 31.0);

  // Advance 500ms with no new frames: roughly half remain in 1s sliding window
  const auto tel_half = lf.TelemetryAt(t0 + std::chrono::milliseconds(1700));
  CHECK(tel_half.rx_fps >= 13.0 && tel_half.rx_fps <= 17.0);

  // Advance > 1s past last frame: sliding window decays cleanly to 0 FPS
  const auto tel_idle = lf.TelemetryAt(t0 + std::chrono::milliseconds(3000));
  CHECK(tel_idle.rx_fps == 0.0);
  CHECK(tel_idle.decode_fps == 0.0);

  // Invalid dimensions still rejected in probe mode
  MiniRtcVideoFrame bad{};
  bad.width = 1921; // odd width
  bad.height = 1080;
  CHECK(!lf.SubmitAt(bad, 1, t0 + std::chrono::milliseconds(1300)));
  CHECK(lf.TelemetryAt(t0 + std::chrono::milliseconds(1300)).invalid == 1);

  // Normal mode (probe_mode=false) still copies NV12 buffer properly
  lf.SetProbeMode(false);
  lf.Reset(2);
  std::vector<uint8_t> nv12(64 * 64 * 3 / 2, 0x5A);
  MiniRtcVideoFrame normal_f{};
  normal_f.data = reinterpret_cast<const char *>(nv12.data());
  normal_f.size = nv12.size();
  normal_f.width = 64;
  normal_f.height = 64;
  CHECK(lf.SubmitAt(normal_f, 2, t0 + std::chrono::milliseconds(1400)));
  auto taken = lf.Take();
  CHECK(taken.has_value());
  CHECK(taken->width == 64 && taken->height == 64);
  CHECK(taken->nv12.size() == nv12.size() && taken->nv12[0] == 0x5A);

  ++g_tests_run;
}

void TestProbeArgsAndExitCodes() {
  using namespace crossdesk::cli::probe;

  auto opts = ParseProbeArgs(
      {"123 456 789", "--duration", "45", "--interval-ms", "500", "--codec",
       "av1", "--fps", "60", "--server", "sig.example.com", "--port", "9443",
       "--force-relay", "--password-fd", "5", "--expect-p2p", "--max-degrades",
       "0", "--min-fps", "25.5", "--max-rtt-ms", "40", "--max-loss", "0.02",
       "--max-first-frame-ms", "1500", "--min-resolution", "1920x1080"});
  CHECK(!opts.show_help);
  CHECK(opts.target_is_device_id);
  CHECK(opts.normalized_device_id == "123456789");
  CHECK(opts.duration_sec == 45);
  CHECK(opts.interval_ms == 500);
  CHECK(opts.codec == "av1");
  CHECK(opts.target_fps == 60);
  CHECK(opts.server == "sig.example.com");
  CHECK(opts.port == 9443);
  CHECK(opts.force_relay);
  CHECK(opts.password_fd == 5);
  CHECK(opts.thresholds.expect_p2p);
  CHECK(opts.thresholds.max_degrades == 0u);
  CHECK(std::fabs(*opts.thresholds.min_fps - 25.5) < 1e-6);
  CHECK(std::fabs(*opts.thresholds.max_rtt_ms - 40.0) < 1e-6);
  CHECK(std::fabs(*opts.thresholds.max_loss - 0.02) < 1e-6);
  CHECK(std::fabs(*opts.thresholds.max_first_frame_ms - 1500.0) < 1e-6);
  CHECK(opts.thresholds.min_width == 1920u);
  CHECK(opts.thresholds.min_height == 1080u);

  // Plaintext --password must be rejected
  ExpectThrows([] { ParseProbeArgs({"123456789", "--password", "secret"}); },
               "probe --password");
  ExpectThrows([] { ParseProbeArgs({"123456789", "--min-resolution", "bad"}); },
               "probe bad resolution");
  ExpectThrows([] { ParseProbeArgs({}); }, "probe missing target");

  // Deterministic exit code mapping: 3 = auth/offline, 4 = connect timeout
  CHECK(ClassifyConnectionFailureExitCode("incorrect_password", false) ==
        kExitAuthOrOffline);
  CHECK(ClassifyConnectionFailureExitCode("device_not_found", false) ==
        kExitAuthOrOffline);
  CHECK(ClassifyConnectionFailureExitCode("device_offline_or_unavailable",
                                          false) == kExitAuthOrOffline);
  CHECK(ClassifyConnectionFailureExitCode("signaling_login_failed", false) ==
        kExitAuthOrOffline);
  CHECK(ClassifyConnectionFailureExitCode("connection_timeout", false) ==
        kExitConnectTimeout);
  CHECK(ClassifyConnectionFailureExitCode("signaling_timeout", false) ==
        kExitConnectTimeout);
  CHECK(ClassifyConnectionFailureExitCode("anything", true) ==
        kExitConnectTimeout);

  ++g_tests_run;
}

void TestProbeAggregatorPercentilesAndAllSevenAssertions() {
  using namespace crossdesk::cli::probe;

  // Percentile math check: [10..100] -> p50 = 55.0, p95 = 95.5
  CHECK(std::fabs(ProbeAggregator::ComputePercentile(
                      {100, 10, 50, 20, 80, 30, 90, 40, 70, 60}, 0.50) -
                  55.0) < 1e-6);
  CHECK(std::fabs(ProbeAggregator::ComputePercentile(
                      {100, 10, 50, 20, 80, 30, 90, 40, 70, 60}, 0.95) -
                  95.5) < 1e-6);
  CHECK(ProbeAggregator::ComputePercentile({}, 0.95) < 0.0);

  ProbeAggregator agg;
  agg.SetConnectedMs(120.0);
  agg.SetFirstFrameMs(420.0);

  // Initial relay -> P2P upgrade timeline
  ProbeRouteChange rc1{};
  rc1.timestamp_ms = 100;
  rc1.from_traversal = "unknown";
  rc1.to_traversal = "relay";
  rc1.local_candidate_type = "relay";
  rc1.remote_candidate_type = "srflx";
  rc1.reason = "initial_selection";
  agg.AddRouteChange(rc1);

  ProbeRouteChange rc2{};
  rc2.timestamp_ms = 1100;
  rc2.from_traversal = "relay";
  rc2.to_traversal = "p2p";
  rc2.local_candidate_type = "srflx";
  rc2.remote_candidate_type = "srflx";
  rc2.reason = "p2p_upgrade";
  agg.AddRouteChange(rc2);
  CHECK(agg.RouteChanges().size() == 2);

  // Sample 1: relay; Samples 2..10: P2P
  const double rtts[10] = {10, 12, 14, 16, 18, 20, 22, 24, 28, 35};
  for (int i = 0; i < 10; ++i) {
    ProbeSample s{};
    s.seq = static_cast<uint64_t>(i + 1);
    s.timestamp_ms = (i + 1) * 1000;
    s.rtt_ms = rtts[i];
    s.loss_rate = (i == 0) ? 0.01 : 0.002;
    s.rx_fps = 30.0;
    s.decode_fps = (i == 0) ? 28.0 : 30.0;
    s.frame_width = 1920;
    s.frame_height = 1080;
    s.video_bitrate_bps = 4500000;
    s.traversal = (i == 0) ? 1 : 0;
    s.traversal_name = (i == 0) ? "relay" : "p2p";
    s.route_degrade_count = 0;
    s.first_frame_ms = 420.0;
    agg.AddSample(s);
    const auto sj = ProbeAggregator::SampleToJson(s);
    CHECK(sj["event"] == "sample");
    CHECK(sj["frame_width"] == 1920);
  }

  ProbeThresholds strict{};
  strict.expect_p2p = true;
  strict.max_degrades = 0;
  strict.min_fps = 29.0;
  strict.max_rtt_ms = 35.0;
  strict.max_loss = 0.02;
  strict.max_first_frame_ms = 500.0;
  strict.min_width = 1920;
  strict.min_height = 1080;

  const auto pass = agg.Summarize(strict);
  CHECK(pass.passed);
  CHECK(pass.exit_code == kExitPass);
  CHECK(pass.failures.empty());
  CHECK(pass.sample_count == 10);
  CHECK(pass.p2p_samples == 9);
  CHECK(pass.relay_samples == 1);
  CHECK(std::fabs(pass.p2p_ratio - 0.9) < 1e-6);
  CHECK(std::fabs(pass.min_fps - 28.0) < 1e-6);
  CHECK(std::fabs(pass.avg_fps - 29.8) < 1e-6);
  CHECK(pass.rtt_p50_ms >= 18.0 && pass.rtt_p50_ms <= 20.0);
  CHECK(pass.rtt_p95_ms >= 30.0 && pass.rtt_p95_ms <= 35.0);
  const auto sum_json = ProbeAggregator::SummaryToJson(pass);
  CHECK(sum_json["event"] == "summary");
  CHECK(sum_json["passed"] == true);
  CHECK(sum_json["exit_code"] == 0);

  // Now fail each of the 7 assertions individually -> exit_code == 2
  { // 1. --expect-p2p fails when degraded back to relay
    ProbeAggregator degraded = agg;
    ProbeSample s{};
    s.seq = 11;
    s.rtt_ms = 25.0;
    s.decode_fps = 30.0;
    s.frame_width = 1920;
    s.frame_height = 1080;
    s.traversal = 1;
    s.traversal_name = "relay";
    s.route_degrade_count = 1;
    degraded.AddSample(s);
    ProbeThresholds t{};
    t.expect_p2p = true;
    auto res = degraded.Summarize(t);
    CHECK(!res.passed && res.exit_code == kExitAssertionFailed);
    // 2. --max-degrades fails
    ProbeThresholds t2{};
    t2.max_degrades = 0;
    auto res2 = degraded.Summarize(t2);
    CHECK(!res2.passed && res2.exit_code == kExitAssertionFailed);
  }
  { // 3. --min-fps fails
    ProbeThresholds t{};
    t.min_fps = 55.0;
    auto res = agg.Summarize(t);
    CHECK(!res.passed && res.exit_code == kExitAssertionFailed);
  }
  { // 4. --max-rtt-ms fails
    ProbeThresholds t{};
    t.max_rtt_ms = 20.0;
    auto res = agg.Summarize(t);
    CHECK(!res.passed && res.exit_code == kExitAssertionFailed);
  }
  { // 5. --max-loss fails
    ProbeThresholds t{};
    t.max_loss = 0.005;
    auto res = agg.Summarize(t);
    CHECK(!res.passed && res.exit_code == kExitAssertionFailed);
  }
  { // 6. --max-first-frame-ms fails
    ProbeThresholds t{};
    t.max_first_frame_ms = 300.0;
    auto res = agg.Summarize(t);
    CHECK(!res.passed && res.exit_code == kExitAssertionFailed);
  }
  { // 7. --min-resolution fails
    ProbeThresholds t{};
    t.min_width = 2560;
    t.min_height = 1440;
    auto res = agg.Summarize(t);
    CHECK(!res.passed && res.exit_code == kExitAssertionFailed);
  }

  ++g_tests_run;
}

void TestConnectParsingAndSecureGuiPasswordPipe() {
  using namespace crossdesk::cli::connect;

  // Headless default
  {
    auto opts = ParseConnectArgs({"123456789", "--shell", "zsh", "--cwd", "/tmp"});
    CHECK(!opts.gui_mode);
    CHECK(opts.target == "123456789");
    CHECK(opts.shell_passthrough_args.size() == 5);
  }
  // GUI mode with IP target and all contract #887 flags
  {
    auto opts = ParseConnectArgs(
        {"192.168.1.50:52888", "--gui", "--view-only", "--file-transfer",
         "--port-forward", "--remote-app", "notepad", "--password-fd", "4"});
    CHECK(opts.gui_mode);
    CHECK(opts.target == "192.168.1.50:52888");
    CHECK(opts.view_only);
    CHECK(opts.file_transfer);
    CHECK(opts.port_forward);
    CHECK(opts.remote_app);
    CHECK(opts.remote_app_name == "notepad");
    CHECK(opts.password_fd == 4);

    auto argv = BuildDesktopConnectArgs("/usr/bin/crossdeck", opts, "7");
    CHECK(argv.size() == 10);
    CHECK(argv[0] == "/usr/bin/crossdeck");
    CHECK(argv[1] == "--connect");
    CHECK(argv[2] == "192.168.1.50:52888");
    CHECK(argv[3] == "--view-only");
    CHECK(argv[4] == "--file-transfer");
    CHECK(argv[5] == "--port-forward");
    CHECK(argv[6] == "--remote-app");
    CHECK(argv[7] == "notepad");
    CHECK(argv[8] == "--password-fd");
    CHECK(argv[9] == "7");
    // Ensure --password never appears anywhere in desktop argv
    for (const auto &a : argv) {
      CHECK(a != "--password");
      CHECK(a.rfind("--password=", 0) != 0);
    }
  }
  // Reject forbidden combinations & plaintext --password
  ExpectThrows([] { ParseConnectArgs({"123456789", "--password", "secret"}); },
               "connect --password");
  ExpectThrows([] { ParseConnectArgs({"123456789", "--gui", "--headless"}); },
               "connect --gui --headless");
  ExpectThrows([] { ParseConnectArgs({"123456789", "--view-only"}); },
               "connect --view-only without --gui");
  ExpectThrows([] { ParseConnectArgs({"123456789", "--gui", "--shell", "bash"}); },
               "connect --gui with --shell");

  // Platform binary discovery candidates
  {
    auto mac = BuildDesktopBinaryCandidates("macos", "/opt/cli", "/usr/local/bin",
                                            "/Users/alice");
    CHECK(std::find(mac.begin(), mac.end(),
                    "/Applications/CrossDeck.app/Contents/MacOS/CrossDeck") !=
          mac.end());
    auto lin = BuildDesktopBinaryCandidates("linux", "/opt/cli", "/usr/bin",
                                            "/home/alice");
    CHECK(std::find(lin.begin(), lin.end(), "/opt/cli/crossdeck") != lin.end());
    auto win = BuildDesktopBinaryCandidates("windows", "C:\\cli", "", "", "",
                                            "C:\\Users\\a\\AppData\\Local",
                                            "C:\\Program Files");
    CHECK(std::find(win.begin(), win.end(), "C:\\cli\\CrossDeck.exe") !=
          win.end());
    CHECK(std::find(win.begin(), win.end(),
                    "C:\\Program Files\\CrossDeck\\CrossDeck.exe") != win.end());
  }

  // Real POSIX end-to-end fork/pipe/execv test for LaunchDesktopGuiConnect:
  // verifies secret is delivered ONLY via --password-fd pipe, never in argv,
  // and CROSSDECK_PASSWORD is unset in the child process environment!
  {
    namespace fs = std::filesystem;
    const auto tmp_dir =
        fs::temp_directory_path() /
        ("crossdeck-connect-test-" + std::to_string(::getpid()));
    fs::create_directories(tmp_dir);
    const auto mock_bin = tmp_dir / "mock_crossdeck.sh";
    const auto out_file = tmp_dir / "captured.txt";
    {
      std::ofstream ofs(mock_bin);
      ofs << "#!/bin/sh\n"
          << "set -eu\n"
          << "echo \"ARGV=$*\" > \"" << out_file.string() << "\"\n"
          << "echo \"ENV_PW=${CROSSDECK_PASSWORD:-UNSET}\" >> \""
          << out_file.string() << "\"\n"
          << "FD=\"\"\n"
          << "while [ $# -gt 0 ]; do\n"
          << "  if [ \"$1\" = \"--password-fd\" ]; then shift; FD=\"$1\"; fi\n"
          << "  shift\n"
          << "done\n"
          << "PW=$(cat <&\"$FD\")\n"
          << "echo \"PIPE_PW=$PW\" >> \"" << out_file.string() << "\"\n"
          << "exit 0\n";
    }
    ::chmod(mock_bin.c_str(), 0755);

    ::setenv("CROSSDECK_PASSWORD", "SuperSecretPipe#2026", 1);
    auto opts = ParseConnectArgs({"123456789", "--gui", "--view-only",
                                  "--desktop-bin", mock_bin.string()});
    const int rc = LaunchDesktopGuiConnect(opts, "crossdeck-cli");
    ::unsetenv("CROSSDECK_PASSWORD");
    CHECK(rc == 0);

    std::ifstream ifs(out_file);
    std::string captured((std::istreambuf_iterator<char>(ifs)),
                         std::istreambuf_iterator<char>());
    CHECK(captured.find("ARGV=--connect 123456789 --view-only --password-fd ") !=
          std::string::npos);
    CHECK(captured.find("SuperSecretPipe#2026") != std::string::npos);
    // Secret MUST NOT be in ARGV line!
    const auto nl = captured.find('\n');
    CHECK(nl != std::string::npos);
    CHECK(captured.substr(0, nl).find("SuperSecretPipe#2026") ==
          std::string::npos);
    // Env var unset in child when passed via --password-fd
    CHECK(captured.find("ENV_PW=UNSET") != std::string::npos);
    CHECK(captured.find("PIPE_PW=SuperSecretPipe#2026") != std::string::npos);

    fs::remove_all(tmp_dir);
  }

  ++g_tests_run;
}

void TestShellAndExecArgsProtocolFramingAndFlowControl() {
  using namespace crossdesk::cli::shell;
  using namespace crossdesk::shell_protocol;

  // Shell CLI parsing
  {
    auto so = ParseShellArgs({"123-456-789", "--shell", "zsh", "--cwd",
                              "/var/log", "--term", "xterm-256color",
                              "--no-login", "--escape-char", "none",
                              "--password-fd", "-"});
    CHECK(so.target_is_device_id && so.normalized_device_id == "123456789");
    CHECK(so.shell == "zsh");
    CHECK(so.cwd == "/var/log");
    CHECK(so.term == "xterm-256color");
    CHECK(!so.login);
    CHECK(!so.escape_enabled);
    CHECK(so.password_stdin);
    ExpectThrows([] { ParseShellArgs({"123456789", "--password", "plain"}); },
                 "shell --password");
    ExpectThrows([] { ParseShellArgs({"123456789", "--shell", "invalid"}); },
                 "shell invalid choice");
  }

  // Exec CLI parsing (both '--' and SSH-style)
  {
    auto eo = ParseExecArgs({"123456789", "--cwd", "/tmp", "--timeout", "15",
                             "--json", "--", "ls", "-la", "/tmp"});
    CHECK(eo.normalized_device_id == "123456789");
    CHECK(eo.cwd == "/tmp");
    CHECK(eo.exec_timeout_sec == 15);
    CHECK(eo.json_output);
    CHECK(eo.command == "ls");
    CHECK(eo.command_args.size() == 2 && eo.command_args[0] == "-la" &&
          eo.command_args[1] == "/tmp");

    auto eo2 = ParseExecArgs({"123456789", "uname", "-a"});
    CHECK(eo2.command == "uname");
    CHECK(eo2.command_args.size() == 1 && eo2.command_args[0] == "-a");

    ExpectThrows([] { ParseExecArgs({"123456789"}); }, "exec missing command");
    ExpectThrows([] { ParseExecArgs({"123456789", "--password", "x", "--", "id"}); },
                 "exec --password");
  }

  // Binary framing round-trip (12-byte BE header: "SH", ver=1, type, sid, flags, len)
  {
    OpenRequest req{};
    req.shell = "bash";
    req.cwd = "/home/user";
    req.term = "xterm-256color";
    req.cols = 120;
    req.rows = 40;
    req.login = true;
    auto frame = EncodeOpen(42, req);
    CHECK(frame.size() > kFrameHeaderSize);
    CHECK(static_cast<uint8_t>(frame[0]) == 0x53);
    CHECK(static_cast<uint8_t>(frame[1]) == 0x48);
    CHECK(static_cast<uint8_t>(frame[2]) == kProtocolVersion);
    CHECK(static_cast<uint8_t>(frame[3]) == static_cast<uint8_t>(FrameType::Open));

    FrameView fv{};
    CHECK(DecodeFrame(frame.data(), frame.size(), &fv));
    CHECK(fv.header.session_id == 42);
    CHECK(fv.header.type == FrameType::Open);
    OpenRequest decoded{};
    CHECK(DecodeOpen(fv, &decoded));
    CHECK(decoded.shell == "bash" && decoded.cwd == "/home/user" &&
          decoded.cols == 120 && decoded.rows == 40 && decoded.login);

    // Corrupt magic must fail
    frame[0] = 'X';
    CHECK(!DecodeFrame(frame.data(), frame.size(), &fv));
  }

  // ShellClientEngine: backpressure retry (-3), chunking, WindowUpdate, stdout/stderr, exit
  {
    int block_remaining = 3;
    std::vector<std::vector<char>> wire_sent;
    ShellClientEngine engine(
        7, [&](const uint8_t *data, std::size_t size) -> int {
          if (block_remaining > 0) {
            --block_remaining;
            return kSendWouldBlock;
          }
          wire_sent.emplace_back(reinterpret_cast<const char *>(data),
                                 reinterpret_cast<const char *>(data) + size);
          return 0;
        });

    // Send 20 KiB stdin -> splits into 16 KiB + 4 KiB frames; first 3 attempts block (-3)
    std::string big_in(20000, 'A');
    CHECK(engine.SendStdin(big_in.data(), big_in.size(), true));
    CHECK(engine.HasPendingTx());
    CHECK(engine.WouldBlockCount() >= 1);
    while (engine.HasPendingTx()) {
      engine.FlushTx();
    }
    CHECK(engine.WouldBlockCount() == 3);
    CHECK(wire_sent.size() == 2);
    FrameView f0{}, f1{};
    CHECK(DecodeFrame(wire_sent[0].data(), wire_sent[0].size(), &f0));
    CHECK(DecodeFrame(wire_sent[1].data(), wire_sent[1].size(), &f1));
    CHECK(f0.header.type == FrameType::Stdin && f0.payload_size == kMaxPayloadBytes &&
          (f0.header.flags & kFlagEof) == 0);
    CHECK(f1.header.type == FrameType::Stdin &&
          f1.payload_size == (20000 - kMaxPayloadBytes) &&
          (f1.header.flags & kFlagEof) != 0);

    // Simulate incoming Opened, 70 KiB Stdout (triggers WindowUpdate), Stderr, Exit(42)
    wire_sent.clear();
    OpenedResponse opened{};
    opened.shell = "bash";
    opened.pid = 1234;
    opened.platform = "linux";
    auto opened_frame = EncodeOpened(7, opened);
    engine.OnReceiveFrame(
        reinterpret_cast<const uint8_t *>(opened_frame.data()),
        opened_frame.size());
    CHECK(engine.IsOpened());
    CHECK(engine.OpenedInfo().pid == 1234);

    // 5 x 16 KiB = 80 KiB > 64 KiB WindowUpdate threshold
    std::string chunk16k(16384, 'O');
    for (int i = 0; i < 5; ++i) {
      auto out_f = EncodeStdout(7, chunk16k.data(), chunk16k.size(), false);
      engine.OnReceiveFrame(reinterpret_cast<const uint8_t *>(out_f.data()),
                            out_f.size());
    }
    auto err_f = EncodeStderr(7, "err-msg", 7, true);
    engine.OnReceiveFrame(reinterpret_cast<const uint8_t *>(err_f.data()),
                          err_f.size());
    ExitEvent exit_ev{};
    exit_ev.exit_code = 42;
    exit_ev.timed_out = false;
    auto exit_f = EncodeExit(7, exit_ev);
    engine.OnReceiveFrame(reinterpret_cast<const uint8_t *>(exit_f.data()),
                          exit_f.size());

    CHECK(engine.HasExited());
    CHECK(engine.ExitInfo().exit_code == 42);
    CHECK(engine.CapturedStdout().size() == 5 * 16384);
    CHECK(engine.CapturedStderr() == "err-msg");
    // Must have emitted at least one WindowUpdate frame!
    bool saw_window_update = false;
    for (const auto &raw : wire_sent) {
      FrameView fv{};
      CHECK(DecodeFrame(raw.data(), raw.size(), &fv));
      if (fv.header.type == FrameType::WindowUpdate) {
        WindowUpdateEvent wu{};
        CHECK(DecodeWindowUpdate(fv, &wu));
        CHECK(wu.bytes >= kWindowUpdateThreshold);
        saw_window_update = true;
      }
    }
    CHECK(saw_window_update);

    // Close without Exit records CloseReason for disconnect exit-code 255 handling
    ShellClientEngine close_engine(9, [](const uint8_t *, std::size_t) { return 0; });
    auto close_f = EncodeClose(9, "peer_reset");
    close_engine.OnReceiveFrame(
        reinterpret_cast<const uint8_t *>(close_f.data()), close_f.size());
    CHECK(close_engine.IsClosed() && !close_engine.HasExited());
    CHECK(close_engine.CloseReason() == "peer_reset");

    // CanAcceptTx backpressure gate prevents stdin byte loss when tx_queue_ is full
    bool allow_send = false;
    ShellClientEngine bp_engine(
        11, [&](const uint8_t *, std::size_t) -> int {
          return allow_send ? 0 : kSendWouldBlock;
        });
    std::string chunk16(kMaxPayloadBytes, 'Z');
    CHECK(bp_engine.CanAcceptTx(8192));
    while (bp_engine.CanAcceptTx(chunk16.size())) {
      CHECK(bp_engine.SendStdin(chunk16.data(), chunk16.size(), false));
    }
    CHECK(!bp_engine.CanAcceptTx(chunk16.size()));
    allow_send = true;
    CHECK(bp_engine.FlushTx());
    CHECK(bp_engine.CanAcceptTx(chunk16.size()));
  }

  // EscapeFilter tests (Ctrl+C passthrough, ~. disconnect, ~~ literal)
  {
    EscapeFilter ef(true, '~');
    // Ctrl+C passes straight through
    auto r1 = ef.Process(std::string_view("\x03", 1));
    CHECK(!r1.disconnect && r1.forward.size() == 1 && r1.forward[0] == '\x03');
    // Mid-line ~. does NOT disconnect
    auto r2 = ef.Process("echo ~.\r");
    CHECK(!r2.disconnect && r2.forward == "echo ~.\r");
    // Start-of-line ~~ produces single ~
    auto r3 = ef.Process("~~hi\r");
    CHECK(!r3.disconnect && r3.forward == "~hi\r");
    // Start-of-line ~. triggers disconnect
    auto r4 = ef.Process("~.");
    CHECK(r4.disconnect && r4.forward.empty());
  }

  ++g_tests_run;
}

void TestPosixTermiosRawModeRestoreAndSigwinch() {
  using namespace crossdesk::cli::shell;

  // Allocate a REAL POSIX PTY pair using pure libc (zero -lutil dependency!)
  const int master = ::posix_openpt(O_RDWR | O_NOCTTY);
  CHECK(master >= 0);
  CHECK(::grantpt(master) == 0);
  CHECK(::unlockpt(master) == 0);
  char slave_name[128]{};
  CHECK(::ptsname_r(master, slave_name, sizeof(slave_name)) == 0);
  const int slave = ::open(slave_name, O_RDWR | O_NOCTTY);
  CHECK(slave >= 0);

  struct FdCleanup {
    int m, s;
    ~FdCleanup() {
      if (s >= 0) ::close(s);
      if (m >= 0) ::close(m);
    }
  } cleanup{master, slave};

  // Set initial PTY window size to 120x40 and verify QueryShellWindowSize
  struct winsize ws {};
  ws.ws_col = 120;
  ws.ws_row = 40;
  CHECK(::ioctl(master, TIOCSWINSZ, &ws) == 0);
  auto sz = QueryShellWindowSize(slave);
  CHECK(sz.cols == 120 && sz.rows == 40);

  // Set known canonical cooked flags on slave PTY
  struct termios orig {};
  CHECK(::tcgetattr(slave, &orig) == 0);
  orig.c_lflag |= (ICANON | ECHO | ISIG);
  orig.c_oflag |= OPOST;
  CHECK(::tcsetattr(slave, TCSANOW, &orig) == 0);
  CHECK(::tcgetattr(slave, &orig) == 0);
  const int orig_flags = ::fcntl(slave, F_GETFL);
  CHECK(orig_flags >= 0);

  {
    ShellTtyGuard tty(slave, slave);
    CHECK(tty.Active());

    // Confirm raw mode bits (ICANON=0, ECHO=0, ISIG=0, OPOST=0) and O_NONBLOCK
    struct termios live {};
    CHECK(::tcgetattr(slave, &live) == 0);
    CHECK((live.c_lflag & ICANON) == 0);
    CHECK((live.c_lflag & ECHO) == 0);
    CHECK((live.c_lflag & ISIG) == 0);
    CHECK((live.c_oflag & OPOST) == 0);
    CHECK((::fcntl(slave, F_GETFL) & O_NONBLOCK) != 0);

    // Resize PTY to 160x48 and deliver real SIGWINCH
    ws.ws_col = 160;
    ws.ws_row = 48;
    CHECK(::ioctl(master, TIOCSWINSZ, &ws) == 0);
    CHECK(::kill(::getpid(), SIGWINCH) == 0);
    ShellWindowSize resized{};
    CHECK(tty.ConsumeResize(&resized));
    CHECK(resized.cols == 160 && resized.rows == 48);
    CHECK(!tty.ConsumeResize(&resized));
  }

  // After RAII destruction: termios and fd flags MUST be 100% restored!
  struct termios after {};
  CHECK(::tcgetattr(slave, &after) == 0);
  CHECK(after.c_lflag == orig.c_lflag);
  CHECK(after.c_iflag == orig.c_iflag);
  CHECK(after.c_oflag == orig.c_oflag);
  CHECK(::fcntl(slave, F_GETFL) == orig_flags);

  // Closed/invalid fd (POLLNVAL) must return 0 (EOF) immediately instead of -1 spinning.
  {
    int pfd[2] = {-1, -1};
    CHECK(::pipe(pfd) == 0);
    const int closed_fd = pfd[0];
    ::close(pfd[0]);
    ::close(pfd[1]);
    ShellTtyGuard closed_tty(closed_fd, slave);
    CHECK(!closed_tty.Active());
    char tmp[16]{};
    CHECK(closed_tty.ReadInput(tmp, sizeof(tmp), 10) == 0);
  }

  ++g_tests_run;
}

void TestExistingTunnelAndSecureWipeRegression() {
  using namespace crossdesk::cli::tunnel;

  auto opts = ParseTunnelArgs(
      {"-L", "127.0.0.1:2222:127.0.0.1:22", "--force-relay", "123456789"});
  CHECK(opts.peer == "123456789");
  CHECK(opts.force_relay);
  CHECK(opts.local_forwards.size() == 1);
  CHECK(opts.local_forwards[0].local_port == 2222);
  CHECK(opts.local_forwards[0].remote_port == 22);

  // Scrub --password in argv
  char a0[] = "crossdeck-cli";
  char a1[] = "tunnel";
  char a2[] = "--password";
  char a3[] = "secret123";
  char *argv[] = {a0, a1, a2, a3, nullptr};
  CHECK(ScrubTunnelPasswordInArgv(4, argv, 2));
  CHECK(a3[0] == '\0');

  std::string secret = "sensitive-token";
  crossdesk::cli::SecureWipe(secret);
  CHECK(secret.empty());

  ++g_tests_run;
}

} // namespace

int main() {
  std::signal(SIGPIPE, SIG_IGN);
  TestLatestFrameProbeModeZeroCopyAndSlidingFps();
  TestProbeArgsAndExitCodes();
  TestProbeAggregatorPercentilesAndAllSevenAssertions();
  TestConnectParsingAndSecureGuiPasswordPipe();
  TestShellAndExecArgsProtocolFramingAndFlowControl();
  TestPosixTermiosRawModeRestoreAndSigwinch();
  TestExistingTunnelAndSecureWipeRegression();
  std::cout << "ALL " << g_tests_run << " CLI PROBE/CONNECT/SHELL TESTS PASSED\n";
  return 0;
}
