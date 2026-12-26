/*
 * @Author: DI JUNKUN
 * @Date: 2026-09-01
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _REMOTE_ACTION_H_
#define _REMOTE_ACTION_H_

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include <remote_cursor_shape.h>
#include <video_frame_rates.h>
#include <display_resolution.h>
#include <extended_display_protocol.h>
#include <gamepad_wire.h>

namespace crossdesk {

enum ControlType {
  invalid = -1,
  mouse = 0,
  keyboard = 1,
  audio_capture = 2,
  host_infomation = 3,
  display_id = 4,
  service_status = 5,
  service_command = 6,
  keyboard_state = 7,
  cursor_state = 8,
  privacy_command = 9,
  privacy_status = 10,
  video_settings = 11,
  video_settings_status = 12,
  text_input = 13,
  video_codec_status = 14,
  display_resolution = 15,
  display_resolution_status = 16,
  touch_frame = 17,
  microphone_request = 18,
  microphone_status = 19,
  cursor_image = 20,
  display_windows = 21,
  disconnect_lock_request = 22,
  disconnect_lock_result = 23,
  host_audio_command = 24,
  host_audio_status = 25,
  auto_match_resolution_command = 26,
  auto_match_resolution_status = 27,
  display_dpi_command = 28,
  display_dpi_status = 29,
  remote_update_command = 30,
  remote_update_status = 31,
  gamepad_state = 32,
  gamepad_rumble = 33,
  gamepad_host_status = 34,
  extended_display_command = 35,
  extended_display_status = 36,
  screen_lock_status = 37,
};

enum class MicrophoneState { off, ready, busy, unavailable };
struct MicrophoneControl {
  uint32_t request_id;
  MicrophoneState state;
};

enum MouseFlag {
  move = 0,
  left_down,
  left_up,
  right_down,
  right_up,
  middle_down,
  middle_up,
  wheel_vertical,
  wheel_horizontal,
  // Append only. Older peers use 7 and 8 for scrolling.
  back_down = 9,
  back_up,
  forward_down,
  forward_up,
};

// Button slots are shared by ownership, native state and disconnect cleanup.
inline constexpr std::array kMouseButtonUps{left_up, right_up, middle_up, back_up, forward_up};
inline constexpr std::size_t kMouseButtonCount = kMouseButtonUps.size();
inline constexpr unsigned kAllMouseButtons = (1u << kMouseButtonCount) - 1;

constexpr bool IsSideButton(MouseFlag flag) {
  return flag >= back_down && flag <= forward_up;
}

// Ownership and release masks use contiguous bits, skipping both wheel flags.
constexpr int MouseButtonIndex(MouseFlag flag) {
  if (flag >= left_down && flag <= middle_up) return (flag - left_down) / 2;
  if (IsSideButton(flag)) return 3 + (flag - back_down) / 2;
  return -1;
}

constexpr bool IsMouseButtonUp(MouseFlag flag) {
  return MouseButtonIndex(flag) >= 0 && (flag & 1) == 0;
}

enum KeyFlag { key_down = 0, key_up };
enum ServiceCommandFlag { send_sas = 0, lock_workstation };

// Largest relative displacement accepted from one packet, in host pixels.
inline constexpr float kMaxRelativeMouseDelta = 10000.0f;

// Legacy wheel steps are signed. Allow the CLI's 10 x 120 maximum while
// bounding the number of button pairs X11 emits for a single action.
inline constexpr int kMaxWheelSteps = 1200;

constexpr bool ValidWheelSteps(int steps) {
  return steps >= -kMaxWheelSteps && steps <= kMaxWheelSteps;
}

// stationary is used only in reconstructed host frames.
enum class TouchPhase { down, move, up, cancel, stationary };
inline constexpr int kMaxTouchContacts = 10;
enum PenFlags { pen_barrel = 1, pen_eraser = 2 };
struct PenSample {
  float pressure;  // Normalized to [0, 1].
  int tilt_x, tilt_y;  // Degrees from perpendicular, in display coordinates.
  int flags;
};
struct TouchContact {
  int id;
  TouchPhase phase;
  float x, y;  // Normalized within the selected display.
  std::optional<PenSample> pen{};
};

struct Mouse {
  float x;
  float y;
  int s;
  MouseFlag flag;
  // Position-free packet: the host must not warp the pointer to (x, y).
  bool relative;
  // Displacement in host display pixels, read when relative && flag == move.
  float dx;
  float dy;
  // Signed 1/120-notch units for precise scrolling. Zero uses legacy steps (s).
  int wheel_delta;
};

struct Key {
  std::size_t key_value;
  uint32_t scan_code;
  bool extended;
  KeyFlag flag;
};

inline constexpr std::size_t kMaxKeyboardStateKeys = 32;

struct KeyboardStateKey {
  std::size_t key_value;
  uint32_t scan_code;
  bool extended;
};

struct KeyboardState {
  uint32_t seq;
  std::size_t pressed_count;
  KeyboardStateKey pressed_keys[kMaxKeyboardStateKeys];
};

// A controller can report a subset of the locks. Unknown is distinct from off.
struct KeyboardLocks {
  std::optional<bool> caps;
  std::optional<bool> num;
  std::optional<bool> scroll;

  bool Empty() const { return !caps && !num && !scroll; }
};

// Optional presentation metadata. Zero preserves pre-metadata peers' behavior.
enum class CursorRenderMode : uint8_t {
  legacy = 0,
  separate,
  embedded,
  hidden,
  unknown,
};

enum class CursorHiddenReason : uint8_t {
  unspecified = 0,
  system_hidden,
  system_suppressed,
  no_pointing_device,
  sampling_failed,
  secure_desktop_pending,
};

struct CursorState {
  uint32_t seq;
  bool visible;
  RemoteCursorShape shape;
  bool position_valid;
  float x;
  float y;
  // Normalized displacement from the input hotspot to the visible cursor
  // anchor. This is presentation metadata and must not affect input mapping.
  float visual_offset_x;
  float visual_offset_y;
  int display_id;
  // Whether receivers should apply the position fields in this message.
  // Shape-only updates set this to false so cursor appearance can remain
  // responsive while position feedback to the input source is suppressed.
  bool position_update;
  // Keep visible/shape for old receivers; new receivers can distinguish an
  // embedded pointer from a hidden pointer and an unavailable sample.
  CursorRenderMode render_mode;
  CursorHiddenReason hidden_reason;
  uint64_t image_id;  // Zero selects the semantic cursor.
};

inline constexpr uint32_t kMaxCursorImageEdge = 256;
inline constexpr std::size_t kMaxCursorImageBase64 = 64 * 1024;

struct CursorImage {
  uint64_t image_id = 0;
  uint32_t width = 0;
  uint32_t height = 0;
  int32_t hotspot_x = 0;
  int32_t hotspot_y = 0;
  float scale_factor = 1.0f;
  std::string data;  // Base64-encoded PNG.
  std::string and_xor_mask{};  // Optional Base64-encoded monochrome cursor planes.
};

enum class HostPlatform { Unknown, Windows, MacOS, Linux, IOS, Android, HarmonyOS };

const char* HostPlatformName(HostPlatform platform);
HostPlatform ParseHostPlatform(const std::string& platform);

struct HostInfo {
  char host_name[64];
  std::size_t host_name_size;
  // Optional; an empty string means the peer version is unknown.
  char app_version[64];
  // Optional on the wire; missing or unrecognized values are unknown.
  HostPlatform platform;
  char** display_list;
  std::size_t display_num;
  int* left;
  int* top;
  int* right;
  int* bottom;
  // Optional capability; absent in legacy desktop and web host information.
  bool supports_privacy_screen;
  bool supports_video_settings;
  bool supports_microphone;
  bool supports_high_frame_rate;
  bool supports_video_codec_status;
  bool supports_text_input;
  bool supports_relative_mouse;
  bool supports_precise_wheel;
  bool supports_side_buttons;
  bool supports_display_windows;
  bool supports_display_input;
  bool supports_separate_display_cursor;
  bool display_windows_reported;  // The host explicitly advertised support or lack of it.
  bool supports_native_touch;
  bool supports_native_pen;
  bool uses_wayland_pointer;  // True only when the active mouse controller uses the Wayland portal.
  bool supports_deskhub_preview;
  bool supports_deskhub_resolution;
  bool supports_deskhub_fps15;
  bool supports_deskhub_bandwidth;
  // Optional; legacy peers keep the original single-file transfer UI.
  bool supports_file_browser;
  bool supports_file_drag_out;
  bool supports_chunked_clipboard_text;
  bool supports_clipboard_write_ack;
  bool supports_file_clipboard;
  bool supports_clipboard_folders;
  bool supports_clipboard_images;
  int file_clipboard_version;
  // A controller advertises this after its cursor receiver is ready.
  bool supports_cursor_image;
  bool wayland_share_ended;  // The host needs a new portal session to resume capture.
  // Optional; controller connected solely for file transfer without screen/audio/input.
  bool file_transfer_only;
  // Optional; controller connected solely for TCP port forwarding without screen/audio/input.
  bool tunnel_only;
  // Optional host capabilities for TCP port forwarding.
  bool supports_port_forward;
  bool port_forward_allowed;
  bool port_forward_lan_allowed;
  int port_forward_version;
  // Optional host/controller capabilities for RemoteApp (single- and multi-window remote control).
  bool supports_remote_app;
  bool remote_app_only;
  int remote_app_version;
  bool supports_multi_remote_app;
  int remote_app_max_slots;
  bool supports_remote_app_resize;
  // Optional host capability and state for remote control of local host speaker output.
  bool supports_remote_host_audio_mute;
  bool host_local_audio_muted;
  // Optional HEVC 4:4:4 hardware capabilities and auto-match resolution support.
  bool supports_hevc_444_encode;
  bool supports_hevc_444_decode;
  bool supports_auto_match_resolution;
  // Optional HDR 10-bit hardware capabilities and active display HDR state.
  bool supports_hdr10_encode;
  bool supports_hdr10_decode;
  bool host_display_hdr_active;
  // Optional remote DPI scaling and Zero-Trust remote update capabilities.
  bool supports_remote_dpi;
  bool remote_update_supported;
  bool remote_update_silent_capable;
  bool remote_update_requires_local_auth;
  char remote_update_current_version[64];
  // Optional virtual gamepad passthrough capabilities advertised by host.
  bool supports_gamepad;
  int gamepad_max_slots;
  char gamepad_driver_status[32];
  // Optional headless remote-update and extended-display capabilities.
  bool remote_update_only;
  bool supports_headless_remote_update;
  bool supports_extended_display;
  bool extended_display_driver_ready;
  uint8_t extended_display_max_count;
  bool extended_display_only;
  // Optional capability indicating the host accepts extended 5-tier video
  // quality presets (0..4). Absent on legacy hosts that only accept 0..2.
  bool supports_extended_video_quality;
  // Optional; controller connected solely for remote CLI shell without screen/audio/input.
  bool shell_only;
  // Optional host capabilities for native remote CLI shell (PTY / ConPTY).
  bool supports_remote_shell;
  bool remote_shell_allowed;
  char remote_shell_default[32];
};

struct ServiceStatus {
  bool available;
  char interactive_stage[32];
};

struct ScreenLockStatusAction {
  bool locked = false;
  bool unlockable = false;
  bool password_supported = false;
  bool pin_supported = false;
  uint8_t default_mode = 0;  // 0 = password, 1 = pin
  uint32_t cooldown_remaining_ms = 0;
  uint32_t revision = 0;
  char platform[16]{};
  char reason[32]{};
};

struct ServiceCommand {
  ServiceCommandFlag flag;
};

enum class PrivacyState { unsupported, off, starting, on, stopping, failed };
enum class PrivacyCommandFlag { query, enable, disable, lock };
struct PrivacyCommand {
  PrivacyCommandFlag flag;
  bool block_local_input;
};
struct PrivacyStatus {
  PrivacyState state;
  bool supported;
  bool input_block_supported;
  bool overlay_active;
  bool input_blocked;
  bool remote_paused;
  uint32_t revision;
  char reason[256];
  // Monotonic event counter retained across status heartbeats and recovery.
  uint32_t local_unlock_revision;
  bool physical_displays_off;
  bool lock_screen_supported;
};

inline constexpr const char* kHdrReasonHostDisplaySdr = "host_display_sdr";
inline constexpr const char* kHdrReasonCodecUnsupported = "codec_unsupported";
inline constexpr const char* kHdrReasonChroma444Conflict = "chroma_444_conflict";
inline constexpr const char* kHdrReasonEncoderInitFailed = "encoder_init_failed";
inline constexpr const char* kHdrReasonHardwareAccelOff = "hardware_accel_off";

struct VideoSettings {
  int quality;     // 0: low (4M), 1: medium (10M), 2: high (20M), 3: ultra (35M), 4: original (50M)
  int frame_rate;  // One of kVideoFrameRates.
  int preference;  // 0: frame rate, 1: quality, 2: balanced
  uint32_t request_id;
  bool accepted;        // Only meaningful in video_settings_status.
  bool chroma_444;      // Optional true color (4:4:4) request or active state.
  bool hdr_10bit;       // Optional HDR 10-bit request or active state.
  char hdr_reason[64];  // Optional HDR fallback/rejection reason in status.
};

struct VideoCodecStatus {
  char encoder[128];
  char hevc_timeout_stream[128];
  char capture_method[64];
};

struct HostAudioCommand {
  bool mute_local_output;
  uint32_t request_id;
};

struct HostAudioStatus {
  bool supported;
  bool muted;
  uint32_t revision;
  bool failed;
  char reason[128];
};

struct AutoMatchResolutionCommand {
  bool enabled;
  int target_width;
  int target_height;
  bool allow_virtual_display;
  uint32_t request_id;
};

enum class AutoMatchResolutionMode : uint8_t {
  off = 0,
  physical = 1,
  virtual_display = 2,
  unchanged = 3,
};

struct AutoMatchResolutionStatus {
  bool supported;
  bool active;
  AutoMatchResolutionMode mode;
  int applied_width;
  int applied_height;
  uint32_t request_id;
  bool failed;
  char reason[128];
};

inline constexpr int kMinWireDisplayDpiPercent = 100;
inline constexpr int kMaxWireDisplayDpiPercent = 300;
inline constexpr int kMaxWireObservedDpiPercent = 500;
inline constexpr std::size_t kMaxWireDisplayDpiScales = 16;
inline constexpr int kMaxWireEstimatedRestartSeconds = 600;

enum class DisplayDpiCommandAction : uint8_t {
  query = 0,
  set = 1,
};

struct DisplayDpiCommand {
  DisplayDpiCommandAction action = DisplayDpiCommandAction::query;
  int display_id = 0;
  std::string display_key;
  int dpi_percent = 0;
  uint32_t request_id = 0;
};

struct DisplayDpiStatus {
  int display_id = 0;
  std::string display_key;
  bool supported = false;
  int current_dpi_percent = 0;
  int recommended_dpi_percent = 0;
  std::vector<int> supported_dpi_scales;
  uint32_t request_id = 0;
  bool accepted = false;
  bool failed = false;
  std::string reason;
};

// Zero-Trust remote update command: intentionally contains no URL, path or
// installer arguments; the host always fetches and verifies official signed
// metadata itself.
enum class RemoteUpdateAction : uint8_t {
  check_only = 0,
  start_upgrade = 1,
};

const char* RemoteUpdateActionName(RemoteUpdateAction action);

struct RemoteUpdateCommand {
  RemoteUpdateAction action = RemoteUpdateAction::check_only;
  uint32_t request_id = 0;
};

enum class RemoteUpdateStage : uint8_t {
  idle = 0,
  checking = 1,
  up_to_date = 2,
  available = 3,
  downloading = 4,
  verifying = 5,
  ready_for_auth = 6,
  installing = 7,
  restarting = 8,
  failed = 9,
};

const char* RemoteUpdateStageName(RemoteUpdateStage stage);

struct RemoteUpdateStatus {
  RemoteUpdateStage stage = RemoteUpdateStage::idle;
  uint32_t request_id = 0;
  std::string latest_version;
  int download_percent = 0;
  int estimated_restart_seconds = 0;
  bool silent_capable = false;
  bool requires_local_auth = false;
  std::string reason;
};

inline constexpr int kMinVideoQuality = 0;
inline constexpr int kLegacyMaxVideoQuality = 2;
inline constexpr int kMaxVideoQuality = 4;

// Clamps a controller-selected video quality preset to the range accepted by
// the connected host so legacy hosts (0..2 only) never reject 3/4 packets.
inline constexpr uint8_t ClampVideoQualityForHost(
    uint8_t quality, bool host_supports_extended_quality) noexcept {
  const uint8_t max_quality = static_cast<uint8_t>(
      host_supports_extended_quality ? kMaxVideoQuality
                                     : kLegacyMaxVideoQuality);
  return quality > max_quality ? max_quality : quality;
}

inline bool ValidVideoSettings(const VideoSettings& settings) {
  return settings.quality >= kMinVideoQuality &&
         settings.quality <= kMaxVideoQuality &&
         IsVideoFrameRate(settings.frame_rate) &&
         settings.preference >= 0 && settings.preference <= 2;
}

inline constexpr std::size_t kMaxTextInputBytes = 16 * 1024;

struct RemoteAction {
  ControlType type = ControlType::invalid;
  union {
    Mouse m;
    Key k;
    KeyboardState ks;
    CursorState cs;
    HostInfo i;
    bool a;
    MicrophoneControl microphone;
    int d;
    ServiceStatus ss;
    ServiceCommand c;
    PrivacyCommand pc;
    PrivacyStatus ps;
    VideoSettings vs;
    VideoCodecStatus vcs;
    HostAudioCommand hac;
    HostAudioStatus has;
    AutoMatchResolutionCommand amr;
    AutoMatchResolutionStatus amrs;
  };

  // A host accepting committed text can separately request IME keystrokes.
  // Absence means the host only knows the legacy supports_text_input flag.
  std::optional<bool> prefers_ime_keys;

  // Only an initial keyboard_state snapshot requests a lock state change.
  // Absent on ordinary heartbeats, releases and legacy peers.
  KeyboardLocks keyboard_locks;

  // Only hosts supporting a one-time lock advertise their disconnect policy.
  std::optional<bool> lock_on_disconnect;
  bool other_controllers_connected = false;
  uint32_t lock_request_id = 0;
  bool lock_accepted = false;

  // Optional order of pointer events across the motion and reliable streams.
  uint64_t pointer_sequence = 0;
  int mouse_display = -1;  // An absolute pointer target, or the host-selected display.
  // Optional RemoteApp window slot for mouse and cursor_state routing.
  // Negative (-1) means unspecified and is omitted on the wire.
  int remote_app_slot = -1;
  // An absolute left release can request a minimum press for polling apps.
  bool mouse_click_compatibility = false;

  // Committed UTF-8 text. Kept outside the POD union for automatic ownership.
  std::string text;
  CursorImage cursor_bitmap;
  std::vector<int> window_displays;
  bool separate_display_cursor = false;
  // Changed contacts in one sampling frame. An empty frame cancels the gesture.
  std::vector<TouchContact> contacts;
  int touch_display = 0;
  // Optional host information extension, also returned with resolution status.
  std::vector<DisplayResolutionInfo> display_resolutions;
  DisplayResolutionChange resolution_change;
  // Controller preferences sent with its initial host information.
  std::vector<DisplayResolutionPreference> preferred_display_resolutions;
  // Optional remote DPI scaling and Zero-Trust remote update payloads.
  DisplayDpiCommand display_dpi_cmd;
  DisplayDpiStatus display_dpi_st;
  RemoteUpdateCommand remote_update_cmd;
  RemoteUpdateStatus remote_update_st;
  // Optional physical gamepad passthrough payloads.
  GamepadState gamepad;
  GamepadRumble rumble;
  GamepadHostStatus gamepad_status;
  // Optional extended-display control and status payloads.
  ExtendedDisplayCommand extended_display_cmd;
  ExtendedDisplayStatus extended_display_st;
  // Optional cross-platform real-time lock-screen status payload.
  ScreenLockStatusAction screen_lock_st{};

  std::string to_json() const;
  bool from_json(const std::string& json_string);

  static std::string ToJson(const RemoteAction& action);
  static bool FromJson(const std::string& json_string, RemoteAction& output);
};

// Releases the dynamically allocated display arrays held by host information.
// Other RemoteAction variants require no explicit cleanup and are left unchanged.
void FreeRemoteAction(RemoteAction& action);

// One display as advertised in host information; bounds are virtual-desktop
// pixel coordinates.
struct HostDisplay {
  std::string name;
  int left = 0;
  int top = 0;
  int right = 0;
  int bottom = 0;
};

// Builds the host_infomation message advertised on every new connection.
// |host_name| is UTF-8 and truncated at a character boundary to fit the wire
// field size. The display arrays are heap-allocated with the same layout the
// decoder produces; release the result with FreeRemoteAction. An allocation
// failure yields an empty display list rather than a partially filled one.
// Missing or oversized app versions are advertised as unknown (empty).
RemoteAction MakeHostInformation(const std::string& host_name,
                                 const std::vector<HostDisplay>& displays,
                                 bool supports_privacy_screen,
                                 const std::string& app_version = {},
                                 HostPlatform platform = HostPlatform::Unknown);

// True only on hosts whose mouse controller injects position-free packets.
bool HostSupportsRelativeMouse();

}  // namespace crossdesk

#endif
