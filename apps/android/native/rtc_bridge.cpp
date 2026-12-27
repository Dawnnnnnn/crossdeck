#include <jni.h>
#include <filesystem>
#include <android/api-level.h>
#include <android/native_window_jni.h>
#include <android/data_space.h>
#include <dlfcn.h>
#include <libyuv.h>
#include <minirtc.h>
#include <remote_action.h>
#include <gamepad_wire.h>
#include <app_version.h>
#include <stream_names.h>
#include <web_clipboard_protocol.h>
#include <display_stream_id.h>
#include <nlohmann/json.hpp>
#include <array>
#include <atomic>
#include <algorithm>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <stdexcept>
#include <vector>
#include "controller_protocol.h"
#include "audio_output.h"
#include "microphone_input.h"
#include <mobile_game_input.h>
#include <mobile_game_layout.h>
#include <mobile_keyboard_mapping.h>
#include <mobile_id_proxy.h>
#include <mobile_cursor_presentation.h>
#include "mobile_direct_connection.h"
#include "../../../libs/controller/include/mobile_device_trust.h"
#include "mobile_windows_unlock.h"
#include "file_transfer_session.h"
#include "port_forward_bridge.h"
#include <mobile_file_browser.h>
#include "latest_frame_worker.h"
#include "diagnostic_log_ring.h"
#include "video_picture.h"
#include "video_timing.h"
#include "runtime/connection_mode_classifier.h"

namespace {
using namespace crossdesk;
using nlohmann::json;
constexpr size_t kMaxChunkedClipboardBytes = 4 * 1024 * 1024;
JavaVM* vm = nullptr;

// Immortal process-wide ring buffer so MiniRTC's async logging thread never
// races with static teardown during process exit.
android_controller::DiagnosticLogRing& GlobalDiagnosticLogRing() {
  static auto* ring = new android_controller::DiagnosticLogRing();
  return *ring;
}

void OnMiniRtcDiagnosticLog(const MiniRtcLogRecord* record, void* user_data) {
  if (!record || !user_data) return;
  static_cast<android_controller::DiagnosticLogRing*>(user_data)->Push(*record);
}

bool EnsureDiagnosticLoggingConfigured() {
  static std::mutex mutex;
  static bool configured = false;
  std::lock_guard<std::mutex> lock(mutex);
  if (configured) return true;
  if (MiniRtcConfigureLogging(MiniRtcLogInfo, OnMiniRtcDiagnosticLog,
                              &GlobalDiagnosticLogRing()) != 0) {
    return false;
  }
  configured = true;
  return true;
}

void ConfigureDiagnosticLogPersistence(const std::string& log_dir) {
  if (log_dir.empty()) return;
  const auto persist_file =
      (std::filesystem::path(log_dir) / "connection-events.log").string();
  GlobalDiagnosticLogRing().SetPersistencePath(persist_file);
}

const char* VideoCodecLogName(MiniRtcVideoCodec codec) {
  switch (codec) {
    case MiniRtcVideoCodecH264: return "h264";
    case MiniRtcVideoCodecH264Only: return "h264-only";
    case MiniRtcVideoCodecH265: return "h265";
    case MiniRtcVideoCodecAV1: return "av1";
    default: return "unknown";
  }
}

MiniRtcPeerPtr* CreateControllerPeer(const MiniRtcParams& params, const std::string& url,
                                     bool proxy_remote_session, const char* cache_directory,
                                     MiniRtcVideoCodec codec) {
  MiniRtcPeerPtr* peer = nullptr;
  if (url.empty() || !proxy_remote_session) {
    peer = MiniRtcCreatePeerWithSignalingProxy(&params, nullptr, codec, url.c_str());
  } else {
    const MiniRtcNetworkProxy proxy{sizeof(proxy), MiniRtcNetworkProxyVersion, url.c_str(), nullptr, nullptr};
    peer = MiniRtcCreatePeerWithNetworkProxy(&params, nullptr, codec, &proxy);
  }
  if (peer) MiniRtcSetIcePathCacheDirectory(peer, cache_directory);
  return peer;
}

std::string AdvertiseReadyCapabilities(const std::string& payload) {
  if (payload.empty()) return {};
  auto parsed = json::parse(payload, nullptr, false);
  if (parsed.is_object() && parsed.contains("host_info") && parsed["host_info"].is_object()) {
    parsed["host_info"]["supports_chunked_clipboard_text"] = true;
    return mobile_controller::DeviceTrustIdentity::Advertise(
        parsed.dump(-1, ' ', false, json::error_handler_t::replace));
  }
  return mobile_controller::DeviceTrustIdentity::Advertise(payload);
}
struct Environment {
  JNIEnv* env = nullptr;
  bool attached = false;
  Environment() {
    if (vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6) != JNI_OK) {
      attached = vm->AttachCurrentThread(&env, nullptr) == JNI_OK;
    }
  }
  ~Environment() { if (attached) vm->DetachCurrentThread(); }
};
std::string String(JNIEnv* env, jstring value) {
  if (!value) return {};
  const char* bytes = env->GetStringUTFChars(value, nullptr);
  std::string result = bytes ? bytes : "";
  if (bytes) env->ReleaseStringUTFChars(value, bytes);
  return result;
}
struct Session;
using android_controller::VideoPicture;
void RenderVideo(Session* s, VideoPicture picture);
struct CallbackContext { Session* owner; bool controller; };
struct Session {
  jobject owner = nullptr;
  jmethodID event_method = nullptr, audio_method = nullptr, frame_method = nullptr,
            cursor_method = nullptr, rumble_method = nullptr;
  std::array<bool, kMaxGamepadSlots> active_gamepads{};
  std::array<uint32_t, kMaxGamepadSlots> gamepad_sequences{};
  android_controller::AudioOutput audio_output;
  mobile_controller::MobileMicrophone<android_controller::MicrophoneInput> microphone;
  mobile_controller::DirectConnection direct;
  mobile_controller::WindowsUnlock windows_unlock;
  MiniRtcPeerPtr* identity = nullptr;
  MiniRtcPeerPtr* controller = nullptr;
  CallbackContext identity_context{this, false}, controller_context{this, true};
  bool proxy_remote_session = false;
  std::string host, proxy, log_path, cache_directory, identity_login, controller_login, remote;
  std::string remote_platform;
  std::unique_ptr<mobile_controller::DeviceTrustIdentity> trust;
  int port;
  std::atomic<bool> stopping{false};
  std::atomic<uint64_t> signal_generation{0};
  std::atomic<int> signal_status{-1};
  std::atomic<int> display{0};
  std::atomic<bool> surface_ready{false};
  std::atomic<uint64_t> video_generation{0};
  std::atomic<bool> remote_supports_chunked_clipboard{false};
  std::atomic<bool> host_supports_extended_video_quality{false};
  std::atomic<uint32_t> preview_subscription_seq{0};
  std::atomic<bool> headless_preview_paused{false};
  std::atomic<bool> extended_display_active{false};
  std::atomic<MiniRtcVideoCodec> preferred_video_codec{MiniRtcVideoCodecH264};
  uint32_t NextPreviewSubscriptionSeq() {
    uint32_t next = preview_subscription_seq.fetch_add(1, std::memory_order_relaxed) + 1u;
    if (next == 0) {
      next = preview_subscription_seq.fetch_add(1, std::memory_order_relaxed) + 1u;
    }
    return next;
  }
  std::mutex render_mutex, cursor_mutex, peer_send_mutex, port_forward_mutex, clipboard_mutex;
  web_clipboard::Assembler clipboard_assembler;
  std::shared_ptr<android_controller::PortForwardBridge> port_forward;
  std::shared_ptr<android_controller::PortForwardBridge> PortForward() {
    std::lock_guard<std::mutex> lock(port_forward_mutex);
    return port_forward;
  }
  void InitPortForward() {
    auto bridge = std::make_shared<android_controller::PortForwardBridge>(
        [this](const char* data, std::size_t size) -> int {
          std::lock_guard<std::mutex> lock(peer_send_mutex);
          if (stopping.load(std::memory_order_acquire) || !controller) return -1;
          return MiniRtcSendReliableDataFrame(controller, data, size, kTunnelStream);
        },
        [this](const std::string& snapshot) {
          if (!stopping.load(std::memory_order_acquire)) {
            Event(16, snapshot.data(), snapshot.size());
          }
        });
    bridge->Start();
    std::shared_ptr<android_controller::PortForwardBridge> previous;
    {
      std::lock_guard<std::mutex> lock(port_forward_mutex);
      previous = std::move(port_forward);
      port_forward = std::move(bridge);
    }
    if (previous) previous->Stop();
  }
  mobile_controller::MobileCursorPresentation cursor;
  RemoteCursorShape published_shape = RemoteCursorShape::default_cursor;
  std::shared_ptr<const CapturedCursorImage> published_bitmap;

  // Keep event submission ordered across RTC callbacks and local input.
  void PublishCursor(bool position_update = false) {
    const auto shape = cursor.Shape();
    const auto bitmap = cursor.Bitmap(shape);
    const bool appearance_changed = shape != published_shape || bitmap != published_bitmap;
    // A heartbeat can confirm a position ignored during a local drag. A late
    // bitmap or shape-only packet must never replay that position as input.
    if (!appearance_changed && !position_update) return;
    const auto& state = cursor.State();
    const auto position = HostCursorPositionFor(state, bool(bitmap));
    Environment scope;
    auto* env = scope.env;
    if (!env || stopping) return;
    jintArray colors = nullptr;
    if (appearance_changed && bitmap) {
      std::vector<jint> argb(size_t(bitmap->width) * bitmap->height);
      for (size_t i = 0; i < argb.size(); ++i) {
        const auto* p = &bitmap->rgba[i * 4];
        argb[i] = static_cast<jint>((uint32_t(p[3]) << 24) | (uint32_t(p[0]) << 16) |
                                   (uint32_t(p[1]) << 8) | p[2]);
      }
      colors = env->NewIntArray(static_cast<jsize>(argb.size()));
      if (colors) env->SetIntArrayRegion(colors, 0, argb.size(), argb.data());
    }
    if (!env->ExceptionCheck())
      env->CallVoidMethod(owner, cursor_method, static_cast<jint>(shape), colors,
          bitmap ? static_cast<jint>(bitmap->width) : 0, bitmap ? static_cast<jint>(bitmap->height) : 0,
          bitmap ? bitmap->hotspot_x : 0, bitmap ? bitmap->hotspot_y : 0,
          appearance_changed && bitmap ? cursor.DisplayScale(*bitmap) : 1.f,
          static_cast<jboolean>(appearance_changed), static_cast<jboolean>(position_update),
          position.display_id, state.x, state.y, position.x, position.y);
    if (colors) env->DeleteLocalRef(colors);
    if (env->ExceptionCheck()) { env->ExceptionClear(); return; }
    published_shape = shape;
    published_bitmap = bitmap;
  }
  void NotePointerInput() {
    std::lock_guard lock(cursor_mutex);
    cursor.NoteInput();
    PublishCursor();
  }
  ANativeWindow* window = nullptr;
  uint32_t width = 0, height = 0;
  uint64_t frame_id = 0;
  int software_format = 0;
  int32_t active_dataspace = -1;
  std::optional<VideoPicture> surface_picture;
  void DetachDecoderSurface() {
    if (surface_picture) surface_picture->RenderSurface(nullptr);
    surface_picture.reset();
  }
  mobile_controller::GameInput game;
  // A touch control and the captured mouse can hold the same button. Only
  // the first press and the last release should reach the host.
  static int MouseButtonIndex(int flag) {
    return flag >= MouseFlag::left_down && flag <= MouseFlag::middle_up ? (flag - 1) / 2 : -1;
  }
  bool GameHoldsMouseButton(int flag) const {
    const int button = MouseButtonIndex(flag);
    return button >= 0 && game.Holds(-1 - button);
  }
  void GameEvent(int control, float x, float y, int binding) {
    game.Update(static_cast<mobile_controller::GameControl>(control), x, y, binding, game_pointer,
                [this](const RemoteAction& action) {
      if (action.type == mouse) {
        const int button = MouseButtonIndex(action.m.flag);
        if (button >= 0 && buttons[button] == ButtonState::relative_down) return;
      }
      Send(action.type == mouse ? kMouseStream : kKeyboardStream, action.to_json());
    });
  }
  std::set<int> pressed_keys;
  mobile_controller::MobileKeyboardMapping physical_keyboard;
  enum class ButtonState { up, absolute_down, relative_down };
  std::array<ButtonState, 3> buttons{};
  void TrackMouseButton(int flag, ButtonState down_state) {
    const int button = MouseButtonIndex(flag);
    if (button >= 0) buttons[button] = (flag & 1) ? down_state : ButtonState::up;
  }
  mobile_controller::GamePointer game_pointer;
  android_controller::LatestFrameWorker<VideoPicture> renderer{
      [this](VideoPicture picture) { RenderVideo(this, std::move(picture)); }};
  int SendReliable(const char* stream, const char* data, size_t size) {
    if (!stream || !data || !size) return -1;
    std::lock_guard<std::mutex> lock(peer_send_mutex);
    if (stopping.load(std::memory_order_acquire) || !controller) return -1;
    return MiniRtcSendReliableDataFrame(controller, data, size, stream);
  }
  int SendUnreliable(const char* stream, const char* data, size_t size) {
    if (!stream || !data || !size) return -1;
    std::lock_guard<std::mutex> lock(peer_send_mutex);
    if (stopping.load(std::memory_order_acquire) || !controller) return -1;
    return MiniRtcSendDataFrame(controller, data, size, stream);
  }
  int SendReliableToPeer(const char* stream, const char* data, size_t size,
                         const std::string& peer_id) {
    if (!stream || !data || !size || peer_id.empty()) return -1;
    std::lock_guard<std::mutex> lock(peer_send_mutex);
    if (stopping.load(std::memory_order_acquire) || !controller) return -1;
    return MiniRtcSendReliableDataFrameToPeer(
        controller, data, size, stream, peer_id.data(), peer_id.size());
  }
  bool HasActiveController() {
    std::lock_guard<std::mutex> lock(peer_send_mutex);
    return !stopping.load(std::memory_order_acquire) && controller != nullptr;
  }
  android_controller::FileTransferSession files{
      [this](const char* stream, const char* data, size_t size) {
        return SendReliable(stream, data, size);
      },
      [this](uint32_t id, const std::string& name, double progress, bool sending,
             const std::string& path) {
        Event(10, {{"id", id}, {"name", name}, {"progress", progress},
                   {"sending", sending}, {"path", path}});
      }};

  mobile_controller::MobileFileBrowser browser{
      files,
      [this](const std::string& message) {
        return SendReliable(kControlStream, message.data(), message.size()) == 0;
      },
      [this](const std::string& event) { Event(15, event.data(), event.size()); }};

  void Event(int type, const char* data, size_t size) {
    const size_t limit = (type == 6) ? kMaxChunkedClipboardBytes : (1024 * 1024);
    if (stopping || size > limit) return;
    Environment scope;
    if (!scope.env) return;
    jbyteArray bytes = scope.env->NewByteArray(static_cast<jsize>(size));
    if (!bytes) return;
    scope.env->SetByteArrayRegion(bytes, 0, size, reinterpret_cast<const jbyte*>(data));
    scope.env->CallVoidMethod(owner, event_method, type, bytes);
    scope.env->DeleteLocalRef(bytes);
    if (scope.env->ExceptionCheck()) scope.env->ExceptionClear();
  }
  void Event(int type, const json& value) {
    const std::string data = value.dump(-1, ' ', false, json::error_handler_t::replace); Event(type, data.data(), data.size());
  }
  void PublishGamepadRumble(const GamepadRumble& rumble) {
    if (stopping.load(std::memory_order_acquire) || !rumble_method ||
        !ValidGamepadRumble(rumble)) {
      return;
    }
    Environment scope;
    auto* env = scope.env;
    if (!env || stopping.load(std::memory_order_acquire)) return;
    env->CallVoidMethod(
        owner, rumble_method,
        static_cast<jint>(rumble.slot),
        static_cast<jint>(rumble.large_motor),
        static_cast<jint>(rumble.small_motor),
        static_cast<jint>(ClampGamepadRumbleDuration(rumble.duration_ms)));
    if (env->ExceptionCheck()) env->ExceptionClear();
  }
  void Send(const char* stream, const std::string& data) {
    if (!data.empty()) SendReliable(stream, data.data(), data.size());
  }
  void Surface(JNIEnv* env, jobject surface) {
    bool bound = false;
    {
      std::lock_guard<std::mutex> lock(render_mutex);
      ++video_generation;
      renderer.Clear();
      DetachDecoderSurface();
      if (window) ANativeWindow_release(window);
      window = surface ? ANativeWindow_fromSurface(env, surface) : nullptr;
      surface_ready = window != nullptr;
      bound = surface_ready;
      width = height = 0;
      software_format = 0;
      active_dataspace = -1;
    }
    GlobalDiagnosticLogRing().PushEvent(
        bound ? "surface-bound native_window=valid"
              : "surface-destroyed native_window=null");
  }
  ~Session() {
    audio_output.SetEnabled(false);
    microphone.Stop();
    // API calls and destruction share the Java RTC executor. Release any
    // delivered input even when queued Java key-up events were cancelled.
    if (HasActiveController()) {
      GameEvent(static_cast<int>(mobile_controller::GameControl::reset), 0, 0, 0);
      for (int key : pressed_keys) {
        RemoteAction action{}; action.type = keyboard;
        action.k = {static_cast<size_t>(key), 0, false, key_up};
        Send(kKeyboardStream, action.to_json());
      }
      for (size_t button = 0; button < buttons.size(); ++button) {
        if (buttons[button] == ButtonState::up) continue;
        const auto flag = static_cast<MouseFlag>(MouseFlag::left_up + button * 2);
        if (buttons[button] == ButtonState::relative_down) {
          Send(kMouseStream, android_controller::RelativeMouseMessage(flag, 0, 0, 0));
        } else {
          RemoteAction action{};
          action.type = mouse;
          action.m = {game_pointer.x, game_pointer.y, 0, flag, false, 0.f, 0.f, 0};
          Send(kMouseStream, action.to_json());
        }
      }
      for (uint8_t slot = 0; slot < kMaxGamepadSlots; ++slot) {
        if (!active_gamepads[slot]) continue;
        RemoteAction action{};
        action.type = ControlType::gamepad_state;
        action.gamepad = MakeNeutralGamepadState(
            slot, false, gamepad_sequences[slot] + 1u);
        Send(kControlStream, action.to_json());
        active_gamepads[slot] = false;
      }
      if (extended_display_active.exchange(false, std::memory_order_acq_rel)) {
        const auto stop_cmd = mobile_controller::ExtendedDisplayCommandMessage(
            static_cast<int>(ExtendedDisplayAction::stop), "disconnect",
            static_cast<int>(ExtendedDisplayPlacement::right), 0, 0, 0, 0, false);
        Send(kControlStream, stop_cmd);
      }
    }
    stopping = true;
    std::shared_ptr<android_controller::PortForwardBridge> pf;
    {
      std::lock_guard<std::mutex> lock(port_forward_mutex);
      pf = std::move(port_forward);
    }
    // Stop and join the port-forward I/O thread strictly before destroying the peer.
    if (pf) pf->Stop();
    renderer.Stop();
    MiniRtcPeerPtr* ctrl = nullptr;
    {
      std::lock_guard<std::mutex> lock(peer_send_mutex);
      ctrl = controller;
      controller = nullptr;
    }
    if (ctrl) {
      if (remote.find(':') != std::string::npos) direct.Stop();
      else MiniRtcLeaveConnection(ctrl, remote.c_str());
      MiniRtcDestroyPeer(&ctrl);
    }
    audio_output.Stop();
    if (identity) MiniRtcDestroyPeer(&identity);
    Environment scope;
    Surface(scope.env, nullptr);
    if (scope.env) scope.env->DeleteGlobalRef(owner);
  }
};

void Signal(MiniRtcSignalStatus status, const char*, size_t, void* user) {
  auto* ctx = static_cast<CallbackContext*>(user);
  if (!ctx->controller && status == MiniRtcSignalConnected &&
      !ctx->owner->stopping && ctx->owner->identity) {
    // Report after every identity login, including reconnects. The server
    // ignores client_info sent through the temporary C- controller peer.
    constexpr char info[] =
        R"({"type":"client_info","version":"android-native","platform":"android"})";
    MiniRtcSendSignalMessage(ctx->owner->identity, info, sizeof(info) - 1);
  }
  if (!ctx->controller && ctx->owner->signal_status.exchange(status) != status)
    ++ctx->owner->signal_generation;
  const auto generation = ctx->owner->signal_generation.load();
  ctx->owner->Event(1, {{"controller", ctx->controller}, {"status", status}, {"generation", generation}});
}
void SignalMessage(const char* data, size_t size, void* user) {
  auto* ctx = static_cast<CallbackContext*>(user);
  if (!data || !size || size > 1024 * 1024) return;
  const auto generation = ctx->owner->signal_generation.load();
  auto message = json::parse(data, data + size, nullptr, false);
  if (!message.is_object() || !message.contains("type") || !message["type"].is_string()) return;
  const auto type = message["type"].get<std::string>();
  if (ctx->controller) {
    if (type == "join_delivery" || message.value("error_code", "") == "REMOTE_UNRESPONSIVE")
      ctx->owner->Event(11, message);
    return;
  }
  if (type == "announcements" || type == "announcements_changed") ctx->owner->Event(8, data, size);
  else if (type == "presence" || type == "presence_update") {
    message["generation"] = generation;
    ctx->owner->Event(9, message);
  }
}
void Connection(MiniRtcConnectionStatus status, const char*, size_t, void* user) {
  auto* ctx = static_cast<CallbackContext*>(user);
  if (ctx->controller && status >= MiniRtcConnectionDisconnected) {
    std::lock_guard<std::mutex> lock(ctx->owner->clipboard_mutex);
    ctx->owner->clipboard_assembler.Cancel();
  }
  if (ctx->controller && !ctx->owner->direct.Status(status)) ctx->owner->Event(2, {{"status", status}});
}
void Network(const char* id, size_t size, MiniRtcTraversalMode mode,
             const MiniRtcNetTrafficStats* stats, const char*, size_t, void* user) {
  auto* ctx = static_cast<CallbackContext*>(user);
  if (!ctx->controller && mode == MiniRtcTraversalUnknown && id && size) {
    ctx->owner->Event(3, id, size);
  } else if (ctx->controller && stats) {
    auto report = android_controller::NetworkReport(*stats, mode);
    const bool is_direct_ip = ctx->owner->remote.find(':') != std::string::npos;
    const MiniRtcTraversalMode effective_mode = is_direct_ip ? MiniRtcTraversalP2P : mode;
    const auto kind = gui_detail::ClassifyConnectionMode(
        effective_mode, *stats, is_direct_ip,
        is_direct_ip ? std::string_view(ctx->owner->remote) : std::string_view{});
    const auto mode_key = gui_detail::ConnectionModeKey(kind);
    report["connectionModeKey"] = std::string(mode_key.data(), mode_key.size());
    report["isDirect"] = gui_detail::IsDirectConnectionMode(kind);
    ctx->owner->Event(7, report);
  }
}
void Data(const char* data, size_t size, const char* sender, size_t sender_size,
          const char* stream, size_t stream_size, void* user) {
  auto* ctx = static_cast<CallbackContext*>(user);
  if (!ctx->controller || !data || !stream || size > 512 * 1024) return;
  const std::string name(stream, stream_size);
  if (name != kControlStream && size > kMaxClipboardBytes) return;
  if (name == kTunnelStream) {
    if (auto pf = ctx->owner->PortForward()) pf->OnReceiveFrame(data, size);
    return;
  }
  if (name == kFileStream) { ctx->owner->files.Receive(data, size); return; }
  if (name == kFileFeedbackStream) { ctx->owner->files.Ack(data, size); return; }
  if (name == kDataStream) {
    if (size <= 2048) {
      RemoteAction action{};
      if (action.from_json(std::string(data, size))) {
        if (action.type == ControlType::gamepad_rumble) {
          ctx->owner->PublishGamepadRumble(action.rumble);
        }
        FreeRemoteAction(action);
      }
    }
    return;
  }
  if (name == kMouseStream || name == kCursorImageStream) {
    if (size > kMaxCursorImageBase64 + 1024) return;
    RemoteAction action{};
    if (action.from_json(std::string(data, size))) {
      if (action.type == ControlType::cursor_image) {
        std::lock_guard lock(ctx->owner->cursor_mutex);
        ctx->owner->cursor.Store(action.cursor_bitmap);
        ctx->owner->PublishCursor();
      } else if (name == kMouseStream && action.type == ControlType::cursor_state) {
        std::lock_guard lock(ctx->owner->cursor_mutex);
        if (ctx->owner->cursor.Observe(action.cs))
          ctx->owner->PublishCursor(action.cs.position_update);
      }
      FreeRemoteAction(action);
    }
    return;
  }
  if (name == kControlStream) {
    auto* s = ctx->owner;
    // Serialize browser replies with UI requests and timers on NativeSession.RTC.
    if (mobile_controller::MobileFileBrowser::MayHandle(std::string_view(data, size))) {
      s->Event(14, data, size);
      return;
    }
    const auto response = s->windows_unlock.Handle(std::string_view(data, size), *s->trust,
        s->controller_login.substr(2), "CrossDesk Android", s->direct);
    if (!response.reply.empty()) s->Send(kControlStream, response.reply);
    if (!response.event.empty()) {
      json payload = {
          {"state", response.event},
          {"target", response.target},
          {"blank", response.allow_blank},
          {"platform", response.platform},
          {"manual", response.manual},
      };
      if (!response.unlock_nonce.empty()) {
        payload["unlock_nonce"] = response.unlock_nonce;
      }
      if (response.event == "offer") {
        payload["default_mode"] = response.default_mode;
        payload["password_supported"] = response.password_supported;
        payload["pin_supported"] = response.pin_supported;
        if (response.cooldown_remaining_ms > 0) {
          payload["cooldown_remaining_ms"] = response.cooldown_remaining_ms;
        }
      } else {
        if (!response.reason.empty()) {
          payload["reason"] = response.reason;
        }
        if (response.cooldown_remaining_ms > 0) {
          payload["cooldown_remaining_ms"] = response.cooldown_remaining_ms;
        }
      }
      s->Event(13, payload);
    }
    if (response.consumed) return;
    RemoteAction action{};
    if (action.from_json(std::string(data, size))) {
      if (action.type == ControlType::host_infomation) {
        ctx->owner->remote_supports_chunked_clipboard.store(
            action.i.supports_chunked_clipboard_text, std::memory_order_release);
        ctx->owner->host_supports_extended_video_quality.store(
            action.i.supports_extended_video_quality, std::memory_order_release);
        const char* host_plat = HostPlatformName(action.i.platform);
        if (host_plat && (std::strcmp(host_plat, "windows") == 0 ||
                          std::strcmp(host_plat, "macos") == 0 ||
                          std::strcmp(host_plat, "linux") == 0)) {
          std::lock_guard<std::mutex> plat_lock(ctx->owner->peer_send_mutex);
          ctx->owner->remote_platform = host_plat;
        }
        if (auto pf = ctx->owner->PortForward()) {
          pf->SetRemotePolicy(action.i.supports_port_forward,
                              action.i.port_forward_allowed,
                              action.i.port_forward_lan_allowed);
        }
        std::lock_guard lock(ctx->owner->cursor_mutex);
        ctx->owner->cursor.platform = action.i.platform;
        ctx->owner->PublishCursor();
      }
      if (action.type == ControlType::screen_lock_status) {
        const auto& lock = action.screen_lock_st;
        const std::string lock_platform(
            lock.platform, strnlen(lock.platform, sizeof(lock.platform)));
        const std::string lock_reason(
            lock.reason, strnlen(lock.reason, sizeof(lock.reason)));
        if (lock_platform == "windows" || lock_platform == "macos" ||
            lock_platform == "linux") {
          std::lock_guard<std::mutex> plat_lock(ctx->owner->peer_send_mutex);
          ctx->owner->remote_platform = lock_platform;
        }
        ctx->owner->Event(17, {
            {"locked", lock.locked},
            {"unlockable", lock.unlockable},
            {"password_supported", lock.password_supported},
            {"pin_supported", lock.pin_supported},
            {"default_mode", static_cast<int>(lock.default_mode)},
            {"cooldown_remaining_ms", lock.cooldown_remaining_ms},
            {"revision", lock.revision},
            {"platform", lock_platform},
            {"reason", lock_reason},
        });
        FreeRemoteAction(action);
        return;
      }
      if (action.type == microphone_status) {
        if (sender) ctx->owner->microphone.Reply(std::string_view(sender, sender_size), action.microphone);
        return;
      }
      if (action.type == ControlType::gamepad_rumble) {
        ctx->owner->PublishGamepadRumble(action.rumble);
        FreeRemoteAction(action);
        return;
      }
      if (action.type == ControlType::extended_display_status) {
        const auto state = action.extended_display_st.state;
        ctx->owner->extended_display_active.store(
            state == ExtendedDisplayState::active ||
                state == ExtendedDisplayState::provisioning,
            std::memory_order_release);
      }
      const auto message = action.to_json();
      ctx->owner->Event(4, message.data(), message.size());
      FreeRemoteAction(action);
    }
    return;
  }
  if (name == kClipboardStream) {
    const std::string_view packet(data, size);
    if (packet.size() >= web_clipboard::kHeaderBytes &&
        web_clipboard::Read32(packet.data()) == web_clipboard::kText) {
      std::string text;
      {
        std::lock_guard<std::mutex> lock(ctx->owner->clipboard_mutex);
        text = ctx->owner->clipboard_assembler.ReceiveText(packet, kMaxChunkedClipboardBytes);
      }
      if (!text.empty()) ctx->owner->Event(6, text.data(), text.size());
    } else {
      {
        std::lock_guard<std::mutex> lock(ctx->owner->clipboard_mutex);
        ctx->owner->clipboard_assembler.Cancel();
      }
      if (web_clipboard::ValidText(packet, kMaxClipboardBytes))
        ctx->owner->Event(6, data, size);
    }
  }
}
void Audio(const char* data, size_t size, const char*, size_t,
           const char* stream, size_t stream_size, void* user) {
  if (stream && std::string_view(stream, stream_size) == kMicrophoneStream) return;
  auto* ctx = static_cast<CallbackContext*>(user);
  auto* s = ctx->owner;
  if (!ctx->controller || s->stopping || !data || !size || size > 23040) return;
  if (s->audio_output.Push(data, size)) return;
  Environment scope;
  if (!scope.env) return;
  auto bytes = scope.env->NewByteArray(size);
  if (!bytes) return;
  scope.env->SetByteArrayRegion(bytes, 0, size, reinterpret_cast<const jbyte*>(data));
  scope.env->CallVoidMethod(s->owner, s->audio_method, bytes);
  scope.env->DeleteLocalRef(bytes);
  if (scope.env->ExceptionCheck()) scope.env->ExceptionClear();
}
void Video(const MiniRtcVideoFrame* frame, const char*, size_t,
           const char* stream, size_t stream_size, void* user) {
  auto* ctx = static_cast<CallbackContext*>(user);
  auto* s = ctx->owner;
  const auto generation = s->video_generation.load();
  if (!ctx->controller || s->stopping || !s->surface_ready || !frame || !stream ||
      std::string(stream, stream_size) != MakeDisplayStreamId(s->display.load())) return;
  auto picture = VideoPicture::RetainOrCopy(*frame, generation);
  if (picture) s->renderer.Submit(std::move(*picture));
}
// android.graphics.ImageFormat.YV12 uses Y, V, U planes with aligned chroma rows.
constexpr int kYv12 = 0x32315659;
using SetWindowDataSpace = int32_t (*)(ANativeWindow*, int32_t);

SetWindowDataSpace ResolveSetWindowDataSpace() {
  // ANativeWindow_setBuffersDataSpace requires Android 9 (API 28)+.
  if (android_get_device_api_level() < 28) return nullptr;
  static const auto set_space = reinterpret_cast<SetWindowDataSpace>(
      dlsym(RTLD_DEFAULT, "ANativeWindow_setBuffersDataSpace"));
  return set_space;
}

int32_t ToAndroidDataSpace(android_controller::WindowColorTarget target) {
  using android_controller::WindowColorTarget;
  switch (target) {
    case WindowColorTarget::kBt2020Pq:
      return ADATASPACE_BT2020_PQ;
    case WindowColorTarget::kBt709:
      return ADATASPACE_BT709;
    case WindowColorTarget::kSrgb:
      return ADATASPACE_SRGB;
    case WindowColorTarget::kBt601_625:
      return ADATASPACE_BT601_625;
    case WindowColorTarget::kUnknown:
    default:
      return ADATASPACE_UNKNOWN;
  }
}

void ApplySurfaceDataSpace(Session* s, const VideoPicture& picture) {
  auto set_space = ResolveSetWindowDataSpace();
  if (!set_space || !s->window) return;
  const bool should_apply = VideoPicture::ShouldApplySurfaceDataSpace(
      picture.IsHdr10(), s->active_dataspace == ADATASPACE_BT2020_PQ);
  if (!should_apply) return;
  const int32_t desired = ToAndroidDataSpace(
      picture.ResolveWindowColorTarget(/*is_surface=*/true, /*is_rgba=*/false));
  if (desired == s->active_dataspace) return;
  if (set_space(s->window, desired) == 0) {
    s->active_dataspace = desired;
    return;
  }
  if (desired == ADATASPACE_BT2020_PQ) {
    const int32_t fallback = ADATASPACE_BT709;
    if (s->active_dataspace != fallback && set_space(s->window, fallback) == 0) {
      s->active_dataspace = fallback;
    }
  }
}

bool ApplySoftwareDataSpace(ANativeWindow* window, const VideoPicture& picture,
                            int format, int32_t* active_dataspace) {
  auto set_space = ResolveSetWindowDataSpace();
  if (!set_space) {
    if (active_dataspace) *active_dataspace = -1;
    return format != kYv12;
  }
  const bool is_rgba = (format == WINDOW_FORMAT_RGBA_8888);
  const int32_t desired = ToAndroidDataSpace(
      picture.ResolveWindowColorTarget(/*is_surface=*/false, is_rgba));
  if (active_dataspace && *active_dataspace == desired) return true;
  if (set_space(window, desired) == 0) {
    if (active_dataspace) *active_dataspace = desired;
    return true;
  }
  if (desired == ADATASPACE_BT2020_PQ) {
    const int32_t sdr_fallback = is_rgba ? ADATASPACE_SRGB : ADATASPACE_BT709;
    if (set_space(window, sdr_fallback) == 0) {
      if (active_dataspace) *active_dataspace = sdr_fallback;
      return true;
    }
  }
  if (format == kYv12 && desired != ADATASPACE_BT601_625) {
    if (set_space(window, ADATASPACE_BT601_625) == 0) {
      if (active_dataspace) *active_dataspace = ADATASPACE_BT601_625;
      return true;
    }
    return false;
  }
  if (is_rgba && desired != ADATASPACE_UNKNOWN) {
    if (set_space(window, ADATASPACE_UNKNOWN) == 0) {
      if (active_dataspace) *active_dataspace = ADATASPACE_UNKNOWN;
      return true;
    }
  }
  return is_rgba;
}

bool ConfigureSoftwareWindow(ANativeWindow* window, const VideoPicture& picture,
                             int format, int32_t* active_dataspace) {
  // Android 8 lacks the dataspace setter. Use the RGB path on those devices.
  auto set_space = ResolveSetWindowDataSpace();
  if (format == kYv12 && !set_space) return false;
  if (ANativeWindow_setBuffersGeometry(window, picture.width, picture.height, format) != 0) return false;
  if (active_dataspace) *active_dataspace = -1;
  return ApplySoftwareDataSpace(window, picture, format, active_dataspace);
}

bool PostSoftwarePicture(ANativeWindow* window, const VideoPicture& picture, int format) {
  ANativeWindow_Buffer buffer{};
  if (ANativeWindow_lock(window, &buffer, nullptr) != 0) return false;
  const int w = picture.width, h = picture.height;
  auto* bits = static_cast<uint8_t*>(buffer.bits);
  int result = -1;
  if (bits && buffer.format == format && buffer.width == w && buffer.height == h && buffer.stride >= w) {
    if (format == kYv12 && buffer.stride % 16 == 0) {
      const int chroma_stride = (buffer.stride / 2 + 15) & ~15;
      auto* v = bits + size_t(buffer.stride) * h;
      auto* u = v + size_t(chroma_stride) * (h / 2);
      result = libyuv::NV12ToI420(picture.Y(), picture.YStride(), picture.UV(), picture.UVStride(),
                                  bits, buffer.stride, u, chroma_stride, v, chroma_stride, w, h);
    } else if (format == WINDOW_FORMAT_RGBA_8888 && buffer.stride <= INT_MAX / 4) {
      result = libyuv::NV12ToABGR(picture.Y(), picture.YStride(), picture.UV(), picture.UVStride(),
                                  bits, buffer.stride * 4, w, h);
    }
  }
  return ANativeWindow_unlockAndPost(window) == 0 && result == 0;
}

void RenderVideo(Session* s, VideoPicture picture) {
  const auto w = picture.width, h = picture.height;
  std::lock_guard<std::mutex> lock(s->render_mutex);
  if (s->stopping || !s->window || picture.generation != s->video_generation) return;
  const bool size_changed = s->width != w || s->height != h;
  if (picture.IsSurface()) {
    ApplySurfaceDataSpace(s, picture);
    if (picture.RenderSurface(s->window) != 0) return;
    // Keep a consumed token to detach the codec before Surface destruction,
    // monitor switching, or CPU rendering after a software fallback.
    s->surface_picture = picture;
  } else {
    const bool was_surface = s->surface_picture.has_value();
    s->DetachDecoderSurface();
    if (size_changed || was_surface || !s->software_format) {
      s->software_format =
          ConfigureSoftwareWindow(s->window, picture, kYv12, &s->active_dataspace)
              ? kYv12
              : 0;
    } else {
      ApplySoftwareDataSpace(s->window, picture, s->software_format,
                             &s->active_dataspace);
    }
    // Some gralloc implementations accept YV12 geometry but refuse a CPU lock.
    // Retry the same frame in RGBA and remember the working layout.
    if (s->software_format != kYv12 || !PostSoftwarePicture(s->window, picture, kYv12)) {
      if (s->software_format != WINDOW_FORMAT_RGBA_8888 &&
          !ConfigureSoftwareWindow(s->window, picture, WINDOW_FORMAT_RGBA_8888,
                                   &s->active_dataspace)) return;
      s->software_format = WINDOW_FORMAT_RGBA_8888;
      if (!PostSoftwarePicture(s->window, picture, s->software_format)) return;
    }
  }
  // The latest-frame worker owns this thread and joins it before peer teardown.
  // Keep it attached across statistics callbacks and detach at thread exit.
  thread_local Environment scope;
  if (size_changed) {
    s->width = w; s->height = h;
    char msg[128]{};
    std::snprintf(msg, sizeof(msg),
                  "video-size %ux%u display=%d surface=%d",
                  w, h, s->display.load(), picture.IsSurface() ? 1 : 0);
    GlobalDiagnosticLogRing().PushEvent(msg);
    s->Event(5, {{"width", w}, {"height", h}, {"display", s->display.load()}});
  }
  // Measure through display submission, using MiniRTC's calibrated capture clock.
  int64_t now = 0;
  {
    std::lock_guard<std::mutex> send_lock(s->peer_send_mutex);
    if (!s->stopping.load(std::memory_order_acquire) && s->controller) {
      now = MiniRtcGetSystemTimeMicros(s->controller);
    }
  }
  const double latency = android_controller::VideoLatencyMilliseconds(
      picture.captured_us, picture.received_us, now);
  if (scope.env) {
    scope.env->CallVoidMethod(s->owner, s->frame_method, static_cast<jlong>(++s->frame_id), latency, static_cast<jint>(w), static_cast<jint>(h));
    if (scope.env->ExceptionCheck()) scope.env->ExceptionClear();
  }
}
MiniRtcParams Parameters(Session* s, bool controller) {
  MiniRtcParams p{};
  std::snprintf(p.signal_server_ip, sizeof(p.signal_server_ip), "%s", s->host.c_str());
  std::snprintf(p.log_path, sizeof(p.log_path), "%s", s->log_path.c_str());
  p.signal_server_port = s->port;
  p.hardware_acceleration = true;
  // MediaCodec returns retained Surface buffers; software fallback returns
  // pooled CPU NV12 with the same ownership contract.
  p.native_video_output = controller;
  p.turn_mode = MiniRtcTurnAutoUdpTcp;
  p.enable_srtp = true;
  p.video_content_type = MiniRtcVideoContentTypeScreenContent;
  p.video_quality = MiniRtcVideoQualityMedium;
  p.video_frame_rate = 60;
  p.video_degradation_preference = MiniRtcVideoDegradationPreferenceMaintainResolution;
  p.on_signal_status = Signal; p.on_connection_status = Connection;
  p.on_signal_message = SignalMessage;
  p.on_net_status_report = Network; p.on_receive_data_buffer = Data;
  p.on_receive_video_frame = Video; p.on_receive_audio_buffer = Audio;
  p.user_id = (controller ? s->controller_login : s->identity_login).c_str();
  p.user_data = controller ? &s->controller_context : &s->identity_context;
  return p;
}
Session* From(jlong handle) { return reinterpret_cast<Session*>(handle); }
} // namespace

extern "C" JNIEXPORT jint JNI_OnLoad(JavaVM* java_vm, void*) {
  vm = java_vm;
  if (MiniRtcSetAndroidJavaVm(java_vm) != 0) return JNI_ERR;
  (void)EnsureDiagnosticLoggingConfigured();
  return JNI_VERSION_1_6;
}
#define JNI_METHOD(name) Java_cn_crossdesk_mobile_NativeSession_##name
extern "C" JNIEXPORT jstring JNICALL JNI_METHOD(nGenerateTrustKey)(JNIEnv* env, jclass) {
  try {
    auto seed = mobile_controller::DeviceTrustIdentity::GeneratePrivateKey();
    auto result = env->NewStringUTF(seed.c_str());
    mobile_controller::DeviceTrustIdentity::ClearSecret(seed);
    return result;
  } catch (const std::exception&) { return nullptr; }
}
extern "C" JNIEXPORT jstring JNICALL JNI_METHOD(nTrustInfo)(
    JNIEnv* env, jclass, jstring key, jstring device_id) {
  try {
    auto seed = String(env, key);
    // Clean the temporary JNI copy even when key validation fails.
    struct Clean { std::string& value; ~Clean() { mobile_controller::DeviceTrustIdentity::ClearSecret(value); } } clean{seed};
    mobile_controller::DeviceTrustIdentity trust(seed);
    const auto info = json{{"pairing", trust.PairingInfo(String(env, device_id), "CrossDesk Android")},
                           {"fingerprint", trust.Fingerprint()}}.dump();
    return env->NewStringUTF(info.c_str());
  } catch (const std::exception&) { return nullptr; }
}
extern "C" JNIEXPORT jboolean JNICALL JNI_METHOD(nValidAppVersion)(
    JNIEnv* env, jclass, jstring version) {
  return version && env->GetStringUTFLength(version) < 64 &&
         crossdesk::IsValidAppVersion(String(env, version));
}
extern "C" JNIEXPORT jboolean JNICALL JNI_METHOD(nHasAppUpdate)(
    JNIEnv* env, jclass, jstring version, jbyteArray release_json) {
  if (!release_json) return false;
  const auto size = env->GetArrayLength(release_json);
  if (size <= 0 || size > 256 * 1024) return false;
  std::string data(size, '\0');
  env->GetByteArrayRegion(release_json, 0, size, reinterpret_cast<jbyte*>(data.data()));
  if (env->ExceptionCheck()) return false;
  const auto latest = crossdesk::ParseVersionInfoJSON(data);
  return latest && crossdesk::AvailableAppUpdate(String(env, version), *latest).has_value();
}
extern "C" JNIEXPORT jstring JNICALL JNI_METHOD(nCheckMobileUpdate)(
    JNIEnv* env, jclass, jstring version, jbyteArray release_json) {
  if (!version || !release_json) return nullptr;
  const auto size = env->GetArrayLength(release_json);
  if (size <= 0 || size > 256 * 1024) return nullptr;
  std::string data(size, '\0');
  env->GetByteArrayRegion(release_json, 0, size, reinterpret_cast<jbyte*>(data.data()));
  if (env->ExceptionCheck()) return nullptr;
  const auto result = crossdesk::CheckPlatformAppUpdate(
      String(env, version), data, "android-arm64");
  return result ? env->NewStringUTF(result->c_str()) : nullptr;
}
extern "C" JNIEXPORT jlong JNICALL JNI_METHOD(nCreate)(
    JNIEnv* env, jclass, jobject owner, jstring host, jint port, jstring identity,
    jstring log_path, jstring certificates, jstring trust_key, jboolean controller_only) {
  try {
    auto s = std::make_unique<Session>();
    s->owner = env->NewGlobalRef(owner);
    auto cls = env->GetObjectClass(owner);
    s->event_method = env->GetMethodID(cls, "onNativeEvent", "(I[B)V");
    s->cursor_method = env->GetMethodID(cls, "onNativeCursor", "(I[IIIIIFZZIFFFF)V");
    s->audio_method = env->GetMethodID(cls, "onNativeAudio", "([B)V");
    s->frame_method = env->GetMethodID(cls, "onNativeVideoFrame", "(JDII)V");
    s->rumble_method = env->GetMethodID(cls, "onNativeGamepadRumble", "(IIII)V");
    if (!s->event_method || !s->cursor_method || !s->audio_method ||
        !s->frame_method || !s->rumble_method || env->ExceptionCheck()) {
      return 0;
    }
    auto proxy_field = env->GetFieldID(cls, "signalingProxy", "Ljava/lang/String;");
    if (!proxy_field) return 0;
    auto full = env->GetFieldID(cls, "proxyRemoteSession", "Z");
    if (!full) return 0;
    s->proxy_remote_session = env->GetBooleanField(owner, full);
    auto proxy = static_cast<jstring>(env->GetObjectField(owner, proxy_field));
    if (!proxy || env->ExceptionCheck()) return 0;
    s->proxy = String(env, proxy);
    if (env->ExceptionCheck()) return 0;
    env->DeleteLocalRef(proxy);
    auto cache_field = env->GetFieldID(cls, "cacheDirectory", "Ljava/lang/String;");
    if (!cache_field) return 0;
    auto cache = static_cast<jstring>(env->GetObjectField(owner, cache_field));
    if (!cache || env->ExceptionCheck()) return 0;
    s->cache_directory = String(env, cache);
    env->DeleteLocalRef(cache);
    if (env->ExceptionCheck()) return 0;
    env->DeleteLocalRef(cls);
    s->host = String(env, host); s->port = port;
    s->identity_login = String(env, identity); s->log_path = String(env, log_path);
    auto seed = String(env, trust_key);
    struct Clean { std::string& value; ~Clean() { mobile_controller::DeviceTrustIdentity::ClearSecret(value); } } clean{seed};
    s->trust = std::make_unique<mobile_controller::DeviceTrustIdentity>(seed);
    // The bundle is exported from Android's system CA store, never user CAs
    // or the build machine's certificate store. MiniRTC on Android explicitly
    // loads this path: OpenSSL's default loader ignores SSL_CERT_FILE in an
    // Android app process (AT_SECURE=1). Chain and hostname checks stay enabled.
    const auto bundle = String(env, certificates);
    // An ID-based controller starts after the identity peer has configured TLS.
    if (!controller_only) {
      if (bundle.empty()) {
        throw std::runtime_error("Unable to configure Android trust bundle");
      }
      static std::once_flag ssl_cert_once;
      static std::mutex ssl_cert_mutex;
      static std::string configured_bundle;
      static bool ssl_cert_ok = false;
      std::call_once(ssl_cert_once, [&]() {
        std::lock_guard<std::mutex> lock(ssl_cert_mutex);
        if (setenv("SSL_CERT_FILE", bundle.c_str(), 1) == 0) {
          configured_bundle = bundle;
          ssl_cert_ok = true;
        }
      });
      if (!ssl_cert_ok) {
        throw std::runtime_error("Unable to configure Android trust bundle");
      }
      std::lock_guard<std::mutex> lock(ssl_cert_mutex);
      if (configured_bundle != bundle) {
        // Production always uses one fixed path; this only runs when isolated
        // instrumentation tests swap temporary trust bundles between sessions.
        if (setenv("SSL_CERT_FILE", bundle.c_str(), 1) != 0) {
          throw std::runtime_error("Unable to configure Android trust bundle");
        }
        configured_bundle = bundle;
      }
    }
    // Keep redacted INFO+ diagnostics in a bounded in-memory ring buffer and
    // rotate redacted lines to 0600 connection-events.log so post-crash exports
    // retain previous session history without ever persisting credentials.
    if (!EnsureDiagnosticLoggingConfigured())
      throw std::runtime_error("Unable to configure MiniRTC logging");
    ConfigureDiagnosticLogPersistence(s->log_path);
    if (controller_only) return reinterpret_cast<jlong>(s.release());
    auto params = Parameters(s.get(), false);
    s->identity = mobile_controller::CreateIdPeer(params, s->proxy, s->proxy_remote_session,
                                                 s->cache_directory.c_str());
    MiniRtcSetDiagnosticDirectory(s->identity, (std::filesystem::path(s->log_path).parent_path() / "diagnostics").c_str());
    const auto announcement_cache = std::filesystem::path(s->log_path).parent_path() / "announcement_catalog";
    MiniRtcSetAnnouncementCacheDirectory(s->identity, announcement_cache.c_str());
    if (!s->identity || MiniRtcInit(s->identity) != 0) return 0;
    return reinterpret_cast<jlong>(s.release());
  } catch (const std::exception&) { return 0; }
}
extern "C" JNIEXPORT jstring JNICALL JNI_METHOD(diagnosticReport)(
    JNIEnv* env, jclass, jstring directory, jstring host, jint port, jboolean failure) {
  char report[2048]{};
  MiniRtcReadDiagnosticReport(String(env, directory).c_str(), String(env, host).c_str(),
                              port, failure, report, sizeof(report));
  return env->NewStringUTF(report);
}
extern "C" JNIEXPORT jbyteArray JNICALL JNI_METHOD(diagnosticLogs)(JNIEnv* env, jclass) {
  const std::string logs = GlobalDiagnosticLogRing().Snapshot();
  jbyteArray bytes = env->NewByteArray(static_cast<jsize>(logs.size()));
  if (!bytes) return nullptr;
  if (!logs.empty()) {
    env->SetByteArrayRegion(bytes, 0, static_cast<jsize>(logs.size()),
                            reinterpret_cast<const jbyte*>(logs.data()));
  }
  return bytes;
}
extern "C" JNIEXPORT void JNICALL JNI_METHOD(setDiagnosticLogDirectory)(
    JNIEnv* env, jclass, jstring directory) {
  (void)EnsureDiagnosticLoggingConfigured();
  ConfigureDiagnosticLogPersistence(String(env, directory));
}
extern "C" JNIEXPORT void JNICALL JNI_METHOD(recordDiagnosticEvent)(
    JNIEnv* env, jclass, jstring event) {
  if (!event) return;
  const std::string text = String(env, event);
  if (text.empty()) return;
  GlobalDiagnosticLogRing().PushEvent(text);
}

extern "C" JNIEXPORT jstring JNICALL JNI_METHOD(normalizeProxy)(JNIEnv* env, jclass, jstring input, jboolean full) {
  const auto value = String(env, input);
  char url[MiniRtcSignalingProxyCapacity];
  const auto normalize = full ? MiniRtcNormalizeNetworkProxy : MiniRtcNormalizeSignalingProxy;
  if (normalize(value.data(), value.size(), url, sizeof(url)) != 0) return nullptr;
  return env->NewStringUTF(url);
}
extern "C" JNIEXPORT jstring JNICALL JNI_METHOD(directEndpoint)(JNIEnv* env, jclass, jstring input) {
  auto endpoint = mobile_controller::DirectConnection::Endpoint(String(env, input));
  return env->NewStringUTF(endpoint.c_str());
}
extern "C" JNIEXPORT jboolean JNICALL JNI_METHOD(isDomainEndpoint)(JNIEnv* env, jclass, jstring input) {
  return mobile_controller::DirectConnection::IsDomain(String(env, input));
}
namespace {
MiniRtcVideoCodec ResolveAutoVideoCodec() {
  MiniRtcVideoCapabilities caps{};
  caps.struct_size = sizeof(caps);
  if (MiniRtcQueryVideoCapabilities(&caps) == 0 && caps.hevc_hw_decode) {
    return MiniRtcVideoCodecH265;
  }
  return MiniRtcVideoCodecH264;
}
}  // namespace

extern "C" JNIEXPORT jboolean JNICALL JNI_METHOD(nSetPreferredVideoCodec)(
    JNIEnv*, jclass, jlong handle, jint codec) {
  auto* s = From(handle);
  if (!s || s->stopping) return JNI_FALSE;
  MiniRtcVideoCodec mapped = MiniRtcVideoCodecH264;
  switch (codec) {
    case 0: mapped = ResolveAutoVideoCodec(); break;
    case 1: mapped = MiniRtcVideoCodecH264Only; break;
    case 2: mapped = MiniRtcVideoCodecH265; break;
    case 3: mapped = MiniRtcVideoCodecAV1; break;
    default: return JNI_FALSE;
  }
  s->preferred_video_codec.store(mapped, std::memory_order_release);
  char msg[128]{};
  std::snprintf(msg, sizeof(msg), "codec-selected pref=%d resolved=%s",
                static_cast<int>(codec), VideoCodecLogName(mapped));
  GlobalDiagnosticLogRing().PushEvent(msg);
  return JNI_TRUE;
}
extern "C" JNIEXPORT jboolean JNICALL JNI_METHOD(nConnect)(
    JNIEnv* env, jclass, jlong handle, jstring identity, jstring remote, jstring password, jstring expectedKey, jboolean saved, jboolean force_relay, jboolean unlock) {
  auto* s = From(handle);
  if (!s || s->HasActiveController()) return false;
  s->controller_login = "C-" + String(env, identity);
  s->remote = String(env, remote);
  const bool is_direct = s->remote.find(':') != std::string::npos;
  const bool use_force_relay = force_relay != JNI_FALSE && !is_direct;
  s->host_supports_extended_video_quality.store(false, std::memory_order_release);
  {
    std::lock_guard<std::mutex> plat_lock(s->peer_send_mutex);
    s->remote_platform.clear();
  }
  s->windows_unlock.Start(unlock, s->host, s->port, s->remote);
  auto params = Parameters(s, true);
  const auto codec = s->preferred_video_codec.load(std::memory_order_acquire);
  params.av1_encoding = (codec == MiniRtcVideoCodecAV1);
  if (use_force_relay) params.turn_mode = MiniRtcTurnForceUdpTcp;
  MiniRtcPeerPtr* ctrl = CreateControllerPeer(
      params, s->proxy, s->proxy_remote_session, s->cache_directory.c_str(), codec);
  if (!ctrl) return false;
  MiniRtcSetDiagnosticDirectory(ctrl, (std::filesystem::path(s->log_path).parent_path() / "diagnostics").c_str());
  MiniRtcAddAudioStream(ctrl, kAudioStream);
  MiniRtcSetAudioOutputChannels(ctrl, kHostAudioStream, 2);
  MiniRtcSetAudioOutputChannels(ctrl, kAudioStream, 2);
  MiniRtcAddAudioStream(ctrl, kMicrophoneStream);
  MiniRtcAddDataStream(ctrl, kDataStream, false);
  for (const char* name : {kMouseStream, kKeyboardStream, kControlStream,
                          kCursorImageStream, kClipboardStream, kFileStream,
                          kFileFeedbackStream, kTunnelStream}) MiniRtcAddDataStream(ctrl, name, true);
  {
    std::lock_guard<std::mutex> lock(s->peer_send_mutex);
    s->controller = ctrl;
  }
  s->InitPortForward();
  if (is_direct) {
    return s->direct.Start(ctrl, s->remote, String(env, password),
        String(env, expectedKey), saved, [s](MiniRtcConnectionStatus status, const std::string& detail) {
          s->Event(2, {{"status", status}, {"detail", detail}});
        });
  }
  if (MiniRtcInit(ctrl) != 0) return false;
  const auto join = s->remote + "@" + String(env, password);
  return MiniRtcJoinConnection(ctrl, join.c_str()) == 0;
}
extern "C" JNIEXPORT jboolean JNICALL JNI_METHOD(nWindowsUnlock)(
    JNIEnv* env, jclass, jlong handle, jstring target, jbyteArray password, jboolean blank,
    jstring mode) {
  auto* s = From(handle);
  if (!s || !s->HasActiveController() || !password) return false;
  const auto size = env->GetArrayLength(password);
  if (size < 0 || size > 1024) return false;
  std::string bytes(static_cast<size_t>(size), '\0');
  if (size > 0) {
    env->GetByteArrayRegion(password, 0, size, reinterpret_cast<jbyte*>(bytes.data()));
  }
  const std::string target_str = String(env, target);
  const std::string mode_str = String(env, mode);
  const auto packet = env->ExceptionCheck() ? std::string{} :
      s->windows_unlock.Submit(target_str, bytes, blank != JNI_FALSE, mode_str);
  mobile_controller::DeviceTrustIdentity::ClearSecret(bytes);
  return !packet.empty() && s->SendReliable(kControlStream, packet.data(), packet.size()) == 0;
}
extern "C" JNIEXPORT jboolean JNICALL JNI_METHOD(nRequestRemoteUnlock)(
    JNIEnv*, jclass, jlong handle, jboolean manual) {
  auto* s = From(handle);
  if (!s || !s->HasActiveController()) return JNI_FALSE;
  std::string platform;
  {
    std::lock_guard<std::mutex> plat_lock(s->peer_send_mutex);
    platform = s->remote_platform;
  }
  const auto packet = s->windows_unlock.RequestUnlock(platform, manual != JNI_FALSE);
  return !packet.empty() && s->SendReliable(kControlStream, packet.data(), packet.size()) == 0
      ? JNI_TRUE : JNI_FALSE;
}
extern "C" JNIEXPORT void JNICALL JNI_METHOD(nReady)(
    JNIEnv* env, jclass, jlong handle, jstring version, jbyteArray preferences,
    jboolean tunnel_only, jboolean file_transfer_only,
    jboolean remote_update_only, jboolean extended_display_only) {
  auto* s = From(handle); if (!s || !s->HasActiveController()) return;
  const bool no_screen = tunnel_only != JNI_FALSE ||
                         file_transfer_only != JNI_FALSE ||
                         remote_update_only != JNI_FALSE;
  const bool ext_display = !no_screen && extended_display_only != JNI_FALSE;
  std::string pref_bytes;
  if (!no_screen && !ext_display && preferences &&
      env->GetArrayLength(preferences) <= 65536) {
    pref_bytes.resize(env->GetArrayLength(preferences));
    env->GetByteArrayRegion(preferences, 0, pref_bytes.size(),
                            reinterpret_cast<jbyte*>(pref_bytes.data()));
    if (env->ExceptionCheck()) pref_bytes.clear();
  }
  const auto payload = mobile_controller::ReadyHostInfoMessage(
      String(env, version), pref_bytes, tunnel_only != JNI_FALSE,
      file_transfer_only != JNI_FALSE, remote_update_only != JNI_FALSE,
      ext_display);
  s->Send(kControlStream, AdvertiseReadyCapabilities(payload));
}
extern "C" JNIEXPORT jboolean JNICALL JNI_METHOD(nPromoteHeadlessForLegacyUpdate)(
    JNIEnv* env, jclass, jlong handle, jstring version) {
  auto* s = From(handle);
  if (!s || !s->HasActiveController()) return JNI_FALSE;
  const auto pause_before = mobile_controller::PausedPreviewSubscriptionMessage(
      s->NextPreviewSubscriptionSeq());
  const auto promote_payload =
      mobile_controller::PromoteHeadlessForLegacyUpdateHostInfoMessage(
          String(env, version));
  if (pause_before.empty() || promote_payload.empty()) return JNI_FALSE;
  const auto promote_message = AdvertiseReadyCapabilities(promote_payload);
  const auto pause_after = mobile_controller::PausedPreviewSubscriptionMessage(
      s->NextPreviewSubscriptionSeq());
  if (pause_after.empty()) return JNI_FALSE;
  const int r1 = s->SendReliable(kControlStream, pause_before.data(), pause_before.size());
  const int r2 = s->SendReliable(kControlStream, promote_message.data(), promote_message.size());
  const int r3 = s->SendReliable(kControlStream, pause_after.data(), pause_after.size());
  if (r2 == 0) {
    s->headless_preview_paused.store(true, std::memory_order_release);
  }
  return (r1 == 0 && r2 == 0 && r3 == 0) ? JNI_TRUE : JNI_FALSE;
}
extern "C" JNIEXPORT jboolean JNICALL JNI_METHOD(nSendExtendedDisplayCommand)(
    JNIEnv* env, jclass, jlong handle, jint action, jstring request_id,
    jint placement, jint width, jint height, jint refresh_rate,
    jint dpi_percent, jboolean allow_input, jboolean has_custom_position,
    jint custom_left, jint custom_top) {
  auto* s = From(handle);
  if (!s || !s->HasActiveController()) return JNI_FALSE;
  const auto data = mobile_controller::ExtendedDisplayCommandMessage(
      static_cast<int>(action), String(env, request_id),
      static_cast<int>(placement), static_cast<int>(width),
      static_cast<int>(height), static_cast<int>(refresh_rate),
      static_cast<int>(dpi_percent), allow_input != JNI_FALSE,
      has_custom_position != JNI_FALSE, static_cast<int>(custom_left),
      static_cast<int>(custom_top));
  if (data.empty()) return JNI_FALSE;
  const bool ok = s->SendReliable(kControlStream, data.data(), data.size()) == 0;
  if (ok) {
    if (action == static_cast<jint>(ExtendedDisplayAction::start)) {
      s->extended_display_active.store(true, std::memory_order_release);
    } else if (action == static_cast<jint>(ExtendedDisplayAction::stop)) {
      s->extended_display_active.store(false, std::memory_order_release);
    }
  }
  return ok ? JNI_TRUE : JNI_FALSE;
}
extern "C" JNIEXPORT jboolean JNICALL JNI_METHOD(nPromoteToDesktop)(
    JNIEnv* env, jclass, jlong handle, jstring version, jbyteArray preferences) {
  auto* s = From(handle);
  if (!s || !s->HasActiveController()) return false;
  std::string pref_bytes;
  if (preferences && env->GetArrayLength(preferences) <= 65536) {
    pref_bytes.resize(env->GetArrayLength(preferences));
    env->GetByteArrayRegion(preferences, 0, pref_bytes.size(), reinterpret_cast<jbyte*>(pref_bytes.data()));
    if (env->ExceptionCheck()) pref_bytes.clear();
  }
  const auto payload = android_controller::BuildPromoteToDesktopMessage(String(env, version), pref_bytes);
  if (payload.empty()) return false;
  const auto message = AdvertiseReadyCapabilities(payload);
  const bool sent = s->SendReliable(kControlStream, message.data(), message.size()) == 0;
  if (sent && s->headless_preview_paused.exchange(false, std::memory_order_acq_rel)) {
    const auto resume = mobile_controller::InteractivePreviewSubscriptionMessage(
        s->NextPreviewSubscriptionSeq(), true);
    if (!resume.empty()) {
      s->SendReliable(kControlStream, resume.data(), resume.size());
    }
  }
  return sent;
}
extern "C" JNIEXPORT jstring JNICALL JNI_METHOD(nPortForwardAddRule)(
    JNIEnv* env, jclass, jlong handle, jstring id, jstring label, jint local_port,
    jstring remote_host, jint remote_port, jboolean allow_lan) {
  auto* s = From(handle);
  if (!s || s->stopping) return env->NewStringUTF(R"({"ok":false,"error":"engine_unavailable"})");
  auto pf = s->PortForward();
  if (!pf) return env->NewStringUTF(R"({"ok":false,"error":"engine_unavailable"})");
  const auto result = pf->AddAndStartRule(
      String(env, id), String(env, label), static_cast<int>(local_port),
      String(env, remote_host), static_cast<int>(remote_port), allow_lan != JNI_FALSE);
  return env->NewStringUTF(result.c_str());
}
extern "C" JNIEXPORT jstring JNICALL JNI_METHOD(nPortForwardStartRule)(
    JNIEnv* env, jclass, jlong handle, jstring rule_id, jboolean allow_lan) {
  auto* s = From(handle);
  if (!s || s->stopping) return env->NewStringUTF(R"({"ok":false,"error":"engine_unavailable"})");
  auto pf = s->PortForward();
  if (!pf) return env->NewStringUTF(R"({"ok":false,"error":"engine_unavailable"})");
  const auto result = pf->StartRule(String(env, rule_id), allow_lan != JNI_FALSE);
  return env->NewStringUTF(result.c_str());
}
extern "C" JNIEXPORT jboolean JNICALL JNI_METHOD(nPortForwardStopRule)(
    JNIEnv* env, jclass, jlong handle, jstring rule_id) {
  auto* s = From(handle);
  if (!s || s->stopping) return false;
  auto pf = s->PortForward();
  return pf && pf->StopRule(String(env, rule_id));
}
extern "C" JNIEXPORT jboolean JNICALL JNI_METHOD(nPortForwardRemoveRule)(
    JNIEnv* env, jclass, jlong handle, jstring rule_id) {
  auto* s = From(handle);
  if (!s || s->stopping) return false;
  auto pf = s->PortForward();
  return pf && pf->RemoveRule(String(env, rule_id));
}
extern "C" JNIEXPORT jstring JNICALL JNI_METHOD(nPortForwardStatuses)(
    JNIEnv* env, jclass, jlong handle) {
  auto* s = From(handle);
  if (!s || s->stopping) return env->NewStringUTF(R"({"supported":false,"allowed":false,"lan_allowed":false,"rules":[]})");
  auto pf = s->PortForward();
  if (!pf) return env->NewStringUTF(R"({"supported":false,"allowed":false,"lan_allowed":false,"rules":[]})");
  return env->NewStringUTF(pf->StatusesJson().c_str());
}
extern "C" JNIEXPORT void JNICALL JNI_METHOD(nPortForwardStopAll)(
    JNIEnv*, jclass, jlong handle) {
  auto* s = From(handle);
  if (!s || s->stopping) return;
  if (auto pf = s->PortForward()) pf->StopAllRules();
}
extern "C" JNIEXPORT void JNICALL JNI_METHOD(nTouch)(
    JNIEnv* env, jclass, jlong handle, jint display, jfloatArray values, jboolean pen) {
  auto* session = From(handle);
  if (!session || !values) return;
  const int count = env->GetArrayLength(values);
  float points[4 * kMaxTouchContacts];
  const int stride = pen ? 8 : 4;
  if ((pen && count != stride) || count % stride || count > 4 * kMaxTouchContacts) return;
  env->GetFloatArrayRegion(values, 0, count, points);
  RemoteAction frame{};
  frame.type = touch_frame;
  frame.touch_display = display;
  for (int i = 0; i < count; i += stride) {
    TouchContact p{int(points[i]), TouchPhase(int(points[i+1])), points[i+2], points[i+3]};
    if (pen) p.pen = PenSample{points[i+4], int(points[i+5]), int(points[i+6]), int(points[i+7])};
    frame.contacts.push_back(p);
  }
  session->Send(kMouseStream, frame.to_json());
}
extern "C" JNIEXPORT void JNICALL JNI_METHOD(nPointer)(
    JNIEnv*, jclass, jlong handle, jfloat x, jfloat y, jint flag, jint wheel, jboolean compatibility_click) {
  auto* s = From(handle); if (!s || flag < 0 || flag > 8) return;
  RemoteAction action{}; action.type = mouse;
  action.m = {std::clamp(x, 0.f, 1.f), std::clamp(y, 0.f, 1.f), wheel, static_cast<MouseFlag>(flag),
              false, 0.f, 0.f, 0};
  action.mouse_click_compatibility = compatibility_click;
  s->game_pointer.x = action.m.x; s->game_pointer.y = action.m.y;
  s->NotePointerInput();
  s->TrackMouseButton(flag, Session::ButtonState::absolute_down);
  s->Send(kMouseStream, action.to_json());
}
extern "C" JNIEXPORT jstring JNICALL JNI_METHOD(gameLayout)(JNIEnv* env, jclass, jbyteArray request) {
  if (!request) return nullptr;
  const auto size = env->GetArrayLength(request);
  if (size < 0 || size > 1024 * 1024) return nullptr;
  std::string bytes(static_cast<size_t>(size), '\0');
  if (size > 0) env->GetByteArrayRegion(request, 0, size, reinterpret_cast<jbyte*>(bytes.data()));
  if (env->ExceptionCheck()) return nullptr;
  return env->NewStringUTF(mobile_controller::UpdateGameLayout(bytes).c_str());
}
extern "C" JNIEXPORT void JNICALL JNI_METHOD(nGameInput)(
    JNIEnv*, jclass, jlong handle, jint control, jfloat x, jfloat y, jint binding, jboolean relative) {
  if (auto* s = From(handle)) {
    s->game_pointer.relative = relative;
    s->GameEvent(control, x, y, binding);
  }
}
extern "C" JNIEXPORT jboolean JNICALL JNI_METHOD(nGamepadState)(
    JNIEnv*, jclass, jlong handle, jint slot, jboolean connected, jint sequence,
    jint buttons, jint left_x, jint left_y, jint right_x, jint right_y,
    jint left_trigger, jint right_trigger, jboolean reliable) {
  auto* s = From(handle);
  if (!s || !s->HasActiveController() ||
      !ValidGamepadSlot(static_cast<int64_t>(slot))) {
    return JNI_FALSE;
  }
  const uint8_t slot_index = static_cast<uint8_t>(slot);
  const bool is_connected = connected != JNI_FALSE;
  const uint32_t seq = static_cast<uint32_t>(sequence);
  GamepadState state = MakeNeutralGamepadState(slot_index, is_connected, seq);
  if (is_connected) {
    state.buttons = static_cast<uint32_t>(buttons) & GamepadButton::kKnownMask;
    state.left_x = static_cast<int16_t>(std::clamp<int>(
        left_x, (std::numeric_limits<int16_t>::min)(),
        (std::numeric_limits<int16_t>::max)()));
    state.left_y = static_cast<int16_t>(std::clamp<int>(
        left_y, (std::numeric_limits<int16_t>::min)(),
        (std::numeric_limits<int16_t>::max)()));
    state.right_x = static_cast<int16_t>(std::clamp<int>(
        right_x, (std::numeric_limits<int16_t>::min)(),
        (std::numeric_limits<int16_t>::max)()));
    state.right_y = static_cast<int16_t>(std::clamp<int>(
        right_y, (std::numeric_limits<int16_t>::min)(),
        (std::numeric_limits<int16_t>::max)()));
    state.left_trigger = static_cast<uint8_t>(std::clamp<int>(left_trigger, 0, 255));
    state.right_trigger = static_cast<uint8_t>(std::clamp<int>(right_trigger, 0, 255));
  }
  RemoteAction action{};
  action.type = ControlType::gamepad_state;
  action.gamepad = state;
  const std::string payload = action.to_json();
  if (payload.empty()) return JNI_FALSE;
  const bool send_reliable = reliable != JNI_FALSE || !is_connected ||
                             !s->active_gamepads[slot_index];
  const int sent = send_reliable
      ? s->SendReliable(kControlStream, payload.data(), payload.size())
      : s->SendUnreliable(kDataStream, payload.data(), payload.size());
  if (sent != 0) return JNI_FALSE;
  s->active_gamepads[slot_index] = is_connected;
  s->gamepad_sequences[slot_index] = seq;
  return JNI_TRUE;
}
extern "C" JNIEXPORT void JNICALL JNI_METHOD(nPointerRelative)(
    JNIEnv*, jclass, jlong handle, jint flag, jfloat dx, jfloat dy, jint wheel) {
  auto* s = From(handle); if (!s) return;
  const std::string message = android_controller::RelativeMouseMessage(flag, dx, dy, wheel);
  if (message.empty()) return;
  s->NotePointerInput();
  s->TrackMouseButton(flag, Session::ButtonState::relative_down);
  if (!s->GameHoldsMouseButton(flag)) s->Send(kMouseStream, message);
}
extern "C" JNIEXPORT jstring JNICALL JNI_METHOD(keyboardMapping)(JNIEnv* env, jclass, jstring request) {
  const auto result = mobile_controller::UpdateKeyboardMapping(String(env, request));
  return env->NewStringUTF(result.c_str());
}

static void SendKey(Session* s, int key, bool down) {
  RemoteAction action{}; action.type = keyboard;
  action.k = {static_cast<size_t>(key), 0, false, down ? key_down : key_up};
  if (down) s->pressed_keys.insert(key); else s->pressed_keys.erase(key);
  s->Send(kKeyboardStream, action.to_json());
}
extern "C" JNIEXPORT void JNICALL JNI_METHOD(nKey)(JNIEnv*, jclass, jlong handle, jint key, jboolean down) {
  auto* s = From(handle); if (!s) return;
  for (const auto& held : s->physical_keyboard.Held())
    if (KeyChord::Family(held.key_value) == KeyChord::Family(key)) return;
  SendKey(s, key, down);
}

extern "C" JNIEXPORT void JNICALL JNI_METHOD(nPhysicalKey)(
    JNIEnv* env, jclass, jlong handle, jint key, jboolean down, jstring profile, jboolean swap) {
  auto* s = From(handle); if (!s || key <= 0 || key > 255) return;
  for (const auto& edge : s->physical_keyboard.Apply(key, down, String(env, profile), swap))
    SendKey(s, edge.key.key_value, edge.down);
}

extern "C" JNIEXPORT void JNICALL JNI_METHOD(nText)(JNIEnv* env, jclass, jlong handle, jbyteArray bytes) {
  auto* s = From(handle); if (!s || !bytes) return;
  const auto size = env->GetArrayLength(bytes);
  if (size <= 0 || static_cast<size_t>(size) > kMaxTextInputBytes) return;
  RemoteAction action{}; action.type = text_input;
  action.text.resize(size);
  env->GetByteArrayRegion(bytes, 0, size, reinterpret_cast<jbyte*>(action.text.data()));
  if (env->ExceptionCheck() || action.text.find('\0') != std::string::npos) return;
  // Java supplies standard UTF-8, including supplementary Unicode characters.
  s->Send(kKeyboardStream, action.to_json());
}
extern "C" JNIEXPORT void JNICALL JNI_METHOD(nControl)(
    JNIEnv*, jclass, jlong handle, jint type, jint value) {
  auto* s = From(handle); if (!s) return;
  RemoteAction action{};
  if (type == display_id && value >= 0 && value < 8) {
    { std::lock_guard<std::mutex> lock(s->render_mutex); s->display = value; ++s->video_generation; s->renderer.Clear(); s->DetachDecoderSurface(); s->width = s->height = 0; s->software_format = 0; s->active_dataspace = -1; }
    action.type = display_id; action.d = value;
  } else if (type == audio_capture) {
    action.type = audio_capture; action.a = value != 0;
  } else return;
  s->Send(kControlStream, action.to_json());
}
extern "C" JNIEXPORT void JNICALL JNI_METHOD(nMicrophone)(
    JNIEnv*, jclass, jlong handle, jlong request, jboolean windows) {
  auto* s = From(handle);
  if (!s) return;
  if (!request) { s->microphone.Stop(); return; }
  MiniRtcPeerPtr* ctrl = nullptr;
  {
    std::lock_guard<std::mutex> lock(s->peer_send_mutex);
    if (!s->stopping.load(std::memory_order_acquire)) ctrl = s->controller;
  }
  auto id = s->remote.find(':') == std::string::npos ? s->remote : s->direct.RemotePeerId();
  s->microphone.Start(ctrl, std::move(id), request, windows,
      [s](uint32_t id, bool sharing, const char* error) {
        s->Event(12, {{"request", id}, {"sharing", sharing}, {"error", error}});
      });
}
extern "C" JNIEXPORT jint JNICALL JNI_METHOD(nTickMicrophone)(JNIEnv*, jclass, jlong handle) {
  auto* s = From(handle);
  if (!s) return 0;
  s->microphone.Tick();
  return s->microphone.pending() ? s->microphone.pollDelayMs() : 0;
}
extern "C" JNIEXPORT jboolean JNICALL JNI_METHOD(nVideoSettings)(
    JNIEnv*, jclass, jlong handle, jint quality, jint rate, jint preference, jlong request_id) {
  auto* s = From(handle);
  if (!s || !s->HasActiveController() || request_id < 0 || request_id > UINT32_MAX) return false;
  const bool host_extended_quality =
      s->host_supports_extended_video_quality.load(std::memory_order_acquire);
  const auto data = android_controller::VideoSettingsMessage(
      quality, rate, preference, static_cast<uint32_t>(request_id), host_extended_quality);
  if (data.empty()) return false;
  return s->SendReliable(kControlStream, data.data(), data.size()) == 0;
}
extern "C" JNIEXPORT jboolean JNICALL JNI_METHOD(nDisconnectLock)(JNIEnv*, jclass, jlong handle, jlong request_id) {
  auto* s = From(handle);
  if (!s || !s->HasActiveController() || request_id <= 0 || request_id > UINT32_MAX) return false;
  const auto data = mobile_controller::DisconnectLockMessage(static_cast<uint32_t>(request_id));
  return s->SendReliable(kControlStream, data.data(), data.size()) == 0;
}
extern "C" JNIEXPORT jboolean JNICALL JNI_METHOD(nDisplayResolution)(
    JNIEnv* env, jclass, jlong handle, jint display_id, jstring display_key,
    jint width, jint height, jlong request_id) {
  auto* s = From(handle);
  if (!s || !s->HasActiveController() || request_id <= 0 || request_id > UINT32_MAX) return false;
  const auto data = mobile_controller::DisplayResolutionMessage(
      display_id, String(env, display_key), width, height, static_cast<uint32_t>(request_id));
  return !data.empty() && s->SendReliable(kControlStream, data.data(), data.size()) == 0;
}
extern "C" JNIEXPORT jboolean JNICALL JNI_METHOD(nSecureAttention)(JNIEnv*, jclass, jlong handle) {
  auto* s = From(handle);
  if (!s || !s->HasActiveController()) return false;
  const auto data = android_controller::SecureAttentionMessage();
  return s->SendReliable(kControlStream, data.data(), data.size()) == 0;
}
extern "C" JNIEXPORT jboolean JNICALL JNI_METHOD(nLockWorkstation)(JNIEnv*, jclass, jlong handle) {
  auto* s = From(handle);
  if (!s || !s->HasActiveController()) return JNI_FALSE;
  const auto data = mobile_controller::LockWorkstationMessage();
  return !data.empty() && s->SendReliable(kControlStream, data.data(), data.size()) == 0
      ? JNI_TRUE : JNI_FALSE;
}
extern "C" JNIEXPORT jboolean JNICALL JNI_METHOD(nDisplayDpiQuery)(
    JNIEnv* env, jclass, jlong handle, jint display_id, jstring display_key, jlong request_id) {
  auto* s = From(handle);
  if (!s || !s->HasActiveController() || request_id < 0 || request_id > UINT32_MAX) {
    return JNI_FALSE;
  }
  const auto data = mobile_controller::DisplayDpiQueryMessage(
      static_cast<int>(display_id), String(env, display_key), static_cast<uint32_t>(request_id));
  return !data.empty() && s->SendReliable(kControlStream, data.data(), data.size()) == 0
      ? JNI_TRUE : JNI_FALSE;
}
extern "C" JNIEXPORT jboolean JNICALL JNI_METHOD(nDisplayDpiSet)(
    JNIEnv* env, jclass, jlong handle, jint display_id, jstring display_key, jint dpi_percent,
    jlong request_id) {
  auto* s = From(handle);
  if (!s || !s->HasActiveController() || request_id < 0 || request_id > UINT32_MAX) {
    return JNI_FALSE;
  }
  const auto data = mobile_controller::DisplayDpiSetMessage(
      static_cast<int>(display_id), String(env, display_key), static_cast<int>(dpi_percent),
      static_cast<uint32_t>(request_id));
  return !data.empty() && s->SendReliable(kControlStream, data.data(), data.size()) == 0
      ? JNI_TRUE : JNI_FALSE;
}
extern "C" JNIEXPORT jboolean JNICALL JNI_METHOD(nRemoteUpdate)(
    JNIEnv*, jclass, jlong handle, jint action, jlong request_id) {
  auto* s = From(handle);
  if (!s || !s->HasActiveController() || request_id < 0 || request_id > UINT32_MAX ||
      (action != static_cast<jint>(RemoteUpdateAction::check_only) &&
       action != static_cast<jint>(RemoteUpdateAction::start_upgrade))) {
    return JNI_FALSE;
  }
  const auto data = mobile_controller::RemoteUpdateCommandMessage(
      static_cast<RemoteUpdateAction>(action), static_cast<uint32_t>(request_id));
  return !data.empty() && s->SendReliable(kControlStream, data.data(), data.size()) == 0
      ? JNI_TRUE : JNI_FALSE;
}
extern "C" JNIEXPORT jboolean JNICALL JNI_METHOD(nAutoMatchResolution)(
    JNIEnv*, jclass, jlong handle, jboolean enabled, jint width, jint height,
    jboolean allow_virtual_display, jlong request_id) {
  auto* s = From(handle);
  if (!s || !s->HasActiveController() || request_id < 0 || request_id > UINT32_MAX) {
    return JNI_FALSE;
  }
  const auto data = mobile_controller::AutoMatchResolutionMessage(
      enabled != JNI_FALSE, static_cast<int>(width), static_cast<int>(height),
      allow_virtual_display != JNI_FALSE, static_cast<uint32_t>(request_id));
  return !data.empty() && s->SendReliable(kControlStream, data.data(), data.size()) == 0
      ? JNI_TRUE : JNI_FALSE;
}
extern "C" JNIEXPORT jboolean JNICALL JNI_METHOD(nPrivacy)(
    JNIEnv*, jclass, jlong handle, jint flag, jboolean block_input) {
  auto* s = From(handle);
  if (!s || !s->HasActiveController()) return false;
  const auto data = android_controller::PrivacyMessage(flag, block_input);
  return !data.empty() && s->SendReliable(kControlStream, data.data(), data.size()) == 0;
}
extern "C" JNIEXPORT jboolean JNICALL JNI_METHOD(nQueryPrivacyScreen)(
    JNIEnv*, jclass, jlong handle) {
  auto* s = From(handle);
  if (!s || !s->HasActiveController()) return JNI_FALSE;
  const auto data = android_controller::PrivacyMessage(
      static_cast<int>(PrivacyCommandFlag::query), false);
  return !data.empty() && s->SendReliable(kControlStream, data.data(), data.size()) == 0
      ? JNI_TRUE : JNI_FALSE;
}
extern "C" JNIEXPORT jboolean JNICALL JNI_METHOD(nHostAudioMute)(
    JNIEnv*, jclass, jlong handle, jboolean mute_local_output, jlong request_id) {
  auto* s = From(handle);
  if (!s || !s->HasActiveController() || request_id < 0 || request_id > UINT32_MAX) return false;
  const auto data = android_controller::HostAudioCommandMessage(
      mute_local_output != JNI_FALSE, static_cast<uint32_t>(request_id));
  return !data.empty() && s->SendReliable(kControlStream, data.data(), data.size()) == 0;
}
extern "C" JNIEXPORT void JNICALL JNI_METHOD(nFileDirectory)(JNIEnv* env, jclass, jlong handle, jstring directory) {
  auto* s = From(handle); if (s) s->files.SetDirectory(String(env, directory));
}
extern "C" JNIEXPORT jboolean JNICALL JNI_METHOD(nSendFile)(JNIEnv* env, jclass, jlong handle, jstring path, jbyteArray name) {
  auto* s = From(handle);
  if (!s || !s->HasActiveController() || !name) return false;
  const auto size = env->GetArrayLength(name);
  if (!size || size > UINT16_MAX) return false;
  std::string label(size, '\0');
  env->GetByteArrayRegion(name, 0, size, reinterpret_cast<jbyte*>(label.data()));
  return !env->ExceptionCheck() && s->files.Start(String(env, path), label);
}
extern "C" JNIEXPORT void JNICALL JNI_METHOD(nFileBrowser)(
    JNIEnv* env, jclass, jlong handle, jbyteArray bytes, jboolean incoming, jboolean supported) {
  auto* s = From(handle);
  if (!s || s->stopping) return;
  s->browser.SetSupported(supported);
  if (!bytes) { s->browser.Pause(); return; }
  const auto size = env->GetArrayLength(bytes);
  if (size < 0 || size > 1024 * 1024) return;
  std::string data(static_cast<size_t>(size), '\0');
  if (size > 0) env->GetByteArrayRegion(bytes, 0, size, reinterpret_cast<jbyte*>(data.data()));
  if (env->ExceptionCheck()) return;
  if (incoming) s->browser.Handle(data);
  else s->browser.Command(data);
}
extern "C" JNIEXPORT jboolean JNICALL JNI_METHOD(nPumpFiles)(JNIEnv*, jclass, jlong handle) {
  auto* s = From(handle);
  if (!s || s->stopping) return false;
  s->Send(kKeyboardStream, s->physical_keyboard.Heartbeat(s->game));
  s->browser.Tick();
  s->files.Pump();
  return s->files.Sending();
}
extern "C" JNIEXPORT jboolean JNICALL JNI_METHOD(nAnnouncementRequest)(
    JNIEnv* env, jclass, jlong handle, jbyteArray data) {
  auto* s = From(handle);
  if (!s || !s->identity || s->stopping || !data) return false;
  const auto size = env->GetArrayLength(data);
  if (size <= 0 || size > 4096) return false;
  std::string bytes(size, '\0');
  env->GetByteArrayRegion(data, 0, size, reinterpret_cast<jbyte*>(bytes.data()));
  if (env->ExceptionCheck()) return false;
  auto message = json::parse(bytes, nullptr, false);
  if (!message.is_object() || !message.contains("type") ||
      !message["type"].is_string() || message["type"] != "announcements_list") return false;
  return MiniRtcSendSignalMessage(s->identity, bytes.data(), bytes.size()) == 0;
}
extern "C" JNIEXPORT jboolean JNICALL JNI_METHOD(nPresenceRequest)(
    JNIEnv* env, jclass, jlong handle, jbyteArray data) {
  auto* s = From(handle);
  if (!s || !s->identity || s->stopping || !data) return false;
  const auto size = env->GetArrayLength(data);
  if (size <= 0 || size > 4096) return false;
  std::string bytes(size, '\0');
  env->GetByteArrayRegion(data, 0, size, reinterpret_cast<jbyte*>(bytes.data()));
  if (env->ExceptionCheck()) return false;
  auto message = json::parse(bytes, nullptr, false);
  if (!message.is_object() || !message.contains("type") || !message["type"].is_string() ||
      message["type"] != "recent_connections_presence" ||
      !message.contains("user_id") || !message["user_id"].is_string() ||
      !message.contains("devices") || !message["devices"].is_array() ||
      !message.contains("subscribe") || message["subscribe"] != true) return false;
  return MiniRtcSendSignalMessage(s->identity, bytes.data(), bytes.size()) == 0;
}
extern "C" JNIEXPORT jboolean JNICALL JNI_METHOD(nClipboard)(
    JNIEnv* env, jclass, jlong handle, jbyteArray data) {
  auto* s = From(handle);
  if (!s || !s->HasActiveController() || !data) return JNI_FALSE;
  const auto size = env->GetArrayLength(data);
  if (size <= 0 || static_cast<size_t>(size) > kMaxChunkedClipboardBytes) return JNI_FALSE;
  std::string bytes(static_cast<size_t>(size), '\0');
  env->GetByteArrayRegion(data, 0, size, reinterpret_cast<jbyte*>(bytes.data()));
  if (env->ExceptionCheck() || !web_clipboard::ValidText(bytes, kMaxChunkedClipboardBytes)) {
    return JNI_FALSE;
  }
  const auto id = s->remote.find(':') == std::string::npos ? s->remote : s->direct.RemotePeerId();
  if (id.empty()) return JNI_FALSE;
  if (bytes.size() <= kMaxClipboardBytes) {
    return s->SendReliableToPeer(kClipboardStream, bytes.data(), bytes.size(), id) == 0
               ? JNI_TRUE
               : JNI_FALSE;
  }
  if (!s->remote_supports_chunked_clipboard.load(std::memory_order_acquire)) return JNI_FALSE;
  const bool sent = web_clipboard::SendText(
      bytes, 0, web_clipboard::kChunkBytes,
      [&](const std::string& frame) {
        return s->SendReliableToPeer(kClipboardStream, frame.data(), frame.size(), id) == 0;
      },
      kMaxChunkedClipboardBytes);
  return sent ? JNI_TRUE : JNI_FALSE;
}
extern "C" JNIEXPORT void JNICALL JNI_METHOD(nSurface)(JNIEnv* env, jclass, jlong handle, jobject surface) {
  if (auto* s = From(handle)) s->Surface(env, surface);
}

extern "C" JNIEXPORT jboolean JNICALL JNI_METHOD(nRefreshWaitingVideo)(JNIEnv*, jclass, jlong handle) {
  auto* s = From(handle);
  if (!s || !s->HasActiveController()) return false;
  {
    std::lock_guard lock(s->render_mutex);
    // Width is published only after a frame reaches this surface. It is reset
    // on both surface replacement and monitor selection.
    if (!s->window || s->width != 0) return false;
  }
  const auto id = s->remote.find(':') == std::string::npos ? s->remote : s->direct.RemotePeerId();
  const auto stream = MakeDisplayStreamId(s->display.load());
  MiniRtcPeerPtr* ctrl = nullptr;
  {
    std::lock_guard<std::mutex> lock(s->peer_send_mutex);
    if (!s->stopping.load(std::memory_order_acquire)) ctrl = s->controller;
  }
  if (!ctrl) return false;
  MiniRtcRequestRemoteVideoKeyFrame(ctrl, id.data(), id.size(), stream.c_str());
  return true;
}
extern "C" JNIEXPORT void JNICALL JNI_METHOD(nVerifySignaling)(JNIEnv*, jclass, jlong handle, jboolean after_background) {
  auto* session = From(handle);
  if (!session || session->stopping.load(std::memory_order_acquire)) return;
  const auto verify = after_background ? MiniRtcResumeSignal : MiniRtcVerifySignal;
  if (session->identity) verify(session->identity);
  MiniRtcPeerPtr* ctrl = nullptr;
  {
    std::lock_guard<std::mutex> lock(session->peer_send_mutex);
    if (!session->stopping.load(std::memory_order_acquire)) ctrl = session->controller;
  }
  if (ctrl && session->remote.find(':') == std::string::npos)
    verify(ctrl);
}
extern "C" JNIEXPORT void JNICALL JNI_METHOD(nNetworkChanged)(
    JNIEnv*, jclass, jlong handle, jboolean has_active_network) {
  auto* session = From(handle);
  if (!session || session->stopping.load(std::memory_order_acquire)) return;
  if (session->identity) MiniRtcResumeSignal(session->identity);
  MiniRtcPeerPtr* ctrl = nullptr;
  {
    std::lock_guard<std::mutex> lock(session->peer_send_mutex);
    if (!session->stopping.load(std::memory_order_acquire)) ctrl = session->controller;
  }
  if (ctrl && session->remote.find(':') == std::string::npos) {
    MiniRtcResumeSignal(ctrl);
    MiniRtcNotifyNetworkChanged(ctrl, has_active_network != JNI_FALSE ? 1 : 0);
  }
}

extern "C" JNIEXPORT jboolean JNICALL JNI_METHOD(nAudioStart)(JNIEnv*, jclass, jlong handle) {
  auto* s = From(handle);
  if (!s || s->stopping.load(std::memory_order_acquire)) return JNI_FALSE;
  return s->audio_output.Start() ? JNI_TRUE : JNI_FALSE;
}
extern "C" JNIEXPORT void JNICALL JNI_METHOD(nAudioStop)(JNIEnv*, jclass, jlong handle) {
  if (auto* s = From(handle)) s->audio_output.Stop();
}
extern "C" JNIEXPORT void JNICALL JNI_METHOD(nAudioSetEnabled)(
    JNIEnv*, jclass, jlong handle, jboolean enabled) {
  if (auto* s = From(handle)) s->audio_output.SetEnabled(enabled != JNI_FALSE);
}
extern "C" JNIEXPORT void JNICALL JNI_METHOD(nAudioSetVolume)(
    JNIEnv*, jclass, jlong handle, jfloat volume) {
  if (auto* s = From(handle)) s->audio_output.SetVolume(volume);
}
extern "C" JNIEXPORT void JNICALL JNI_METHOD(nAudioSetFocusState)(
    JNIEnv*, jclass, jlong handle, jboolean paused, jfloat duck_gain) {
  if (auto* s = From(handle)) {
    s->audio_output.SetFocusState(paused != JNI_FALSE, duck_gain);
  }
}

extern "C" JNIEXPORT void JNICALL JNI_METHOD(nDestroy)(JNIEnv*, jclass, jlong handle) { delete From(handle); }
