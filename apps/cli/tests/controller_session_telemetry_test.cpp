/*
 * Copyright (c) 2026 by CrossDeck contributors, All Rights Reserved.
 */

#define CROSSDESK_CLI_SHELL_CORE_ONLY
#include "controller_diagnostics.h"
#include "controller_session.h"
#include "gui/runtime/shell_runtime.h"
#include "shell_command.h"
#include <remote_action.h>
#include <shell_protocol.h>
#include <stream_names.h>

#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <functional>
#include <iostream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#if defined(__linux__) && !defined(__ANDROID__)
#include <cerrno>
#include <csignal>
#include <unistd.h>
#endif

namespace {

#define CHECK(cond)                                                            \
  do {                                                                         \
    if (!(cond)) {                                                             \
      std::cerr << "FAIL at " << __FILE__ << ":" << __LINE__ << ": " << #cond  \
                << "\n";                                                       \
      std::exit(1);                                                            \
    }                                                                          \
  } while (0)

struct FakeMiniRtcState {
  MiniRtcParams params{};
  MiniRtcVideoCodec created_codec = MiniRtcVideoCodecH264;
  std::vector<std::string> registered_data_streams;
  std::vector<std::pair<std::string, std::string>> sent_frames;
  int next_shell_send_rc = 0;
  std::function<int(const char *, size_t)> on_shell_send;
  bool joined = false;
  bool destroyed = false;
} g_rtc;

} // namespace

struct MiniRtcPeer {
  int dummy = 1;
};
static MiniRtcPeer g_fake_peer;

// Stub controller diagnostics & audio/encoded/files hooks needed to link
// controller_session.cpp standalone without MiniRTC/spdlog/libpng.
namespace crossdesk {
const char *InitializeControllerDiagnostics(const std::string &) {
  return nullptr;
}
void WriteControllerDiagnostic(const std::string &) noexcept {}
void ControllerSession::Audio(const char *, size_t, const char *, size_t,
                              const char *, size_t, void *) {}
int ControllerSession::EncodedVideo(const uint8_t *, size_t, int64_t,
                                    const char *, size_t, const char *, size_t,
                                    void *) {
  return 0;
}
uint64_t ControllerSession::RequestRemote(const std::string &, nlohmann::json) {
  return 0;
}
bool ControllerSession::SendInput(const char *, const RemoteAction &) {
  return true;
}
struct ControllerFiles::State {};
ControllerFiles::ControllerFiles(Send) {}
ControllerFiles::~ControllerFiles() = default;
nlohmann::json ControllerFiles::Command(const nlohmann::json &) { return {}; }
void ControllerFiles::Message(nlohmann::json, HostPlatform) {}
void ControllerFiles::Receive(const char *, size_t, bool) {}
void ControllerFiles::Tick() {}
} // namespace crossdesk

extern "C" {
int MiniRtcParseSignalServerAddress(const char *input, size_t size,
                                    MiniRtcSignalServerAddress *out) {
  if (!input || size == 0 || !out) return -1;
  std::memset(out, 0, sizeof(*out));
  std::memcpy(out->host, input, std::min(size, sizeof(out->host) - 1));
  return 0;
}
MiniRtcStartupError MiniRtcGetLastStartupError(void) {
  return {MiniRtcStartupOk, 0};
}
MiniRtcPeerPtr *MiniRtcCreatePeer(const MiniRtcParams *params) {
  g_rtc.params = *params;
  g_rtc.created_codec = MiniRtcVideoCodecH264;
  return &g_fake_peer;
}
MiniRtcPeerPtr *MiniRtcCreatePeerWithVideoCodec(const MiniRtcParams *params,
                                                const char *,
                                                MiniRtcVideoCodec codec) {
  g_rtc.params = *params;
  g_rtc.created_codec = codec;
  return &g_fake_peer;
}
MiniRtcPeerPtr *MiniRtcCreatePeerWithNetworkProxy(const MiniRtcParams *params,
                                                  const char *,
                                                  MiniRtcVideoCodec codec,
                                                  const MiniRtcNetworkProxy *) {
  g_rtc.params = *params;
  g_rtc.created_codec = codec;
  return &g_fake_peer;
}
int MiniRtcSetDiagnosticDirectory(MiniRtcPeerPtr *, const char *) { return 0; }
int MiniRtcSetIcePathCacheDirectory(MiniRtcPeerPtr *, const char *) {
  return 0;
}
int MiniRtcAddAudioStream(MiniRtcPeerPtr *, const char *) { return 0; }
int MiniRtcAddDataStream(MiniRtcPeerPtr *, const char *stream, bool) {
  g_rtc.registered_data_streams.emplace_back(stream);
  return 0;
}
int MiniRtcInit(MiniRtcPeerPtr *) { return 0; }
int MiniRtcJoinConnection(MiniRtcPeerPtr *, const char *) {
  g_rtc.joined = true;
  return 0;
}
int MiniRtcLeaveConnection(MiniRtcPeerPtr *, const char *) { return 0; }
void MiniRtcDestroyPeer(MiniRtcPeerPtr **p) {
  if (p) *p = nullptr;
  g_rtc.destroyed = true;
}
int MiniRtcSendReliableDataFrame(MiniRtcPeerPtr *, const char *data,
                                 size_t size, const char *stream) {
  if (std::string(stream) == crossdesk::kShellStream) {
    if (g_rtc.on_shell_send) {
      return g_rtc.on_shell_send(data, size);
    }
    if (g_rtc.next_shell_send_rc != 0) {
      const int rc = g_rtc.next_shell_send_rc;
      g_rtc.next_shell_send_rc = 0;
      return rc;
    }
  }
  g_rtc.sent_frames.emplace_back(stream, std::string(data, size));
  return 0;
}
int MiniRtcRequestRemoteVideoKeyFrame(MiniRtcPeerPtr *, const char *, size_t,
                                      const char *) {
  return 0;
}
} // extern "C"

namespace {

void TestProbeSessionFullTelemetryAndControlMessages() {
  using namespace crossdesk;
  g_rtc = {};

  SessionOptions opts{};
  opts.log_directory = "/tmp";
  opts.probe_mode = true;
  opts.video_codec = "av1";
  opts.target_fps = 60;

  ControllerSession session;
  session.Connect(opts, "123456789", "pw123");
  CHECK(g_rtc.created_codec == MiniRtcVideoCodecAV1);
  CHECK(g_rtc.params.av1_encoding == true);
  CHECK(g_rtc.params.video_frame_rate == 60);
  CHECK(g_rtc.params.on_receive_video_frame != nullptr);
  CHECK(g_rtc.params.on_receive_encoded_video == nullptr);
  CHECK(g_rtc.params.on_receive_audio_buffer == nullptr);

  // Verify "shell" reliable data stream is registered
  bool has_shell_stream = false;
  for (const auto &s : g_rtc.registered_data_streams) {
    if (s == "shell") has_shell_stream = true;
  }
  CHECK(has_shell_stream);

  // Signaling reconnecting once -> reconnect_count == 1, then connected
  const char cid[] = "cli-123456789";
  g_rtc.params.on_signal_status(MiniRtcSignalReconnecting, cid,
                                std::strlen(cid), g_rtc.params.user_data);
  g_rtc.params.on_signal_status(MiniRtcSignalConnected, cid, std::strlen(cid),
                                g_rtc.params.user_data);
  session.Tick();
  CHECK(g_rtc.joined);

  // Connection established
  g_rtc.params.on_connection_status(MiniRtcConnectionConnected, "123456789", 9,
                                    g_rtc.params.user_data);
  session.Tick();
  CHECK(session.Connected());

  // Verify hello declared supports_privacy_screen == true & brand "CrossDeck CLI"
  CHECK(!g_rtc.sent_frames.empty());
  RemoteAction hello_rx{};
  CHECK(hello_rx.from_json(g_rtc.sent_frames[0].second));
  CHECK(hello_rx.type == host_infomation);
  CHECK(std::string(hello_rx.i.host_name) == "CrossDeck CLI");
  CHECK(hello_rx.i.supports_privacy_screen == true);
  CHECK(hello_rx.i.supports_video_codec_status == true);
  FreeRemoteAction(hello_rx);

  // Host sends HostInfo + PrivacyStatus(10) + ScreenLockStatus(37) +
  // VideoCodecStatus(14) + ServiceStatus(5)
  auto host_info =
      MakeHostInformation("MacMini-M4", {{"Display 0", 0, 0, 1920, 1080}}, true,
                          "1.8.5-1", HostPlatform::MacOS);
  std::string hi_json = host_info.to_json();
  FreeRemoteAction(host_info);
  g_rtc.params.on_receive_data_buffer(hi_json.data(), hi_json.size(),
                                      "123456789", 9, kControlStream,
                                      std::strlen(kControlStream),
                                      g_rtc.params.user_data);

  RemoteAction priv{};
  priv.type = privacy_status;
  priv.ps = {};
  priv.ps.state = PrivacyState::on;
  priv.ps.supported = true;
  priv.ps.input_block_supported = true;
  priv.ps.overlay_active = true;
  priv.ps.input_blocked = true;
  priv.ps.remote_paused = false;
  priv.ps.physical_displays_off = true;
  priv.ps.lock_screen_supported = true;
  priv.ps.revision = 7;
  std::strcpy(priv.ps.reason, "active");
  const auto priv_json = priv.to_json();
  g_rtc.params.on_receive_data_buffer(priv_json.data(), priv_json.size(),
                                      "123456789", 9, kControlStream,
                                      std::strlen(kControlStream),
                                      g_rtc.params.user_data);

  RemoteAction lock{};
  lock.type = screen_lock_status;
  lock.screen_lock_st.locked = true;
  lock.screen_lock_st.unlockable = true;
  lock.screen_lock_st.password_supported = true;
  lock.screen_lock_st.revision = 3;
  std::strcpy(lock.screen_lock_st.platform, "macos");
  std::strcpy(lock.screen_lock_st.reason, "screensaver");
  const auto lock_json = lock.to_json();
  g_rtc.params.on_receive_data_buffer(lock_json.data(), lock_json.size(),
                                      "123456789", 9, kControlStream,
                                      std::strlen(kControlStream),
                                      g_rtc.params.user_data);

  RemoteAction vcs{};
  vcs.type = video_codec_status;
  vcs.vcs = {};
  std::strcpy(vcs.vcs.encoder, "VideoToolbox AV1");
  std::strcpy(vcs.vcs.capture_method, "ScreenCaptureKit");
  const auto vcs_json = vcs.to_json();
  g_rtc.params.on_receive_data_buffer(vcs_json.data(), vcs_json.size(),
                                      "123456789", 9, kControlStream,
                                      std::strlen(kControlStream),
                                      g_rtc.params.user_data);

  RemoteAction svc{};
  svc.type = service_status;
  svc.ss = {};
  svc.ss.available = true;
  std::strcpy(svc.ss.interactive_stage, "desktop");
  const auto svc_json = svc.to_json();
  g_rtc.params.on_receive_data_buffer(svc_json.data(), svc_json.size(),
                                      "123456789", 9, kControlStream,
                                      std::strlen(kControlStream),
                                      g_rtc.params.user_data);

  session.Tick();

  // Simulate ICE route changes: unknown -> relay -> p2p -> relay (degrade)
  MiniRtcNetTrafficStats s1 = MiniRtcEmptyNetTrafficStats();
  s1.rtt_ms = 42.5;
  s1.srtp_active = true;
  s1.video_inbound_stats.bitrate = 4800000;
  s1.video_inbound_stats.rtp_packet_count = 1200;
  s1.video_inbound_stats.loss_rate = 0.005f;
  std::strcpy(s1.relay_protocol, "UDP");
  std::strcpy(s1.local_candidate_type, "relay");
  std::strcpy(s1.remote_candidate_type, "srflx");
  std::strcpy(s1.local_nat_type, "cone");
  std::strcpy(s1.remote_nat_type, "linear-symmetric");
  std::strcpy(s1.punch_strategy, "birthday");
  std::strcpy(s1.punch_stage, "probing");
  s1.punch_epoch = 2;
  s1.punch_elapsed_ms = 850;
  s1.punch_firewall_blocked = false;
  std::strcpy(s1.port_mapping_protocol, "PCP");
  s1.port_mapping_injected = true;
  s1.path_mtu = 1420;
  s1.roam_rebind_count = 1;
  std::strcpy(s1.video_decoder, "dav1d");
  g_rtc.params.on_net_status_report("cli", 3, MiniRtcTraversalRelay, &s1,
                                    "123456789", 9, g_rtc.params.user_data);

  MiniRtcNetTrafficStats s2 = s1;
  s2.rtt_ms = 14.0;
  s2.relay_protocol[0] = '\0';
  std::strcpy(s2.p2p_transport, "UDP");
  std::strcpy(s2.local_candidate_type, "srflx");
  std::strcpy(s2.remote_candidate_type, "srflx");
  std::strcpy(s2.punch_stage, "succeeded");
  g_rtc.params.on_net_status_report("cli", 3, MiniRtcTraversalP2P, &s2,
                                    "123456789", 9, g_rtc.params.user_data);

  MiniRtcNetTrafficStats s3 = s2;
  s3.route_degrade_count = 1;
  std::strcpy(s3.route_degrade_reason, "silent-blackhole");
  std::strcpy(s3.local_candidate_type, "relay");
  g_rtc.params.on_net_status_report("cli", 3, MiniRtcTraversalRelay, &s3,
                                    "123456789", 9, g_rtc.params.user_data);

  // Submit one video frame on display 0 (zero-copy probe_mode)
  MiniRtcVideoFrame vf{};
  vf.width = 2560;
  vf.height = 1440;
  vf.received_timestamp = 5000000;
  vf.decoded_timestamp = 5003200;
  const std::string display0 = "Display1";
  g_rtc.params.on_receive_video_frame(&vf, "123456789", 9, display0.c_str(),
                                      display0.size(), g_rtc.params.user_data);

  // Verify ALL 25 required Status() metrics + control statuses + route timeline!
  const auto st = session.Status();
  const auto &net = st["network"];
  CHECK(std::fabs(net["loss_rate"].get<double>() - 0.005) < 1e-4);
  CHECK(net["video_rtp_packet_count"] == 1200);
  CHECK(net["video_bitrate_bps"] == 4800000);
  CHECK(net["route_degrade_count"] == 1);
  CHECK(net["route_degrade_reason"] == "silent-blackhole");
  CHECK(net["local_nat_type"] == "cone");
  CHECK(net["remote_nat_type"] == "linear-symmetric");
  CHECK(net["punch_strategy"] == "birthday");
  CHECK(net["punch_stage"] == "succeeded");
  CHECK(net["punch_epoch"] == 2);
  CHECK(net["punch_elapsed_ms"] == 850);
  CHECK(net["punch_firewall_blocked"] == false);
  CHECK(net["port_mapping_protocol"] == "PCP");
  CHECK(net["port_mapping_injected"] == true);
  CHECK(net["path_mtu"] == 1420);
  CHECK(net["roam_rebind_count"] == 1);
  CHECK(net["srtp_active"] == true);
  CHECK(net["video_decoder"] == "dav1d");
  CHECK(st["connected_ms"].is_number());
  CHECK(st["first_frame_ms"].is_number());
  CHECK(st["decode_fps"].get<double>() > 0.0);
  CHECK(st["rx_fps"].get<double>() > 0.0);
  CHECK(st["frame_width"] == 2560);
  CHECK(st["frame_height"] == 1440);
  CHECK(st["reconnect_count"] == 1);

  CHECK(st["privacy_status"]["state"] == "on");
  CHECK(st["privacy_status"]["overlay_active"] == true);
  CHECK(st["privacy_status"]["physical_displays_off"] == true);
  CHECK(st["screen_lock_status"]["locked"] == true);
  CHECK(st["screen_lock_status"]["platform"] == "macos");
  CHECK(st["video_codec_status"]["encoder"] == "VideoToolbox AV1");
  CHECK(st["service_status"]["available"] == true);

  const auto rc = session.TakeRouteChanges();
  CHECK(rc.size() == 3);
  CHECK(rc[0].from_traversal_name == "unknown" &&
        rc[0].to_traversal_name == "relay" &&
        rc[0].reason == "initial_selection");
  CHECK(rc[1].from_traversal_name == "relay" &&
        rc[1].to_traversal_name == "p2p" && rc[1].reason == "p2p_upgrade");
  CHECK(rc[2].from_traversal_name == "p2p" &&
        rc[2].to_traversal_name == "relay" &&
        rc[2].reason == "silent-blackhole");

  CHECK(session.TakePrivacyEvents().size() == 1);
  CHECK(session.TakeScreenLockEvents().size() == 1);

  session.Disconnect();
}

void TestShellOnlySessionAndShellStreamFastPath() {
  using namespace crossdesk;
  g_rtc = {};

  SessionOptions opts{};
  opts.log_directory = "/tmp";
  opts.shell_only = true;
  opts.fps = 0;

  ControllerSession session;
  session.Connect(opts, "987654321", "pw456");
  // Zero video/audio callbacks registered in shell_only mode!
  CHECK(g_rtc.params.on_receive_video_frame == nullptr);
  CHECK(g_rtc.params.on_receive_encoded_video == nullptr);
  CHECK(g_rtc.params.on_receive_audio_buffer == nullptr);
  CHECK(g_rtc.params.disable_receiver_padding_probing == true);

  const char cid[] = "cli-987654321";
  g_rtc.params.on_signal_status(MiniRtcSignalConnected, cid, std::strlen(cid),
                                g_rtc.params.user_data);
  session.Tick();
  g_rtc.params.on_connection_status(MiniRtcConnectionConnected, "987654321", 9,
                                    g_rtc.params.user_data);
  session.Tick();

  // Verify hello carries shell_only == true!
  CHECK(g_rtc.sent_frames.size() == 1);
  auto parsed = nlohmann::json::parse(g_rtc.sent_frames[0].second);
  CHECK(parsed["host_info"]["shell_only"] == true);

  // Verify host_info with supports_remote_shell/remote_shell_allowed/default
  auto host_info_act =
      MakeHostInformation("LinuxBox", {}, false, "1.8.5-1", HostPlatform::Linux);
  auto host_msg = nlohmann::json::parse(host_info_act.to_json());
  FreeRemoteAction(host_info_act);
  host_msg["host_info"]["supports_remote_shell"] = true;
  host_msg["host_info"]["remote_shell_allowed"] = true;
  host_msg["host_info"]["remote_shell_default"] = "bash";
  const std::string hm = host_msg.dump();
  g_rtc.params.on_receive_data_buffer(hm.data(), hm.size(), "987654321", 9,
                                      kControlStream,
                                      std::strlen(kControlStream),
                                      g_rtc.params.user_data);
  session.Tick();
  CHECK(session.HostInfoReceived());
  CHECK(session.SupportsRemoteShell());
  CHECK(session.RemoteShellAllowed());
  CHECK(session.RemoteShellDefault() == "bash");

  // Direct kShellStream callback & SendShellFrame backpressure (-3) pass-through
  std::string rx_shell;
  session.SetShellFrameCallback([&](const uint8_t *d, size_t n) {
    rx_shell.assign(reinterpret_cast<const char *>(d), n);
  });
  const char payload[] = "SH\x01\x05test";
  g_rtc.params.on_receive_data_buffer(payload, sizeof(payload) - 1, "987654321",
                                      9, "shell", 5, g_rtc.params.user_data);
  CHECK(rx_shell == std::string(payload, sizeof(payload) - 1));

  g_rtc.next_shell_send_rc = MiniRtcSendWouldBlock;
  CHECK(session.SendShellFrame(reinterpret_cast<const uint8_t *>("abc"), 3) ==
        MiniRtcSendWouldBlock);
  CHECK(session.SendShellFrame(reinterpret_cast<const uint8_t *>("abc"), 3) ==
        0);

  session.SetShellFrameCallback(nullptr);
  session.Disconnect();
}

#if defined(__linux__) && !defined(__ANDROID__)
void TestRealEndToEndCliClientControllerSessionAndHostPty() {
  using namespace crossdesk;
  using namespace crossdesk::cli::shell;
  using namespace crossdesk::shell_protocol;
  using Clock = std::chrono::steady_clock;

  g_rtc = {};

  // Full-duplex async kShellStream bridge faithfully simulating MiniRTC SCTP
  // transport in both directions with injectable MiniRtcSendWouldBlock (-3)
  // backpressure and zero synchronous lock re-entrancy.
  struct FullDuplexShellWire {
    std::mutex c2h_mu;
    std::condition_variable c2h_cv;
    std::deque<std::string> c2h_queue;
    bool c2h_stop = false;
    std::thread c2h_thread;

    std::mutex h2c_mu;
    std::condition_variable h2c_cv;
    std::deque<std::string> h2c_queue;
    bool h2c_stop = false;
    std::thread h2c_thread;

    std::atomic<int> c2h_would_block_budget{0};
    std::atomic<int> h2c_would_block_budget{0};
    std::atomic<uint64_t> c2h_window_updates{0};
    std::atomic<uint64_t> c2h_delivered{0};
    std::atomic<uint64_t> h2c_delivered{0};

    int SendClientToHost(const char *data, size_t size) {
      int prev = c2h_would_block_budget.load(std::memory_order_relaxed);
      while (prev > 0) {
        if (c2h_would_block_budget.compare_exchange_weak(prev, prev - 1)) {
          return MiniRtcSendWouldBlock;
        }
      }
      {
        std::lock_guard lock(c2h_mu);
        if (c2h_stop) return -1;
        c2h_queue.emplace_back(data, size);
      }
      c2h_cv.notify_one();
      return 0;
    }

    int SendHostToClient(const char *data, size_t size) {
      FrameView fv{};
      if (DecodeFrame(data, size, &fv) && fv.header.type == FrameType::Stdout &&
          fv.payload_size > 0) {
        int prev = h2c_would_block_budget.load(std::memory_order_relaxed);
        while (prev > 0) {
          if (h2c_would_block_budget.compare_exchange_weak(prev, prev - 1)) {
            return ShellRuntime::kSendWouldBlock;
          }
        }
      }
      {
        std::lock_guard lock(h2c_mu);
        if (h2c_stop) return -1;
        h2c_queue.emplace_back(data, size);
      }
      h2c_cv.notify_one();
      return 0;
    }

    void Start(ShellRuntime *host_rt) {
      c2h_thread = std::thread([this, host_rt]() {
        while (true) {
          std::string frame;
          {
            std::unique_lock lock(c2h_mu);
            c2h_cv.wait(lock, [this]() { return c2h_stop || !c2h_queue.empty(); });
            if (c2h_queue.empty()) break;
            frame = std::move(c2h_queue.front());
            c2h_queue.pop_front();
          }
          FrameView fv{};
          if (DecodeFrame(frame.data(), frame.size(), &fv) &&
              fv.header.type == FrameType::WindowUpdate) {
            c2h_window_updates.fetch_add(1, std::memory_order_relaxed);
          }
          host_rt->OnHostFrame("cli-987654321", frame.data(), frame.size());
          c2h_delivered.fetch_add(1, std::memory_order_release);
        }
      });
      h2c_thread = std::thread([this]() {
        while (true) {
          std::string frame;
          {
            std::unique_lock lock(h2c_mu);
            h2c_cv.wait(lock, [this]() { return h2c_stop || !h2c_queue.empty(); });
            if (h2c_queue.empty()) break;
            frame = std::move(h2c_queue.front());
            h2c_queue.pop_front();
          }
          if (g_rtc.params.on_receive_data_buffer) {
            g_rtc.params.on_receive_data_buffer(
                frame.data(), frame.size(), "987654321", 9, kShellStream,
                std::strlen(kShellStream), g_rtc.params.user_data);
          }
          h2c_delivered.fetch_add(1, std::memory_order_release);
        }
      });
    }

    void WaitClientToHostDrained(int timeout_ms = 3000) {
      const auto deadline = Clock::now() + std::chrono::milliseconds(timeout_ms);
      while (Clock::now() < deadline) {
        {
          std::lock_guard lock(c2h_mu);
          if (c2h_queue.empty()) return;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
      }
    }

    void StopClientToHost() {
      {
        std::lock_guard lock(c2h_mu);
        c2h_stop = true;
      }
      c2h_cv.notify_all();
      if (c2h_thread.joinable()) c2h_thread.join();
    }

    void StopHostToClient() {
      {
        std::lock_guard lock(h2c_mu);
        h2c_stop = true;
      }
      h2c_cv.notify_all();
      if (h2c_thread.joinable()) h2c_thread.join();
    }
  } wire;

  ShellRuntime host_runtime(
      [&wire](const std::string &, const char *data, size_t size) -> int {
        return wire.SendHostToClient(data, size);
      });
  host_runtime.SetHostPolicy(RemoteShellMode::Enabled);
  const auto host_caps = host_runtime.QueryHostCapabilities();
  CHECK(host_caps.supported);
  CHECK(host_caps.allowed);
  CHECK(!host_caps.default_shell.empty());

  g_rtc.on_shell_send = [&wire](const char *data, size_t size) -> int {
    return wire.SendClientToHost(data, size);
  };
  wire.Start(&host_runtime);

  SessionOptions opts{};
  opts.log_directory = "/tmp";
  opts.shell_only = true;
  opts.fps = 0;

  ControllerSession session;
  session.Connect(opts, "987654321", "pw-e2e");
  CHECK(g_rtc.params.on_receive_video_frame == nullptr);

  const char cid[] = "cli-987654321";
  g_rtc.params.on_signal_status(MiniRtcSignalConnected, cid, std::strlen(cid),
                                g_rtc.params.user_data);
  session.Tick();
  g_rtc.params.on_connection_status(MiniRtcConnectionConnected, "987654321", 9,
                                    g_rtc.params.user_data);
  session.Tick();
  CHECK(session.Connected());

  // Deliver HostInfo built from real ShellRuntime capabilities.
  auto host_info_act = MakeHostInformation("LinuxE2EHost", {}, false, "1.8.5-1",
                                           HostPlatform::Linux);
  host_info_act.i.supports_remote_shell = host_caps.supported;
  host_info_act.i.remote_shell_allowed = host_caps.allowed;
  std::snprintf(host_info_act.i.remote_shell_default,
                sizeof(host_info_act.i.remote_shell_default), "%s",
                host_caps.default_shell.c_str());
  const std::string hi_json = host_info_act.to_json();
  FreeRemoteAction(host_info_act);
  g_rtc.params.on_receive_data_buffer(
      hi_json.data(), hi_json.size(), "987654321", 9, kControlStream,
      std::strlen(kControlStream), g_rtc.params.user_data);
  session.Tick();
  CHECK(session.SupportsRemoteShell());
  CHECK(session.RemoteShellAllowed());

  auto wait_until = [](auto &&pred, int timeout_ms) -> bool {
    const auto deadline = Clock::now() + std::chrono::milliseconds(timeout_ms);
    while (Clock::now() < deadline) {
      if (pred()) return true;
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return pred();
  };

  // --- Phase 1: Interactive PTY session (Open -> Opened -> bash stdout ->
  //              Resize -> Ctrl+C -> background grandchild -> Close reap) ---
  {
    ShellClientEngine client(
        1, [&session](const uint8_t *data, std::size_t size) -> int {
          return session.SendShellFrame(data, size);
        });
    session.SetShellFrameCallback(
        [&client](const uint8_t *data, std::size_t size) {
          client.OnReceiveFrame(data, size);
        });

    wire.c2h_would_block_budget.store(2, std::memory_order_relaxed);
    OpenRequest open_req{};
    open_req.shell = "bash";
    open_req.term = "xterm-256color";
    open_req.cols = 80;
    open_req.rows = 24;
    open_req.login = false;
    CHECK(client.SendOpen(open_req));
    CHECK(client.WaitForOpened(std::chrono::milliseconds(5000)));
    CHECK(client.WouldBlockCount() == 2);
    const auto opened = client.OpenedInfo();
    CHECK(opened.pid > 0);
    CHECK(opened.pty);
    CHECK(opened.platform == "linux");
    CHECK(host_runtime.ActiveSessionCount() == 1);
    const pid_t shell_pid = static_cast<pid_t>(opened.pid);

    EscapeFilter escape_filter(true, '~');
    auto send_typed = [&](std::string_view text) {
      const auto filtered = escape_filter.Process(text);
      CHECK(!filtered.disconnect);
      CHECK(!filtered.forward.empty());
      CHECK(client.SendStdin(filtered.forward.data(), filtered.forward.size(),
                             false));
      while (client.HasPendingTx()) {
        client.FlushTx();
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
      }
    };

    // Real bash command execution & stdout receipt
    send_typed("echo CLI_HOST_E2E_OK_2026\n");
    CHECK(wait_until(
        [&]() {
          return client.CapturedStdout().find("CLI_HOST_E2E_OK_2026") !=
                 std::string::npos;
        },
        4000));

    // Dynamic PTY resize -> verified via `stty size`
    const uint64_t before_resize = wire.c2h_delivered.load(std::memory_order_acquire);
    CHECK(client.SendResize(132, 43));
    while (client.HasPendingTx()) {
      client.FlushTx();
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    CHECK(wait_until(
        [&]() {
          return wire.c2h_delivered.load(std::memory_order_acquire) > before_resize;
        },
        2000));
    wire.WaitClientToHostDrained();
    send_typed("stty size\n");
    CHECK(wait_until(
        [&]() {
          return client.CapturedStdout().find("43 132") != std::string::npos;
        },
        4000));

    // Ctrl+C (0x03) interrupts foreground `sleep 30` immediately
    send_typed("sleep 30\n");
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    send_typed(std::string_view("\x03", 1));
    std::this_thread::sleep_for(std::chrono::milliseconds(80));
    send_typed("echo AFTER_CTRLC_E2E_OK\n");
    CHECK(wait_until(
        [&]() {
          return client.CapturedStdout().find("AFTER_CTRLC_E2E_OK") !=
                 std::string::npos;
        },
        4000));

    // Spawn background grandchild process inside PTY, then trigger `~.` escape
    // and send Close -> verify entire session process tree is reaped cleanly.
    send_typed("sleep 60 & echo E2E_BG_PID=$!\n");
    pid_t bg_pid = 0;
    CHECK(wait_until(
        [&]() {
          const std::string out = client.CapturedStdout();
          const std::string marker = "E2E_BG_PID=";
          std::size_t pos = 0;
          while ((pos = out.find(marker, pos)) != std::string::npos) {
            pos += marker.size();
            if (pos < out.size() &&
                std::isdigit(static_cast<unsigned char>(out[pos]))) {
              std::size_t end = pos;
              while (end < out.size() &&
                     std::isdigit(static_cast<unsigned char>(out[end]))) {
                ++end;
              }
              bg_pid = static_cast<pid_t>(std::stol(out.substr(pos, end - pos)));
              return bg_pid > 0;
            }
          }
          return false;
        },
        4000));

    const auto esc = escape_filter.Process("\r~.");
    CHECK(esc.disconnect);
    CHECK(client.SendClose("client_escape_disconnect"));
    while (client.HasPendingTx()) {
      client.FlushTx();
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }

    CHECK(wait_until([&]() { return host_runtime.ActiveSessionCount() == 0; },
                     4000));
    auto is_dead = [](pid_t pid) {
      for (int i = 0; i < 60; ++i) {
        if (::kill(pid, 0) != 0 && errno == ESRCH) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
      }
      return false;
    };
    CHECK(is_dead(shell_pid));
    CHECK(is_dead(bg_pid));
    session.SetShellFrameCallback(nullptr);
  }

  // --- Phase 2: Exec separated stdout/stderr + exact exit_code=37 +
  //              bidirectional -3 backpressure ---
  {
    ShellClientEngine exec_client(
        2, [&session](const uint8_t *data, std::size_t size) -> int {
          return session.SendShellFrame(data, size);
        });
    session.SetShellFrameCallback(
        [&exec_client](const uint8_t *data, std::size_t size) {
          exec_client.OnReceiveFrame(data, size);
        });

    wire.c2h_would_block_budget.store(1, std::memory_order_relaxed);
    wire.h2c_would_block_budget.store(2, std::memory_order_relaxed);
    ExecRequest req{};
    req.shell = "sh";
    req.command = "echo E2E_STDOUT_LINE; echo E2E_STDERR_LINE >&2; exit 37";
    req.timeout_sec = 10;
    CHECK(exec_client.SendExec(req));

    CHECK(wait_until(
        [&]() {
          exec_client.FlushTx();
          return exec_client.HasExited();
        },
        5000));
    CHECK(exec_client.ExitInfo().exit_code == 37);
    CHECK(!exec_client.ExitInfo().timed_out);
    CHECK(exec_client.CapturedStdout() == "E2E_STDOUT_LINE\n");
    CHECK(exec_client.CapturedStderr() == "E2E_STDERR_LINE\n");
    CHECK(exec_client.WouldBlockCount() == 1);
    session.SetShellFrameCallback(nullptr);
  }

  // --- Phase 3: High-volume Exec (>80 KiB) under Host->Client -3 backpressure
  //              verifying 0 byte loss + WindowUpdate flow-control feedback ---
  {
    ShellClientEngine bulk_client(
        3, [&session](const uint8_t *data, std::size_t size) -> int {
          return session.SendShellFrame(data, size);
        });
    session.SetShellFrameCallback(
        [&bulk_client](const uint8_t *data, std::size_t size) {
          bulk_client.OnReceiveFrame(data, size);
        });

    wire.c2h_window_updates.store(0, std::memory_order_relaxed);
    wire.h2c_would_block_budget.store(5, std::memory_order_relaxed);
    ExecRequest req{};
    req.shell = "sh";
    req.command =
        "i=1; while [ $i -le 2200 ]; do "
        "echo BULK_LINE_0123456789ABCDEF_$i; i=$((i+1)); done";
    req.timeout_sec = 15;
    CHECK(bulk_client.SendExec(req));

    CHECK(wait_until(
        [&]() {
          bulk_client.FlushTx();
          return bulk_client.HasExited();
        },
        10000));
    while (bulk_client.HasPendingTx()) {
      bulk_client.FlushTx();
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    wire.WaitClientToHostDrained();

    std::string expected;
    expected.reserve(80000);
    for (int i = 1; i <= 2200; ++i) {
      expected += "BULK_LINE_0123456789ABCDEF_" + std::to_string(i) + "\n";
    }
    CHECK(bulk_client.ExitInfo().exit_code == 0);
    CHECK(bulk_client.CapturedStdout() == expected);
    CHECK(bulk_client.CapturedStderr().empty());
    CHECK(wire.h2c_would_block_budget.load(std::memory_order_relaxed) == 0);
    CHECK(wire.c2h_window_updates.load(std::memory_order_relaxed) >= 1);
    session.SetShellFrameCallback(nullptr);
  }

  // Clean ordered shutdown (no dangling callbacks or worker threads).
  wire.StopClientToHost();
  host_runtime.Shutdown();
  wire.StopHostToClient();
  session.Disconnect();
  g_rtc.on_shell_send = nullptr;
}
#endif // defined(__linux__) && !defined(__ANDROID__)

} // namespace

int main() {
  TestProbeSessionFullTelemetryAndControlMessages();
  TestShellOnlySessionAndShellStreamFastPath();
#if defined(__linux__) && !defined(__ANDROID__)
  TestRealEndToEndCliClientControllerSessionAndHostPty();
#endif
  std::cout << "ALL CONTROLLER SESSION TELEMETRY & SHELL STREAM TESTS PASSED\n";
  return 0;
}
