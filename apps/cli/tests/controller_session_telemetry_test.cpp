/*
 * Copyright (c) 2026 by CrossDeck contributors, All Rights Reserved.
 */

#include "controller_diagnostics.h"
#include "controller_session.h"
#include <remote_action.h>
#include <stream_names.h>

#include <chrono>
#include <cmath>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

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
  if (std::string(stream) == "shell" && g_rtc.next_shell_send_rc != 0) {
    const int rc = g_rtc.next_shell_send_rc;
    g_rtc.next_shell_send_rc = 0;
    return rc;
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

} // namespace

int main() {
  TestProbeSessionFullTelemetryAndControlMessages();
  TestShellOnlySessionAndShellStreamFastPath();
  std::cout << "ALL CONTROLLER SESSION TELEMETRY & SHELL STREAM TESTS PASSED\n";
  return 0;
}
