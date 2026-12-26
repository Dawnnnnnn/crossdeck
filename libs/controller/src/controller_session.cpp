#include "controller_session.h"
#include "controller_diagnostics.h"
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <display_stream_id.h>
#include <preview_subscription.h>
#include <stdexcept>
#include <stream_names.h>
#include <type_traits>

namespace crossdesk {
using nlohmann::json;
namespace {
thread_local int g_tunnel_callback_depth = 0;
thread_local int g_shell_callback_depth = 0;
constexpr size_t kMaxRouteTimeline = 256;
constexpr size_t kMaxProbeEventQueue = 128;

#if __has_include(<shell_protocol.h>)
inline constexpr const char *kControllerShellStream = kShellStream;
#else
inline constexpr const char *kControllerShellStream = "shell";
#endif

template <size_t N> std::string CStringField(const char (&arr)[N]) {
  return SafeText(std::string(arr, std::find(arr, arr + N, '\0')));
}

const char *TraversalModeName(MiniRtcTraversalMode mode) noexcept {
  switch (mode) {
  case MiniRtcTraversalP2P:
    return "p2p";
  case MiniRtcTraversalRelay:
    return "relay";
  default:
    return "unknown";
  }
}

const char *PrivacyStateName(PrivacyState state) noexcept {
  switch (state) {
  case PrivacyState::unsupported:
    return "unsupported";
  case PrivacyState::off:
    return "off";
  case PrivacyState::starting:
    return "starting";
  case PrivacyState::on:
    return "on";
  case PrivacyState::stopping:
    return "stopping";
  case PrivacyState::failed:
    return "failed";
  default:
    return "unknown";
  }
}

MiniRtcVideoCodec ParseVideoCodecOption(const std::string &value) {
  std::string lower;
  lower.reserve(value.size());
  for (unsigned char c : value)
    lower.push_back(static_cast<char>(std::tolower(c)));
  if (lower.empty() || lower == "h264")
    return MiniRtcVideoCodecH264;
  if (lower == "av1")
    return MiniRtcVideoCodecAV1;
  if (lower == "h265" || lower == "hevc")
    return MiniRtcVideoCodecH265;
  if (lower == "h264_only" || lower == "h264-only")
    return MiniRtcVideoCodecH264Only;
  throw std::invalid_argument(
      "video_codec must be h264, av1, h265 or h264_only");
}

template <typename T, typename = void>
struct HasHostInfoShellOnly : std::false_type {};
template <typename T>
struct HasHostInfoShellOnly<T, std::void_t<decltype(std::declval<T &>().shell_only)>>
    : std::true_type {};

template <typename T, typename = void>
struct HasHostInfoRemoteShellCaps : std::false_type {};
template <typename T>
struct HasHostInfoRemoteShellCaps<
    T, std::void_t<decltype(std::declval<const T &>().supports_remote_shell),
                   decltype(std::declval<const T &>().remote_shell_allowed),
                   decltype(std::declval<const T &>().remote_shell_default)>>
    : std::true_type {};

template <typename ActionT>
std::string SerializeHelloWithShellOnly(ActionT &hello, bool shell_only) {
  using InfoT = std::decay_t<decltype(hello.i)>;
  if constexpr (HasHostInfoShellOnly<InfoT>::value) {
    hello.i.shell_only = shell_only;
    return hello.to_json();
  } else {
    if (!shell_only)
      return hello.to_json();
    auto parsed = ParseBoundedJson(hello.to_json());
    if (parsed.is_object() && parsed.contains("host_info") &&
        parsed["host_info"].is_object()) {
      parsed["host_info"]["shell_only"] = true;
      return parsed.dump();
    }
    return hello.to_json();
  }
}

template <typename InfoT>
void ExtractRemoteShellCaps(const InfoT &info, const json &raw_json,
                            bool &supports_remote_shell,
                            bool &remote_shell_allowed,
                            std::string &remote_shell_default) {
  if constexpr (HasHostInfoRemoteShellCaps<InfoT>::value) {
    (void)raw_json;
    supports_remote_shell = info.supports_remote_shell;
    remote_shell_allowed = info.remote_shell_allowed;
    remote_shell_default = CStringField(info.remote_shell_default);
  } else {
    (void)info;
    supports_remote_shell = false;
    remote_shell_allowed = false;
    remote_shell_default.clear();
    if (raw_json.is_object() && raw_json.contains("host_info") &&
        raw_json["host_info"].is_object()) {
      const auto &hi = raw_json["host_info"];
      if (hi.contains("supports_remote_shell") &&
          hi["supports_remote_shell"].is_boolean())
        supports_remote_shell = hi["supports_remote_shell"].get<bool>();
      if (hi.contains("remote_shell_allowed") &&
          hi["remote_shell_allowed"].is_boolean())
        remote_shell_allowed = hi["remote_shell_allowed"].get<bool>();
      if (hi.contains("remote_shell_default") &&
          hi["remote_shell_default"].is_string())
        remote_shell_default =
            SafeText(hi["remote_shell_default"].get<std::string>(), 31);
    }
  }
}

int64_t NowUnixMs() noexcept {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}
} // namespace
ControllerSession::~ControllerSession() { Disconnect(); }
void ControllerSession::Enqueue(Event e) noexcept {
  try {
    {
      std::lock_guard lock(mutex_);
      if (stopping_)
        return;
      if (events_.size() == 64) {
        overflow_ = true;
        events_cv_.notify_all();
        return;
      }
      events_.push_back(std::move(e));
    }
    events_cv_.notify_all();
  } catch (...) { /* Allocation failure cannot escape a C callback. */
  }
}
void ControllerSession::Signal(MiniRtcSignalStatus s, const char *id, size_t n,
                               void *p) {
  try {
    static_cast<ControllerSession *>(p)->Enqueue(
        {0, s, id && n < 256 ? std::string(id, n) : ""});
  } catch (...) {
  }
}
void ControllerSession::Connection(MiniRtcConnectionStatus s, const char *, size_t,
                                   void *p) {
  auto &session = *static_cast<ControllerSession *>(p);
  session.Enqueue({1, s, {}});
}
void ControllerSession::Data(const char *data, size_t n, const char *, size_t,
                             const char *stream, size_t sn, void *p) {
  auto &session = *static_cast<ControllerSession *>(p);
  try {
    if (stream && sn < 64) {
      const std::string_view source(stream, sn);
      if (source == kTunnelStream) {
        if (!data || n == 0 || n > 256 * 1024)
          return;
        TunnelFrameCallback cb;
        {
          std::lock_guard lock(session.tunnel_mutex_);
          if (session.tunnel_stopping_ || !session.tunnel_frame_callback_)
            return;
          cb = session.tunnel_frame_callback_;
          ++session.tunnel_callbacks_in_flight_;
        }
        struct FlightGuard {
          ControllerSession &s;
          explicit FlightGuard(ControllerSession &ref) : s(ref) {
            ++g_tunnel_callback_depth;
          }
          ~FlightGuard() {
            --g_tunnel_callback_depth;
            std::lock_guard lock(s.tunnel_mutex_);
            if (--s.tunnel_callbacks_in_flight_ == 0)
              s.tunnel_cv_.notify_all();
          }
        } guard{session};
        cb(reinterpret_cast<const uint8_t *>(data), n);
        return;
      }
      if (source == kControllerShellStream) {
        if (!data || n == 0 || n > 64 * 1024)
          return;
        ShellFrameCallback cb;
        {
          std::lock_guard lock(session.shell_mutex_);
          if (session.shell_stopping_ || !session.shell_frame_callback_)
            return;
          cb = session.shell_frame_callback_;
          ++session.shell_callbacks_in_flight_;
        }
        struct ShellFlightGuard {
          ControllerSession &s;
          explicit ShellFlightGuard(ControllerSession &ref) : s(ref) {
            ++g_shell_callback_depth;
          }
          ~ShellFlightGuard() {
            --g_shell_callback_depth;
            std::lock_guard lock(s.shell_mutex_);
            if (--s.shell_callbacks_in_flight_ == 0)
              s.shell_cv_.notify_all();
          }
        } guard{session};
        cb(reinterpret_cast<const uint8_t *>(data), n);
        return;
      }
      if (data && n && n <= 256 * 1024 &&
          (source == kFileStream || source == kFileFeedbackStream)) {
        session.Enqueue({source == kFileStream ? 4 : 5, 0, std::string(data, n)});
        return;
      }
    }
    if (data && n && n <= web_clipboard::kHeaderBytes + web_clipboard::kChunkBytes &&
        stream && sn == std::strlen(web_clipboard::kStream) &&
        std::string_view(stream, sn) == web_clipboard::kStream) {
      session.Enqueue({3, 0, std::string(data, n)});
      return;
    }
    if (data && n && n <= 65536 && stream && sn < 64 &&
        (std::string(stream, sn) == kControlStream ||
         std::string(stream, sn) == kWebControlStream))
      session.Enqueue({2, 0, std::string(data, n)});
  } catch (...) {
  }
}
void ControllerSession::Video(const MiniRtcVideoFrame *f, const char *, size_t,
                              const char *stream, size_t n, void *p) {
  auto &s = *static_cast<ControllerSession *>(p);
  try {
    std::lock_guard lock(s.mutex_);
    if (!s.stopping_ && f && stream && n < 64 &&
        std::string(stream, n) == MakeDisplayStreamId(s.callback_display_) &&
        s.frames_.Submit(*f, s.callback_generation_))
      s.first_frame_received_ = true;
  } catch (...) {
  }
}
void ControllerSession::Network(const char *, size_t, MiniRtcTraversalMode mode,
                                const MiniRtcNetTrafficStats *stats,
                                const char *, size_t, void *p) {
  auto &session = *static_cast<ControllerSession *>(p);
  if (stats) {
    std::lock_guard lock(session.mutex_);
    const auto prev_mode = session.traversal_;
    const auto prev_local_cand = CStringField(session.network_.local_candidate_type);
    const auto prev_remote_cand = CStringField(session.network_.remote_candidate_type);
    const auto prev_degrades = session.network_.route_degrade_count;

    const auto next_local_cand = CStringField(stats->local_candidate_type);
    const auto next_remote_cand = CStringField(stats->remote_candidate_type);
    const auto next_degrade_reason = CStringField(stats->route_degrade_reason);
    const auto next_relay_proto = CStringField(stats->relay_protocol);
    const auto next_p2p_transport = CStringField(stats->p2p_transport);

    const bool mode_changed = (mode != prev_mode) &&
                              (mode != MiniRtcTraversalUnknown || session.network_observed_);
    const bool candidate_changed =
        session.network_observed_ && mode != MiniRtcTraversalUnknown &&
        (!next_local_cand.empty() || !next_remote_cand.empty()) &&
        (next_local_cand != prev_local_cand || next_remote_cand != prev_remote_cand);
    const bool degraded = stats->route_degrade_count > prev_degrades;

    if (mode_changed || candidate_changed || degraded) {
      RouteChangeEvent evt{};
      const auto now = std::chrono::steady_clock::now();
      evt.timestamp_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                             now - session.connect_started_)
                             .count();
      if (evt.timestamp_ms < 0)
        evt.timestamp_ms = 0;
      evt.unix_timestamp_ms = NowUnixMs();
      evt.from_traversal = int(prev_mode);
      evt.to_traversal = int(mode);
      evt.from_traversal_name = TraversalModeName(prev_mode);
      evt.to_traversal_name = TraversalModeName(mode);
      evt.local_candidate_type = next_local_cand;
      evt.remote_candidate_type = next_remote_cand;
      evt.relay_protocol = next_relay_proto;
      evt.p2p_transport = next_p2p_transport;
      evt.route_degrade_count = stats->route_degrade_count;
      if (degraded && !next_degrade_reason.empty()) {
        evt.reason = next_degrade_reason;
      } else if (prev_mode == MiniRtcTraversalUnknown &&
                 mode != MiniRtcTraversalUnknown) {
        evt.reason = "initial_selection";
      } else if (prev_mode == MiniRtcTraversalRelay &&
                 mode == MiniRtcTraversalP2P) {
        evt.reason = "p2p_upgrade";
      } else if (prev_mode == MiniRtcTraversalP2P &&
                 mode == MiniRtcTraversalRelay) {
        evt.reason = !next_degrade_reason.empty() ? next_degrade_reason
                                                  : "relay_fallback";
      } else if (degraded) {
        evt.reason = "route_degrade";
      } else {
        evt.reason = "candidate_pair_changed";
      }
      if (session.route_changes_.size() >= kMaxRouteTimeline)
        session.route_changes_.pop_front();
      session.route_changes_.push_back(evt);
      if (session.pending_route_changes_.size() >= kMaxProbeEventQueue)
        session.pending_route_changes_.pop_front();
      session.pending_route_changes_.push_back(std::move(evt));
    }

    if (mode != MiniRtcTraversalUnknown)
      session.network_observed_ = true;
    session.network_ = *stats;
    session.traversal_ = mode;
  }
}
MiniRtcParams ControllerSession::Parameters() {
  MiniRtcParams p{};
  std::snprintf(p.signal_server_ip, sizeof(p.signal_server_ip), "%s",
                options_.host.c_str());
  std::snprintf(p.log_path, sizeof(p.log_path), "%s",
                options_.log_directory.c_str());
  p.signal_server_port = options_.port;
  p.hardware_acceleration = options_.hardware_acceleration;
#if !defined(__OHOS__)
  p.native_video_output = true;
#endif
  const auto codec = ParseVideoCodecOption(options_.video_codec);
  p.av1_encoding = (codec == MiniRtcVideoCodecAV1);
  p.turn_mode = options_.force_relay ? MiniRtcTurnForceUdpTcp : MiniRtcTurnAutoUdpTcp;
  p.enable_srtp = true;
  p.video_content_type = MiniRtcVideoContentTypeScreenContent;
  p.video_quality = MiniRtcVideoQualityLow;
  p.video_frame_rate =
      options_.target_fps > 0 ? static_cast<uint32_t>(options_.target_fps) : 30u;
  p.video_degradation_preference =
      MiniRtcVideoDegradationPreferenceMaintainResolution;
  p.on_signal_status = Signal;
  p.on_connection_status = Connection;
  p.on_net_status_report = Network;
  p.on_receive_data_buffer = Data;
  if (options_.tunnel_only || options_.shell_only) {
    p.on_receive_video_frame = nullptr;
    p.on_receive_encoded_video = nullptr;
    p.on_receive_audio_buffer = nullptr;
    p.disable_receiver_padding_probing = true;
  } else {
    p.on_receive_video_frame = Video;
    p.on_receive_encoded_video = options_.probe_mode ? nullptr : EncodedVideo;
    p.on_receive_audio_buffer = options_.probe_mode ? nullptr : Audio;
  }
  p.user_id = "cli";
  p.user_data = this;
  return p;
}
void ControllerSession::Connect(SessionOptions options, std::string device,
                                std::string password) {
  Disconnect();
  if (device.size() != 9 ||
      device.find_first_not_of("0123456789") != std::string::npos)
    throw std::invalid_argument("device ID must contain 9 digits");
  if (password.size() > 256 || password.find('\0') != std::string::npos)
    throw std::invalid_argument("invalid password length or encoding");
  if (options.log_directory.empty() || options.log_directory.size() >= 256 ||
      options.display < 0 || options.display > 63)
    throw std::invalid_argument("invalid log directory or display index");
  const auto codec = ParseVideoCodecOption(options.video_codec);
  options_ = std::move(options);
  if (options_.probe_mode && options_.target_fps > 0)
    options_.fps = options_.target_fps;
  device_ = std::move(device);
  password_ = std::move(password);
  state_ = "registering";
  error_.clear();
  remote_capabilities_ = json::object();
  remote_results_.clear();
  input_requests_.clear();
  capability_request_ = 0;
  clipboard_ready_ = false;
  clipboard_assembler_ = {};
  displays_.clear();
  host_platform_ = HostPlatform::Unknown;
  preview_supported_ = resolution_ = high_frame_rate_ = fps15_ = bandwidth_ = text_supported_ =
      false;
  preview_request_ = preview_ack_ = 0;
  preview_accepted_ = false;
  host_info_received_ = false;
  supports_port_forward_ = false;
  port_forward_allowed_ = false;
  port_forward_lan_allowed_ = false;
  port_forward_version_ = 0;
  supports_remote_shell_ = false;
  remote_shell_allowed_ = false;
  remote_shell_default_.clear();
  host_supports_privacy_screen_ = false;
  host_name_.clear();
  host_app_version_.clear();
  connect_started_ = std::chrono::steady_clock::now();
  connected_at_.reset();
  connected_ms_ = -1.0;
  reconnect_count_ = 0;
  ever_connected_ = false;
  deadline_ = connect_started_ + options_.timeout;
  {
    std::lock_guard lock(tunnel_mutex_);
    tunnel_stopping_ = false;
  }
  {
    std::lock_guard lock(shell_mutex_);
    shell_stopping_ = false;
  }
  {
    std::lock_guard lock(peer_send_mutex_);
    tunnel_send_ready_ = false;
    shell_send_ready_ = false;
  }
  {
    std::lock_guard lock(mutex_);
    stopping_ = false;
    overflow_ = false;
    events_.clear();
    network_ = MiniRtcEmptyNetTrafficStats();
    traversal_ = MiniRtcTraversalUnknown;
    network_observed_ = false;
    route_changes_.clear();
    pending_route_changes_.clear();
    privacy_status_ = {};
    pending_privacy_events_.clear();
    screen_lock_status_ = {};
    pending_screen_lock_events_.clear();
    video_codec_status_ = {};
    service_status_ = {};
    callback_generation_ = ++generation_;
    callback_display_ = options_.display;
    first_frame_received_ = false;
    first_frame_retry_ = {};
    frames_.SetProbeMode(options_.probe_mode);
    frames_.MarkSessionStart(connect_started_);
    frames_.Reset(generation_);
  }
  // The server assigns a temporary controller identity on this connection.
  // Never register a desktop identity or persist local credentials.
  client_id_.clear();
  if (const char *reason = InitializeControllerDiagnostics(options_.log_directory))
    return Fail(reason);
  WriteControllerDiagnostic("Session registering");
  MiniRtcSignalServerAddress address{};
  if (options_.host.size() >= sizeof(MiniRtcParams::signal_server_ip) ||
      options_.port < 1 || options_.port > 65535 ||
      MiniRtcParseSignalServerAddress(options_.host.data(), options_.host.size(), &address) != 0)
    return Fail("invalid_signaling_address");
  if (options_.network_proxy.empty() &&
      (!options_.proxy_username.empty() || !options_.proxy_password.empty()))
    return Fail("invalid_network_proxy");

  // Capture the synchronous result before cleanup. Do not log endpoints,
  // proxy credentials or exception text.
  const auto fail_startup = [this](const char *step) {
    const auto error = MiniRtcGetLastStartupError();
    WriteControllerDiagnostic(std::string("Startup failed: step=") + step +
                              " system_error=" + std::to_string(error.system_error));
    switch (error.kind) {
    case MiniRtcStartupInvalidProxy: return Fail("invalid_network_proxy");
    case MiniRtcStartupResourceExhausted: return Fail("resource_exhausted");
    case MiniRtcStartupSignalingFailed: return Fail("signaling_initialization_failed");
    default: return Fail("peer_creation_failed");
    }
  };
  auto p = Parameters();
  MiniRtcPeerPtr *created_peer = nullptr;
  if (options_.network_proxy.empty()) {
    created_peer = MiniRtcCreatePeerWithVideoCodec(&p, nullptr, codec);
  } else {
    MiniRtcNetworkProxy proxy{sizeof(proxy), MiniRtcNetworkProxyVersion, options_.network_proxy.c_str(),
        options_.proxy_username.c_str(), options_.proxy_password.c_str()};
    created_peer = MiniRtcCreatePeerWithNetworkProxy(&p, nullptr, codec, &proxy);
  }
  {
    std::lock_guard lock(peer_send_mutex_);
    peer_ = created_peer;
  }
  if (!peer_)
    return fail_startup("create_peer");
  if (!options_.diagnostic_directory.empty())
    MiniRtcSetDiagnosticDirectory(peer_, options_.diagnostic_directory.c_str());
  if (!options_.cache_directory.empty())
    MiniRtcSetIcePathCacheDirectory(peer_, options_.cache_directory.c_str());
  if (MiniRtcAddAudioStream(peer_, kAudioStream) != 0 ||
      MiniRtcAddDataStream(peer_, kDataStream, false) != 0)
    return fail_startup("register_streams");
  for (auto stream : {kMouseStream, kKeyboardStream, kControlStream,
                      web_clipboard::kStream, kFileStream, kFileFeedbackStream,
                      kTunnelStream, kControllerShellStream})
    if (MiniRtcAddDataStream(peer_, stream, true) != 0)
      return fail_startup("register_streams");
  if (MiniRtcInit(peer_) != 0)
    fail_startup("init_signaling");
}
void ControllerSession::Tick() {
  std::deque<Event> pending;
  bool overflow;
  {
    std::lock_guard lock(mutex_);
    pending.swap(events_);
    overflow = overflow_;
  }
  if (Finished() || state_ == "idle")
    return;
  if (overflow) {
    Fail("control_event_overflow");
    return;
  }
  if (!Connected() && std::chrono::steady_clock::now() >= deadline_) {
    Fail(state_ == "registering" ? "signaling_timeout" : "connection_timeout");
    return;
  }
  for (auto &e : pending) {
    if (Finished())
      break;
    if (e.kind == 0) {
      WriteControllerDiagnostic("Signal status: " + std::to_string(e.code));
      if (e.code == MiniRtcSignalTlsCertError) {
        Fail("tls_certificate_error");
        break;
      }
      if (e.code == MiniRtcSignalFailed) {
        Fail("signaling_login_failed");
        break;
      }
      // The initial signaling transport can recover before a remote join is
      // sent. Keep its backoff worker alive within the original deadline.
      const bool server_restart = e.code == MiniRtcSignalServerRestarting;
      if ((e.code == MiniRtcSignalReconnecting || server_restart) && state_ == "registering") {
        ++reconnect_count_;
        WriteControllerDiagnostic("Initial signaling retry within connection deadline");
        continue;
      }
      if (e.code == MiniRtcSignalClosed || e.code == MiniRtcSignalServerClosed ||
          e.code == MiniRtcSignalReconnecting || server_restart) {
        Fail(server_restart ? "server_restarting" : "signaling_disconnected");
        break;
      }
      if (e.code != MiniRtcSignalConnected)
        continue;
      if (state_ == "registering") {
        if (e.data.size() != 13 || e.data.rfind("cli-", 0) != 0 ||
            e.data.find_first_not_of("0123456789", 4) != std::string::npos) {
          Fail("cli_identity_not_supported");
          break;
        }
        client_id_ = e.data;
        state_ = "connecting";
        const auto join = device_ + "@" + password_;
        if (MiniRtcJoinConnection(peer_, join.c_str()) != 0)
          Fail("join_request_failed");
        std::fill(password_.begin(), password_.end(), '\0');
        password_.clear();
      }
    } else if (e.kind == 1) {
      WriteControllerDiagnostic("Connection status: " + std::to_string(e.code) + " (session " + state_ + ")");
      if (e.code == MiniRtcConnectionConnected && !Connected()) {
        state_ = "connected";
        const auto now = std::chrono::steady_clock::now();
        if (ever_connected_)
          ++reconnect_count_;
        ever_connected_ = true;
        if (!connected_at_.has_value()) {
          connected_at_ = now;
          connected_ms_ =
              std::chrono::duration<double, std::milli>(now - connect_started_)
                  .count();
        }
        {
          std::lock_guard lock(peer_send_mutex_);
          tunnel_send_ready_ = true;
          shell_send_ready_ = true;
        }
        auto hello = MakeHostInformation("CrossDeck CLI", {}, options_.probe_mode);
        hello.i.supports_video_codec_status = options_.probe_mode;
        if (options_.tunnel_only) {
          hello.i.file_transfer_only = true;
          hello.i.tunnel_only = true;
        }
        Send(kControlStream,
             SerializeHelloWithShellOnly(hello, options_.shell_only));
        FreeRemoteAction(hello);
        if (!options_.tunnel_only && !options_.shell_only) {
          RemoteAction mute{};
          mute.type = audio_capture;
          mute.a = false;
          Send(kControlStream, mute.to_json());
          if (!options_.probe_mode)
            capability_request_ = RequestRemote("capabilities");
        }
      } else if (e.code == MiniRtcConnectionConnected && Connected()) {
        ++reconnect_count_;
      } else if (e.code == MiniRtcConnectionIncorrectPassword)
        Fail("incorrect_password");
      else if (e.code == MiniRtcConnectionNoSuchTransmissionId)
        Fail("device_not_found");
      else if (e.code == MiniRtcConnectionRemoteUnavailable)
        Fail("device_offline_or_unavailable");
      else if (e.code == MiniRtcConnectionProxyRelayUnavailable)
        Fail("proxy_relay_unavailable");
      else if (e.code == MiniRtcConnectionFailed)
        Fail(Connected() ? "connection_lost" : "connection_failed");
      else if (e.code == MiniRtcConnectionClosed || e.code == MiniRtcConnectionDisconnected)
        Fail("remote_disconnected");
    } else if ((e.kind == 4 || e.kind == 5) && Connected()) {
      if (files_) files_->Receive(e.data.data(), e.data.size(), e.kind == 5);
    } else if (e.kind == 3 && Connected()) {
      namespace clip = web_clipboard;
      if (e.data.size() < clip::kHeaderBytes) continue;
      const auto kind = clip::Read32(e.data.data());
      const auto id = clip::Read32(e.data.data() + 4);
      if (kind == clip::kReady && !id) { clipboard_ready_ = true; continue; }
      const auto found = remote_results_.find(id);
      if (!id || found == remote_results_.end()) continue;
      if (kind == clip::kApplied || kind == clip::kRejected) {
        found->second = {{"ok", kind == clip::kApplied},
            {"result", {{"applied", kind == clip::kApplied}}}, {"error", "CLIPBOARD_REJECTED"}};
      } else if (kind == clip::kEmpty) {
        found->second = {{"ok", true}, {"result", {{"text", ""}}}};
      } else if (kind == clip::kText) {
        const auto text = clipboard_assembler_.Receive(e.data);
        if (!text.empty()) found->second = {{"ok", true},
            {"result", {{"text", text.substr(clip::kHeaderBytes)}}}};
      }
    } else if (e.kind == 2 && Connected()) {
      auto j = ParseBoundedJson(e.data);
      if (!j.is_object())
        continue;
      if (j.value("type", json{}) == "file_browser") {
        if (files_) files_->Message(std::move(j), host_platform_);
        continue;
      }
      if (j.value("type", json{}) == "automation_result" &&
          j.value("version", json{}) == 1 && j.contains("id") &&
          j["id"].is_number_unsigned()) {
        const auto id = j["id"].get<uint64_t>();
        const auto found = remote_results_.find(id);
        if (found != remote_results_.end()) {
          found->second = j;
          if (id == capability_request_) {
            if (j.value("ok", json{}) == true && j.value("result", json{}).is_object())
              remote_capabilities_ = j["result"];
            if (remote_capabilities_.value("clipboard", json{}) == true)
              Send(web_clipboard::kStream, web_clipboard::Frame(
                  web_clipboard::kHello, 0, web_clipboard::kVersion));
            if (remote_capabilities_.value("files", json{}) == true)
              files_ = std::make_unique<ControllerFiles>([this](const char *stream, const std::string &data) {
                if (!peer_ || !Connected()) return false;
                return MiniRtcSendReliableDataFrame(peer_, data.data(), data.size(), stream) == 0;
              });
            remote_results_.erase(found);
          }
        }
        continue;
      }
      if (j.value("type", json{}) == "deskhub_preview_status") {
        if (j.value("request_id", json{}) == preview_request_ &&
            j.contains("accepted") && j["accepted"].is_boolean()) {
          preview_ack_ = preview_request_;
          preview_accepted_ = j["accepted"];
        }
        continue;
      }
      RemoteAction a{};
      if (!a.from_json(e.data))
        continue;
      if (a.type == host_infomation) {
        host_platform_ = a.i.platform;
        host_name_ = CStringField(a.i.host_name);
        host_app_version_ = CStringField(a.i.app_version);
        host_supports_privacy_screen_ = a.i.supports_privacy_screen;
        displays_.clear();
        for (size_t i = 0; i < std::min(a.i.display_num, size_t(64)); ++i)
          displays_.push_back({SafeText(a.i.display_list[i]), a.i.left[i],
                               a.i.top[i], a.i.right[i], a.i.bottom[i]});
        preview_supported_ = a.i.supports_deskhub_preview;
        resolution_ = a.i.supports_deskhub_resolution;
        fps15_ = a.i.supports_deskhub_fps15;
        high_frame_rate_ = a.i.supports_high_frame_rate;
        bandwidth_ = a.i.supports_deskhub_bandwidth;
        text_supported_ = a.i.supports_text_input;
        host_info_received_ = true;
        supports_port_forward_ = a.i.supports_port_forward;
        port_forward_allowed_ = a.i.port_forward_allowed;
        port_forward_lan_allowed_ = a.i.port_forward_lan_allowed;
        port_forward_version_ = a.i.port_forward_version;
        ExtractRemoteShellCaps(a.i, j, supports_remote_shell_,
                               remote_shell_allowed_, remote_shell_default_);
        if (!options_.tunnel_only && !options_.shell_only) {
          if (!SelectDisplay(options_.display))
            Fail("display_not_available");
          else
            Preview();
          if (options_.probe_mode && host_supports_privacy_screen_) {
            RequestPrivacyStatus();
          }
        }
      } else if (a.type == privacy_status) {
        PrivacyTelemetry evt{};
        evt.received = true;
        evt.state = PrivacyStateName(a.ps.state);
        evt.supported = a.ps.supported;
        evt.input_block_supported = a.ps.input_block_supported;
        evt.overlay_active = a.ps.overlay_active;
        evt.input_blocked = a.ps.input_blocked;
        evt.remote_paused = a.ps.remote_paused;
        evt.physical_displays_off = a.ps.physical_displays_off;
        evt.lock_screen_supported = a.ps.lock_screen_supported;
        evt.revision = a.ps.revision;
        evt.local_unlock_revision = a.ps.local_unlock_revision;
        evt.reason = CStringField(a.ps.reason);
        evt.timestamp_ms =
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - connect_started_)
                .count();
        std::lock_guard lock(mutex_);
        privacy_status_ = evt;
        if (pending_privacy_events_.size() >= kMaxProbeEventQueue)
          pending_privacy_events_.pop_front();
        pending_privacy_events_.push_back(std::move(evt));
      } else if (a.type == screen_lock_status) {
        ScreenLockTelemetry evt{};
        evt.received = true;
        evt.locked = a.screen_lock_st.locked;
        evt.unlockable = a.screen_lock_st.unlockable;
        evt.password_supported = a.screen_lock_st.password_supported;
        evt.pin_supported = a.screen_lock_st.pin_supported;
        evt.default_mode = a.screen_lock_st.default_mode;
        evt.cooldown_remaining_ms = a.screen_lock_st.cooldown_remaining_ms;
        evt.revision = a.screen_lock_st.revision;
        evt.platform = CStringField(a.screen_lock_st.platform);
        evt.reason = CStringField(a.screen_lock_st.reason);
        evt.timestamp_ms =
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - connect_started_)
                .count();
        std::lock_guard lock(mutex_);
        screen_lock_status_ = evt;
        if (pending_screen_lock_events_.size() >= kMaxProbeEventQueue)
          pending_screen_lock_events_.pop_front();
        pending_screen_lock_events_.push_back(std::move(evt));
      } else if (a.type == video_codec_status) {
        std::lock_guard lock(mutex_);
        video_codec_status_.received = true;
        video_codec_status_.encoder = CStringField(a.vcs.encoder);
        video_codec_status_.capture_method = CStringField(a.vcs.capture_method);
        video_codec_status_.hevc_timeout_stream =
            CStringField(a.vcs.hevc_timeout_stream);
      } else if (a.type == service_status) {
        std::lock_guard lock(mutex_);
        service_status_.received = true;
        service_status_.available = a.ss.available;
        service_status_.interactive_stage =
            CStringField(a.ss.interactive_stage);
      }
      FreeRemoteAction(a);
    }
  }
  if (Connected() && !options_.tunnel_only && !options_.shell_only &&
      options_.fps > 0) {
    bool waiting;
    {
      std::lock_guard lock(mutex_);
      waiting = !first_frame_received_ || (video_output_ && video_wait_key_);
    }
    if (first_frame_retry_.Due(waiting, std::chrono::steady_clock::now())) {
      const auto stream = MakeDisplayStreamId(options_.display);
      MiniRtcRequestRemoteVideoKeyFrame(peer_, device_.data(), device_.size(), stream.c_str());
    }
  }
  if (files_) files_->Tick();
}
bool ControllerSession::Send(const char *stream, const std::string &payload) {
  std::lock_guard lock(peer_send_mutex_);
  return peer_ && Connected() && !payload.empty() &&
         MiniRtcSendReliableDataFrame(peer_, payload.data(), payload.size(), stream) ==
             0;
}
int ControllerSession::SendTunnelFrame(const uint8_t *data, size_t size) {
  if (!data || size == 0)
    return -1;
  std::lock_guard lock(peer_send_mutex_);
  if (!peer_ || !tunnel_send_ready_)
    return -1;
  return MiniRtcSendReliableDataFrame(
      peer_, reinterpret_cast<const char *>(data), size, kTunnelStream);
}
void ControllerSession::SetTunnelFrameCallback(TunnelFrameCallback callback) {
  std::unique_lock lock(tunnel_mutex_);
  tunnel_frame_callback_ = std::move(callback);
  if (g_tunnel_callback_depth == 0) {
    tunnel_cv_.wait(lock, [this] { return tunnel_callbacks_in_flight_ == 0; });
  }
}
int ControllerSession::SendShellFrame(const uint8_t *data, size_t size) {
  if (!data || size == 0)
    return -1;
  std::lock_guard lock(peer_send_mutex_);
  if (!peer_ || !shell_send_ready_)
    return -1;
  return MiniRtcSendReliableDataFrame(
      peer_, reinterpret_cast<const char *>(data), size, kControllerShellStream);
}
void ControllerSession::SetShellFrameCallback(ShellFrameCallback callback) {
  std::unique_lock lock(shell_mutex_);
  shell_frame_callback_ = std::move(callback);
  if (g_shell_callback_depth == 0) {
    shell_cv_.wait(lock, [this] { return shell_callbacks_in_flight_ == 0; });
  }
}
void ControllerSession::WaitForEvents(std::chrono::milliseconds timeout) {
  if (timeout <= std::chrono::milliseconds(0))
    return;
  std::unique_lock lock(mutex_);
  events_cv_.wait_for(lock, timeout, [this] {
    return stopping_ || overflow_ || !events_.empty();
  });
}
bool ControllerSession::WaitForHostInfo(std::chrono::milliseconds timeout,
                                        const std::atomic<int> *cancel_flag) {
  if (host_info_received_)
    return true;
  const auto bounded = timeout > std::chrono::milliseconds(0)
                           ? timeout
                           : std::chrono::milliseconds(0);
  const auto deadline = std::chrono::steady_clock::now() + bounded;
  while (true) {
    Tick();
    if (host_info_received_)
      return true;
    if (Finished() || state_ == "idle")
      return false;
    if (cancel_flag && cancel_flag->load(std::memory_order_relaxed) != 0)
      return false;
    const auto now = std::chrono::steady_clock::now();
    if (now >= deadline)
      return false;
    const auto remaining =
        std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now);
    WaitForEvents(std::min(remaining, std::chrono::milliseconds(10)));
  }
}
RemotePortForwardCapabilities ControllerSession::PortForwardCapabilities() const {
  return {host_info_received_, supports_port_forward_, port_forward_allowed_,
          port_forward_lan_allowed_, port_forward_version_};
}
RemoteShellCapabilities ControllerSession::ShellCapabilities() const {
  return {host_info_received_, supports_remote_shell_, remote_shell_allowed_,
          remote_shell_default_};
}
std::vector<RouteChangeEvent> ControllerSession::TakeRouteChanges() {
  std::lock_guard lock(mutex_);
  std::vector<RouteChangeEvent> out(pending_route_changes_.begin(),
                                    pending_route_changes_.end());
  pending_route_changes_.clear();
  return out;
}
std::vector<PrivacyTelemetry> ControllerSession::TakePrivacyEvents() {
  std::lock_guard lock(mutex_);
  std::vector<PrivacyTelemetry> out(pending_privacy_events_.begin(),
                                    pending_privacy_events_.end());
  pending_privacy_events_.clear();
  return out;
}
std::vector<ScreenLockTelemetry> ControllerSession::TakeScreenLockEvents() {
  std::lock_guard lock(mutex_);
  std::vector<ScreenLockTelemetry> out(pending_screen_lock_events_.begin(),
                                       pending_screen_lock_events_.end());
  pending_screen_lock_events_.clear();
  return out;
}
PrivacyTelemetry ControllerSession::PrivacyStatus() const {
  std::lock_guard lock(mutex_);
  return privacy_status_;
}
ScreenLockTelemetry ControllerSession::ScreenLockStatus() const {
  std::lock_guard lock(mutex_);
  return screen_lock_status_;
}
VideoCodecTelemetry ControllerSession::VideoCodecInfo() const {
  std::lock_guard lock(mutex_);
  return video_codec_status_;
}
ServiceStatusTelemetry ControllerSession::ServiceStatusInfo() const {
  std::lock_guard lock(mutex_);
  return service_status_;
}
bool ControllerSession::RequestPrivacyStatus() {
  if (!Connected())
    return false;
  RemoteAction a{};
  a.type = privacy_command;
  a.pc.flag = PrivacyCommandFlag::query;
  a.pc.block_local_input = false;
  return Send(kControlStream, a.to_json());
}
void ControllerSession::ClosePeers() {
  files_.reset();
  {
    std::lock_guard lock(tunnel_mutex_);
    tunnel_stopping_ = true;
  }
  {
    std::lock_guard lock(shell_mutex_);
    shell_stopping_ = true;
  }
  {
    std::lock_guard lock(mutex_);
    stopping_ = true;
    audio_enabled_ = false;
    audio_frames_.clear();
    audio_bytes_ = 0;
    callback_generation_ = ++generation_;
    frames_.Reset(generation_);
  }
  events_cv_.notify_all();
  MiniRtcPeerPtr *peer_to_close = nullptr;
  {
    std::lock_guard lock(peer_send_mutex_);
    tunnel_send_ready_ = false;
    shell_send_ready_ = false;
    peer_to_close = peer_;
    peer_ = nullptr;
  }
  if (peer_to_close) {
    MiniRtcLeaveConnection(peer_to_close, device_.c_str());
    MiniRtcDestroyPeer(&peer_to_close);
  }
  if (g_tunnel_callback_depth == 0) {
    std::unique_lock lock(tunnel_mutex_);
    tunnel_cv_.wait(lock, [this] { return tunnel_callbacks_in_flight_ == 0; });
  }
  if (g_shell_callback_depth == 0) {
    std::unique_lock lock(shell_mutex_);
    shell_cv_.wait(lock, [this] { return shell_callbacks_in_flight_ == 0; });
  }
  std::fill(password_.begin(), password_.end(), '\0');
  password_.clear();
}
void ControllerSession::Fail(const char *reason) {
  WriteControllerDiagnostic("Session failed: " + std::string(reason) + " (stage " + state_ + ")");
  ReleaseInput();
  error_ = reason;
  state_ = "failed";
  control_ = false;
  ClosePeers();
  keys_.clear();
  buttons_.clear();
}
void ControllerSession::Disconnect() {
  if (state_ == "closed" && !control_)
    return;
  ReleaseInput();
  control_ = false;
  ClosePeers();
  keys_.clear();
  buttons_.clear();
  state_ = "closed";
}
bool ControllerSession::SelectDisplay(int index, bool preserve_input) {
  if (!Connected() || index < 0 || size_t(index) >= displays_.size())
    return false;
  if (!preserve_input) ReleaseInput();
  options_.display = index;
  {
    std::lock_guard lock(mutex_);
    callback_display_ = index;
    first_frame_received_ = false;
    first_frame_retry_ = {};
    callback_generation_ = ++generation_;
    frames_.Reset(generation_);
  }
  RemoteAction a{};
  a.type = display_id;
  a.d = index;
  return Send(kControlStream, a.to_json());
}
void ControllerSession::SetPreview(int fps, int w, int h, int quality,
                                   int bitrate) {
  if (fps < 0 || (fps > 60 && !IsVideoFrameRate(fps)) ||
      w < 2 || h < 2 || (w & 1) || (h & 1) || w > 3840 || h > 2160 ||
      quality < -1 || quality > 2 || bitrate < -1 || bitrate > 100000000)
    throw std::invalid_argument("preview out of range");
  if (fps > 60 && !high_frame_rate_)
    throw std::invalid_argument("VIDEO_SETTINGS_UNSUPPORTED");
  quality = quality < 0 ? options_.quality : quality;
  bitrate = bitrate < 0 ? options_.max_bitrate_bps : bitrate;
  if (options_.fps == fps && options_.preview_width == w &&
      options_.preview_height == h && options_.quality == quality &&
      options_.max_bitrate_bps == bitrate)
    return;
  if (options_.fps == 0 && fps > 0) {
    std::lock_guard lock(mutex_);
    first_frame_received_ = false;
    first_frame_retry_ = {};
  }
  options_.fps = fps;
  options_.preview_width = w;
  options_.preview_height = h;
  options_.quality = quality;
  options_.max_bitrate_bps = bitrate;
  Preview();
}
void ControllerSession::Preview() {
  if (!Connected() || !preview_supported_)
    return;
  PreviewSubscription s;
  s.request_id = ++preview_request_;
  preview_accepted_ = false;
  s.fps = options_.fps == 0              ? 0
          : options_.fps > 15            ? 60
          : options_.fps <= 1            ? 1
          : options_.fps <= 8 || !fps15_ ? 8
                                         : 15;
  // 60 is the existing interactive-mode sentinel, not a 60 FPS request.
  // The encoder cadence is independently specified by frame_rate.
  s.frame_rate = options_.fps <= 30 ? 30 : 60;
  if (options_.fps > 60 && high_frame_rate_) s.frame_rate = options_.fps;
  // Preserve desktop text detail at every cadence, including 30 FPS previews.
  s.preference =
      static_cast<int>(MiniRtcVideoDegradationPreferenceMaintainResolution);
  s.audio = audio_enabled_;
  s.quality = options_.quality;
  if (resolution_) {
    s.version = 2;
    s.width = options_.preview_width;
    s.height = options_.preview_height;
  }
  if (bandwidth_)
    s.max_bitrate_bps = options_.max_bitrate_bps;
  Send(kControlStream, s.ToJson().dump());
}
void ControllerSession::SetControl(bool enabled) {
  if (control_ != enabled)
    WriteControllerDiagnostic(std::string("Remote control: ") + (enabled ? "true" : "false"));
  if (!enabled)
    ReleaseInput();
  control_ = enabled;
}
void ControllerSession::ReleaseInput() {
  // Release buttons before modifiers, so interrupted modified drags do not
  // turn into an unmodified drop. Failed releases remain tracked for cleanup.
  auto buttons = buttons_;
  for (int b : buttons)
    Pointer(pointer_x_, pointer_y_, b + 1);
  auto keys = keys_;
  for (auto it = keys.rbegin(); it != keys.rend(); ++it)
    Key(*it, false);
}
bool ControllerSession::Key(int key, bool down) {
  if ((!control_ && (down || !keys_.count(key))) || !Connected() || key < 0 ||
      key > 255)
    return false;
  RemoteAction a{};
  a.type = keyboard;
  a.k = {size_t(key), 0, false, down ? key_down : key_up};
  if (down)
    keys_.insert(key);
  const bool sent = SendInput(kKeyboardStream, a);
  if (sent && !down)
    keys_.erase(key);
  return sent;
}
void ControllerSession::ReleaseActionInput() {
  const auto buttons = buttons_, keys = keys_;
  for (int button : buttons)
    if (!action_buttons_.count(button)) Pointer(pointer_x_, pointer_y_, button + 1);
  for (auto it = keys.rbegin(); it != keys.rend(); ++it)
    if (!action_keys_.count(*it)) Key(*it, false);
}
bool ControllerSession::Pointer(float x, float y, int flag, int wheel) {
  const bool releasing =
      flag >= 2 && flag <= 6 && !(flag & 1) && buttons_.count(flag - 1);
  if ((!control_ && !releasing) || !Connected() || !std::isfinite(x) ||
      !std::isfinite(y) || x < 0 || y < 0 || x > 1 || y > 1 || flag < 0 || flag > 8 ||
      !ValidWheelSteps(wheel))
    return false;
  RemoteAction a{};
  a.type = mouse;
  a.m = {x, y, wheel, static_cast<MouseFlag>(flag)};
  pointer_x_ = x;
  pointer_y_ = y;
  if (flag >= 1 && flag <= 6 && (flag & 1))
    buttons_.insert(flag);
  const bool sent = SendInput(kMouseStream, a);
  if (sent && flag >= 2 && flag <= 6 && !(flag & 1))
    buttons_.erase(flag - 1);
  return sent;
}
bool ControllerSession::Text(const std::string &text) {
  if (!control_ || !Connected() || !text_supported_ || text.empty() ||
      text.size() > kMaxTextInputBytes)
    return false;
  RemoteAction a{};
  a.type = text_input;
  a.text = text;
  try {
    return SendInput(kKeyboardStream, a);
  } catch (...) {
    return false;
  }
}
std::optional<DecodedFrame> ControllerSession::TakeFrame(DecodedFrame *recycle) {
  return frames_.Take(recycle);
}
json ControllerSession::Status() const {
  json ds = json::array();
  for (size_t i = 0; i < displays_.size(); ++i)
    ds.push_back({{"index", i}, {"name", displays_[i].name},
                  {"left", displays_[i].left}, {"top", displays_[i].top},
                  {"right", displays_[i].right}, {"bottom", displays_[i].bottom}});
  std::lock_guard lock(mutex_);
  const auto ft = frames_.Telemetry();
  const auto video_decoder = CStringField(network_.video_decoder);
  json route_timeline = json::array();
  for (const auto &ev : route_changes_) {
    route_timeline.push_back({{"timestamp_ms", ev.timestamp_ms},
                              {"unix_timestamp_ms", ev.unix_timestamp_ms},
                              {"from_traversal", ev.from_traversal},
                              {"to_traversal", ev.to_traversal},
                              {"from_traversal_name", ev.from_traversal_name},
                              {"to_traversal_name", ev.to_traversal_name},
                              {"local_candidate_type", ev.local_candidate_type},
                              {"remote_candidate_type", ev.remote_candidate_type},
                              {"relay_protocol", ev.relay_protocol},
                              {"p2p_transport", ev.p2p_transport},
                              {"reason", ev.reason},
                              {"route_degrade_count", ev.route_degrade_count}});
  }
  return {{"state", state_},
          {"client_id", client_id_},
          {"error", error_},
          {"generation", generation_},
          {"control", control_},
          {"held_key_codes", keys_},
          {"held_mouse_flags", buttons_},
          {"displays", ds},
          {"platform", HostPlatformName(host_platform_)},
          {"host_name", host_name_},
          {"host_app_version", host_app_version_},
          {"display", options_.display},
          {"tunnel_only", options_.tunnel_only},
          {"shell_only", options_.shell_only},
          {"probe_mode", options_.probe_mode},
          {"video_codec", options_.video_codec},
          {"host_info_received", host_info_received_},
          {"supports_port_forward", supports_port_forward_},
          {"port_forward_allowed", port_forward_allowed_},
          {"port_forward_lan_allowed", port_forward_lan_allowed_},
          {"port_forward_version", port_forward_version_},
          {"supports_remote_shell", supports_remote_shell_},
          {"remote_shell_allowed", remote_shell_allowed_},
          {"remote_shell_default", remote_shell_default_},
          {"text_input", text_supported_},
          {"audio", {{"enabled", audio_enabled_}, {"sample_rate", 48000}, {"channels", 1},
                     {"format", "s16le"}, {"received", audio_sequence_}, {"dropped", audio_dropped_}}},
          {"capabilities", remote_capabilities_},
          {"clipboard_ready", clipboard_ready_},
          {"preview_supported", preview_supported_},
          {"preview_resolution_supported", resolution_},
          {"preview_bitrate_supported", bandwidth_},
          {"preview_fps15_supported", fps15_},
          {"high_frame_rate_supported", high_frame_rate_},
          {"preview_request", preview_request_},
          {"preview_ack", preview_ack_},
          {"preview_accepted", preview_accepted_},
          {"preview_width", options_.preview_width},
          {"preview_fps", options_.fps},
          {"preview_height", options_.preview_height},
          {"preview_quality", options_.quality},
          {"preview_bitrate_bps", options_.max_bitrate_bps},
          {"native_video_decoder", video_decoder},
          {"video_decoder", video_decoder},
          {"srtp_active", network_.srtp_active},
          {"connected_ms",
           connected_ms_ >= 0.0 ? json(connected_ms_) : json(nullptr)},
          {"first_frame_ms",
           ft.first_frame_ms >= 0.0 ? json(ft.first_frame_ms) : json(nullptr)},
          {"decode_fps", ft.decode_fps},
          {"rx_fps", ft.rx_fps},
          {"avg_fps", ft.avg_fps},
          {"decode_ms", ft.decode_ms >= 0.0 ? json(ft.decode_ms) : json(nullptr)},
          {"frame_width", ft.width},
          {"frame_height", ft.height},
          {"reconnect_count", reconnect_count_},
          {"frames", frames_.Stats()},
          {"privacy_status",
           {{"received", privacy_status_.received},
            {"state", privacy_status_.state},
            {"supported", privacy_status_.supported},
            {"input_block_supported", privacy_status_.input_block_supported},
            {"overlay_active", privacy_status_.overlay_active},
            {"input_blocked", privacy_status_.input_blocked},
            {"remote_paused", privacy_status_.remote_paused},
            {"physical_displays_off", privacy_status_.physical_displays_off},
            {"lock_screen_supported", privacy_status_.lock_screen_supported},
            {"revision", privacy_status_.revision},
            {"local_unlock_revision", privacy_status_.local_unlock_revision},
            {"reason", privacy_status_.reason}}},
          {"screen_lock_status",
           {{"received", screen_lock_status_.received},
            {"locked", screen_lock_status_.locked},
            {"unlockable", screen_lock_status_.unlockable},
            {"password_supported", screen_lock_status_.password_supported},
            {"pin_supported", screen_lock_status_.pin_supported},
            {"default_mode", screen_lock_status_.default_mode},
            {"cooldown_remaining_ms", screen_lock_status_.cooldown_remaining_ms},
            {"revision", screen_lock_status_.revision},
            {"platform", screen_lock_status_.platform},
            {"reason", screen_lock_status_.reason}}},
          {"video_codec_status",
           {{"received", video_codec_status_.received},
            {"encoder", video_codec_status_.encoder},
            {"capture_method", video_codec_status_.capture_method},
            {"hevc_timeout_stream", video_codec_status_.hevc_timeout_stream}}},
          {"service_status",
           {{"received", service_status_.received},
            {"available", service_status_.available},
            {"interactive_stage", service_status_.interactive_stage}}},
          {"route_changes", std::move(route_timeline)},
          {"video_output",
           {{"enabled", video_output_},
            {"received", video_sequence_},
            {"queued", video_frames_.size()},
            {"queued_bytes", video_bytes_},
            {"waiting_keyframe", video_wait_key_},
            {"has_sps", !video_sps_.empty()},
            {"has_pps", !video_pps_.empty()}}},
          {"network",
           {{"video_bps", network_.video_inbound_stats.bitrate},
            {"video_bitrate_bps", network_.video_inbound_stats.bitrate},
            {"video_rtp_packet_count", network_.video_inbound_stats.rtp_packet_count},
            {"loss_rate", network_.video_inbound_stats.loss_rate},
            {"total_loss_rate", network_.total_inbound_stats.loss_rate},
            {"audio_bitrate_bps", network_.audio_inbound_stats.bitrate},
            {"data_bitrate_bps", network_.data_inbound_stats.bitrate},
            {"total_bitrate_bps", network_.total_inbound_stats.bitrate},
            {"rtt_ms", network_.rtt_ms},
            {"srtp", network_.srtp_active},
            {"srtp_active", network_.srtp_active},
            {"video_decoder", video_decoder},
            {"video_encoder", CStringField(network_.video_encoder)},
            {"traversal", int(traversal_)},
            {"traversal_name", TraversalModeName(traversal_)},
            {"relay_protocol", CStringField(network_.relay_protocol)},
            {"p2p_transport", CStringField(network_.p2p_transport)},
            {"local_endpoint", CStringField(network_.local_endpoint)},
            {"remote_endpoint", CStringField(network_.remote_endpoint)},
            {"local_candidate_type", CStringField(network_.local_candidate_type)},
            {"remote_candidate_type", CStringField(network_.remote_candidate_type)},
            {"local_nat_type", CStringField(network_.local_nat_type)},
            {"remote_nat_type", CStringField(network_.remote_nat_type)},
            {"local_nat_step", network_.local_nat_step},
            {"remote_nat_step", network_.remote_nat_step},
            {"local_nat_filter", CStringField(network_.local_nat_filter)},
            {"tcp_nat_type", CStringField(network_.tcp_nat_type)},
            {"punch_strategy", CStringField(network_.punch_strategy)},
            {"punch_stage", CStringField(network_.punch_stage)},
            {"punch_epoch", network_.punch_epoch},
            {"punch_elapsed_ms", network_.punch_elapsed_ms},
            {"punch_firewall_blocked", network_.punch_firewall_blocked},
            {"port_mapping_protocol", CStringField(network_.port_mapping_protocol)},
            {"port_mapping_endpoint", CStringField(network_.port_mapping_endpoint)},
            {"port_mapping_injected", network_.port_mapping_injected},
            {"port_mapping_renew_count", network_.port_mapping_renew_count},
            {"route_degrade_count", network_.route_degrade_count},
            {"route_degrade_reason", CStringField(network_.route_degrade_reason)},
            {"route_preference", int(network_.route_preference)},
            {"multi_egress_ip_count", network_.multi_egress_ip_count},
            {"captive_portal_detected", network_.captive_portal_detected},
            {"path_mtu", network_.path_mtu},
            {"roam_rebind_count", network_.roam_rebind_count}}}};
}
} // namespace crossdesk
