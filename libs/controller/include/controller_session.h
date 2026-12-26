/*
 * @Author: DI JUNKUN
 * @Date: 2026-10-30
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _CONTROLLER_SESSION_H_
#define _CONTROLLER_SESSION_H_

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <controller_files.h>
#include <cstddef>
#include <cstdint>
#include <first_frame_retry.h>
#include <deque>
#include <functional>
#include <minirtc.h>
#include <mutex>
#include <map>
#include <nlohmann/json.hpp>
#include <optional>
#include <remote_action.h>
#include <web_clipboard_protocol.h>
#include <set>
#include <string>
#include <vector>

namespace crossdesk {
struct AudioFrame {
  uint64_t generation = 0, sequence = 0;
  std::vector<uint8_t> pcm;
};
struct EncodedVideoFrame {
  std::vector<uint8_t> data;
  uint64_t generation = 0, sequence = 0, timestamp_us = 0;
  bool key = false;
};
struct DecodedFrame {
  unsigned width = 0, height = 0;
  uint64_t generation = 0, frame_id = 0;
  std::chrono::steady_clock::time_point queued;
  std::vector<uint8_t> nv12;
};
struct FrameTelemetry {
  uint64_t received = 0;
  uint64_t replaced = 0;
  uint64_t invalid = 0;
  unsigned width = 0;
  unsigned height = 0;
  double rx_fps = 0.0;
  double decode_fps = 0.0;
  double avg_fps = 0.0;
  double first_frame_ms = -1.0;
  double decode_ms = -1.0;
  double avg_decode_ms = -1.0;
  bool probe_mode = false;
};
// One replaceable pending picture; Take transfers ownership to the consumer.
// Callback memory is copied synchronously. Native descriptors never escape.
class LatestFrame {
public:
  void SetProbeMode(bool enabled);
  bool ProbeMode() const;
  void MarkSessionStart(std::chrono::steady_clock::time_point started);
  bool Submit(const MiniRtcVideoFrame &, uint64_t generation);
  bool SubmitAt(const MiniRtcVideoFrame &, uint64_t generation,
                std::chrono::steady_clock::time_point now);
  // Recycle the caller's old buffer only when a new frame is available.
  std::optional<DecodedFrame> Take(DecodedFrame *recycle = nullptr);
  void Reset(uint64_t generation);
  FrameTelemetry Telemetry() const;
  FrameTelemetry TelemetryAt(std::chrono::steady_clock::time_point now) const;
  nlohmann::json Stats() const;

private:
  FrameTelemetry TelemetryLocked(std::chrono::steady_clock::time_point now) const;
  mutable std::mutex mutex_;
  std::optional<DecodedFrame> pending_;
  std::vector<uint8_t> spare_;
  uint64_t generation_ = 0, received_ = 0, dropped_ = 0, invalid_ = 0;
  bool probe_mode_ = false;
  unsigned last_width_ = 0, last_height_ = 0;
  std::optional<std::chrono::steady_clock::time_point> session_started_;
  std::optional<std::chrono::steady_clock::time_point> first_frame_at_;
  double first_frame_ms_ = -1.0;
  double last_decode_ms_ = -1.0;
  double decode_ms_sum_ = 0.0;
  uint64_t decode_ms_count_ = 0;
  std::deque<std::chrono::steady_clock::time_point> rx_window_;
  std::deque<std::chrono::steady_clock::time_point> decode_window_;
};
struct SessionOptions {
  std::string host = "api.crossdesk.cn", log_directory;
  int port = 9099, display = 0, fps = 8;
  int preview_width = 1920, preview_height = 1080;
  int quality = 2, max_bitrate_bps = 6000000;
  bool hardware_acceleration = false;
  bool force_relay = false;
  bool tunnel_only = false;
  bool probe_mode = false;
  std::string video_codec = "h264";
  int target_fps = 0;
  bool shell_only = false;
  std::chrono::seconds timeout{30};
  std::string diagnostic_directory;
  std::string network_proxy, proxy_username, proxy_password;
  std::string cache_directory;
};
struct RemotePortForwardCapabilities {
  bool host_info_received = false;
  bool supports_port_forward = false;
  bool port_forward_allowed = false;
  bool port_forward_lan_allowed = false;
  int port_forward_version = 0;
};
struct RemoteShellCapabilities {
  bool host_info_received = false;
  bool supports_remote_shell = false;
  bool remote_shell_allowed = false;
  std::string remote_shell_default;
};
struct RouteChangeEvent {
  int64_t timestamp_ms = 0;
  int64_t unix_timestamp_ms = 0;
  int from_traversal = int(MiniRtcTraversalUnknown);
  int to_traversal = int(MiniRtcTraversalUnknown);
  std::string from_traversal_name = "unknown";
  std::string to_traversal_name = "unknown";
  std::string local_candidate_type;
  std::string remote_candidate_type;
  std::string relay_protocol;
  std::string p2p_transport;
  std::string reason;
  uint32_t route_degrade_count = 0;
};
struct PrivacyTelemetry {
  bool received = false;
  std::string state = "unknown";
  bool supported = false;
  bool input_block_supported = false;
  bool overlay_active = false;
  bool input_blocked = false;
  bool remote_paused = false;
  bool physical_displays_off = false;
  bool lock_screen_supported = false;
  uint32_t revision = 0;
  uint32_t local_unlock_revision = 0;
  std::string reason;
  int64_t timestamp_ms = 0;
};
struct ScreenLockTelemetry {
  bool received = false;
  bool locked = false;
  bool unlockable = false;
  bool password_supported = false;
  bool pin_supported = false;
  uint8_t default_mode = 0;
  uint32_t cooldown_remaining_ms = 0;
  uint32_t revision = 0;
  std::string platform;
  std::string reason;
  int64_t timestamp_ms = 0;
};
struct VideoCodecTelemetry {
  bool received = false;
  std::string encoder;
  std::string capture_method;
  std::string hevc_timeout_stream;
};
struct ServiceStatusTelemetry {
  bool received = false;
  bool available = false;
  std::string interactive_stage;
};
// All public methods except the destructor run on one owner thread. Call Tick
// regularly. Library callbacks only enqueue bounded events or copy one frame.
class ControllerSession {
public:
  using TunnelFrameCallback = std::function<void(const uint8_t *, size_t)>;
  using ShellFrameCallback = std::function<void(const uint8_t *, size_t)>;
  ControllerSession() = default;
  ~ControllerSession();
  void Connect(SessionOptions options, std::string device,
               std::string password);
  void Tick();
  void Disconnect();
  // Thread-safe fast path for kTunnelStream frames; forwards the underlying
  // MiniRtcSendReliableDataFrame return code verbatim (including
  // MiniRtcSendWouldBlock = -3 for backpressure).
  int SendTunnelFrame(const uint8_t *data, size_t size);
  // Registers a direct callback invoked from MiniRTC's receive callback for
  // kTunnelStream frames, bypassing the bounded 64-slot events_ queue.
  void SetTunnelFrameCallback(TunnelFrameCallback callback);
  // Thread-safe fast path for kShellStream frames; forwards
  // MiniRtcSendReliableDataFrame return code verbatim.
  int SendShellFrame(const uint8_t *data, size_t size);
  // Registers a direct callback invoked from MiniRTC's receive callback for
  // kShellStream frames, bypassing the bounded 64-slot events_ queue.
  void SetShellFrameCallback(ShellFrameCallback callback);
  // Drives Tick() on the owner thread until remote HostInfo arrives, the
  // session finishes, cancel_flag becomes non-zero, or timeout expires.
  bool WaitForHostInfo(std::chrono::milliseconds timeout,
                       const std::atomic<int> *cancel_flag = nullptr);
  void WaitForEvents(std::chrono::milliseconds timeout);
  bool HostInfoReceived() const { return host_info_received_; }
  bool SupportsPortForward() const { return supports_port_forward_; }
  bool PortForwardAllowed() const { return port_forward_allowed_; }
  bool PortForwardLanAllowed() const { return port_forward_lan_allowed_; }
  int PortForwardVersion() const { return port_forward_version_; }
  RemotePortForwardCapabilities PortForwardCapabilities() const;
  bool SupportsRemoteShell() const { return supports_remote_shell_; }
  bool RemoteShellAllowed() const { return remote_shell_allowed_; }
  const std::string &RemoteShellDefault() const { return remote_shell_default_; }
  RemoteShellCapabilities ShellCapabilities() const;
  std::vector<RouteChangeEvent> TakeRouteChanges();
  std::vector<PrivacyTelemetry> TakePrivacyEvents();
  std::vector<ScreenLockTelemetry> TakeScreenLockEvents();
  FrameTelemetry FrameMetrics() const { return frames_.Telemetry(); }
  PrivacyTelemetry PrivacyStatus() const;
  ScreenLockTelemetry ScreenLockStatus() const;
  VideoCodecTelemetry VideoCodecInfo() const;
  ServiceStatusTelemetry ServiceStatusInfo() const;
  bool RequestPrivacyStatus();
  const std::string &Error() const { return error_; }
  bool SelectDisplay(int index, bool preserve_input = false);
  void SetVideoOutput(bool enabled, bool request_keyframe = false);
  std::optional<EncodedVideoFrame> TakeEncodedVideo();
  void SetPreview(int fps, int width, int height, int quality = -1,
                  int max_bitrate_bps = -1);
  void SetAudio(bool enabled);
  bool AudioEnabled() const { return audio_enabled_; }
  std::optional<AudioFrame> TakeAudio();
  void SetControl(bool enabled);
  void ReleaseInput();
  void ReleaseActionInput();
  bool KeyPressed(int key) const { return keys_.count(key) != 0; }
  bool ButtonPressed(int flag) const { return buttons_.count(flag) != 0; }
  bool HasPressedInput() const { return !keys_.empty() || !buttons_.empty(); }
  bool Text(const std::string &utf8);
  bool Key(int key, bool down);
  bool Pointer(float x, float y, int flag, int wheel = 0);
  uint64_t RequestRemote(const std::string &method, nlohmann::json arguments = {});
  std::optional<nlohmann::json> TakeRemoteResult(uint64_t request);
  void ForgetRemoteRequest(uint64_t request) { remote_results_.erase(request); }
  uint64_t Clipboard(bool write, const std::string &text = {});
  nlohmann::json Files(const nlohmann::json &request);
  void BeginInput(bool acknowledge = true);
  std::string InputResult();
  bool InputAcknowledged() const { return remote_capabilities_.value("input_ack", nlohmann::json{}) == true; }
  std::optional<DecodedFrame> TakeFrame(DecodedFrame *recycle = nullptr);
  nlohmann::json Status() const;
  bool Connected() const { return state_ == "connected"; }
  bool ControlEnabled() const { return control_; }
  bool PreviewAccepted() const { return preview_accepted_; }
  bool SupportsPreviewFps15() const { return fps15_; }
  bool Finished() const { return state_ == "failed" || state_ == "closed"; }
  uint64_t Generation() const { return generation_; }

private:
  struct Event {
    int kind, code;
    std::string data;
  };
  void Enqueue(Event event) noexcept;
  void Fail(const char *reason);
  void ClosePeers();
  MiniRtcParams Parameters();
  bool Send(const char *stream, const std::string &payload);
  bool SendInput(const char *stream, const RemoteAction &action);
  void Preview();
  static void Signal(MiniRtcSignalStatus, const char *, size_t, void *);
  static void Connection(MiniRtcConnectionStatus, const char *, size_t, void *);
  static void Data(const char *, size_t, const char *, size_t, const char *,
                   size_t, void *);
  static void Audio(const char *, size_t, const char *, size_t,
                    const char *, size_t, void *);
  static void Video(const MiniRtcVideoFrame *, const char *, size_t,
                    const char *, size_t, void *);
  static int EncodedVideo(const uint8_t *, size_t, int64_t, const char *,
                          size_t, const char *, size_t, void *);
  static void Network(const char *, size_t, MiniRtcTraversalMode,
                      const MiniRtcNetTrafficStats *, const char *, size_t,
                      void *);
  SessionOptions options_;
  MiniRtcPeerPtr *peer_ = nullptr;
  std::string state_ = "idle", error_, device_, password_, client_id_;
  nlohmann::json remote_capabilities_ = nlohmann::json::object();
  uint64_t remote_sequence_ = 0, capability_request_ = 0;
  std::map<uint64_t, nlohmann::json> remote_results_;
  std::vector<uint64_t> input_requests_;
  std::string input_result_ = "applied";
  bool input_ack_active_ = false;
  bool input_ack_transport_ = false;
  bool clipboard_ready_ = false;
  web_clipboard::Assembler clipboard_assembler_;
  std::unique_ptr<ControllerFiles> files_;
  uint64_t generation_ = 0;
  uint32_t preview_request_ = 0, preview_ack_ = 0;
  bool control_ = false, preview_supported_ = false, resolution_ = false;
  bool high_frame_rate_ = false, fps15_ = false, bandwidth_ = false, text_supported_ = false;
  bool preview_accepted_ = false;
  bool host_info_received_ = false;
  bool supports_port_forward_ = false;
  bool port_forward_allowed_ = false;
  bool port_forward_lan_allowed_ = false;
  int port_forward_version_ = 0;
  bool supports_remote_shell_ = false;
  bool remote_shell_allowed_ = false;
  std::string remote_shell_default_;
  bool host_supports_privacy_screen_ = false;
  std::string host_name_;
  std::string host_app_version_;
  HostPlatform host_platform_ = HostPlatform::Unknown;
  std::vector<HostDisplay> displays_;
  std::set<int> keys_, buttons_;
  std::set<int> action_keys_, action_buttons_;
  float pointer_x_ = .5f, pointer_y_ = .5f;
  std::chrono::steady_clock::time_point connect_started_{};
  std::optional<std::chrono::steady_clock::time_point> connected_at_;
  double connected_ms_ = -1.0;
  uint32_t reconnect_count_ = 0;
  bool ever_connected_ = false;
  std::chrono::steady_clock::time_point deadline_;
  mutable std::mutex mutex_;
  std::condition_variable events_cv_;
  std::deque<Event> events_;
  bool stopping_ = true, overflow_ = false;
  mutable std::mutex peer_send_mutex_;
  bool tunnel_send_ready_ = false;
  bool shell_send_ready_ = false;
  mutable std::mutex tunnel_mutex_;
  std::condition_variable tunnel_cv_;
  TunnelFrameCallback tunnel_frame_callback_;
  bool tunnel_stopping_ = true;
  size_t tunnel_callbacks_in_flight_ = 0;
  mutable std::mutex shell_mutex_;
  std::condition_variable shell_cv_;
  ShellFrameCallback shell_frame_callback_;
  bool shell_stopping_ = true;
  size_t shell_callbacks_in_flight_ = 0;
  uint64_t callback_generation_ = 0;
  int callback_display_ = 0;
  bool first_frame_received_ = false;
  FirstFrameRetry first_frame_retry_;
  MiniRtcNetTrafficStats network_ = MiniRtcEmptyNetTrafficStats();
  MiniRtcTraversalMode traversal_ = MiniRtcTraversalUnknown;
  bool network_observed_ = false;
  std::deque<RouteChangeEvent> route_changes_;
  std::deque<RouteChangeEvent> pending_route_changes_;
  PrivacyTelemetry privacy_status_;
  std::deque<PrivacyTelemetry> pending_privacy_events_;
  ScreenLockTelemetry screen_lock_status_;
  std::deque<ScreenLockTelemetry> pending_screen_lock_events_;
  VideoCodecTelemetry video_codec_status_;
  ServiceStatusTelemetry service_status_;
  LatestFrame frames_;
  bool audio_enabled_ = false;
  size_t audio_bytes_ = 0;
  uint64_t audio_sequence_ = 0, audio_dropped_ = 0;
  std::deque<AudioFrame> audio_frames_;
  bool video_output_ = false, video_wait_key_ = true, video_request_key_ = false;
  size_t video_bytes_ = 0;
  uint64_t video_generation_ = 0, video_sequence_ = 0;
  std::deque<EncodedVideoFrame> video_frames_;
  std::vector<uint8_t> video_sps_, video_pps_;
  std::chrono::steady_clock::time_point video_key_requested_{};
};
nlohmann::json ParseBoundedJson(const std::string &text);
std::string SafeText(const std::string &text, size_t limit = 160);
} // namespace crossdesk

#endif
