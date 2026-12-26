/*
 * @Author: DI JUNKUN
 * @Date: 2026-10-17
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _INSTANCE_ACTIVATION_H_
#define _INSTANCE_ACTIVATION_H_

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <string>
#include <string_view>

namespace crossdesk::platform {

inline constexpr std::size_t kMaxActivationTokenLength = 4096;
inline constexpr std::size_t kMaxActivationTargetLength = 512;
inline constexpr std::size_t kMaxActivationPasswordLength = 1024;
inline constexpr std::size_t kMaxActivationRemoteAppLength = 256;
inline constexpr std::size_t kMaxActivationPayloadSize = 6144;
inline constexpr std::size_t kMaxPasswordFdReadBytes = 4096;
inline constexpr std::size_t kMaxQueuedActivationRequests = 16;

inline void SecureCleanseMemory(void* ptr, std::size_t size) noexcept {
  if (!ptr || size == 0) return;
#ifdef _WIN32
  SecureZeroMemory(ptr, size);
#else
  volatile unsigned char* p = static_cast<volatile unsigned char*>(ptr);
  while (size--) *p++ = 0;
  std::atomic_signal_fence(std::memory_order_seq_cst);
#endif
}

inline void SecureClearString(std::string& value) noexcept {
  if (!value.empty()) {
    SecureCleanseMemory(value.data(), value.size());
  }
  value.clear();
  value.shrink_to_fit();
}

struct InstanceActivationRequest {
  std::string activation_token;
  std::string connect_target;
  std::string connect_password;
  bool view_only = false;
  bool file_transfer = false;
  bool port_forward = false;
  bool remote_app_mode = false;
  std::string remote_app;

  InstanceActivationRequest() = default;
  ~InstanceActivationRequest() { ClearSensitive(); }

  InstanceActivationRequest(const InstanceActivationRequest&) = default;
  InstanceActivationRequest& operator=(const InstanceActivationRequest& other) {
    if (this != &other) {
      ClearSensitive();
      activation_token = other.activation_token;
      connect_target = other.connect_target;
      connect_password = other.connect_password;
      view_only = other.view_only;
      file_transfer = other.file_transfer;
      port_forward = other.port_forward;
      remote_app_mode = other.remote_app_mode;
      remote_app = other.remote_app;
    }
    return *this;
  }

  InstanceActivationRequest(InstanceActivationRequest&& other) noexcept
      : activation_token(std::move(other.activation_token)),
        connect_target(std::move(other.connect_target)),
        connect_password(std::move(other.connect_password)),
        view_only(other.view_only),
        file_transfer(other.file_transfer),
        port_forward(other.port_forward),
        remote_app_mode(other.remote_app_mode),
        remote_app(std::move(other.remote_app)) {
    other.ClearSensitive();
  }

  InstanceActivationRequest& operator=(
      InstanceActivationRequest&& other) noexcept {
    if (this != &other) {
      ClearSensitive();
      activation_token = std::move(other.activation_token);
      connect_target = std::move(other.connect_target);
      connect_password = std::move(other.connect_password);
      view_only = other.view_only;
      file_transfer = other.file_transfer;
      port_forward = other.port_forward;
      remote_app_mode = other.remote_app_mode;
      remote_app = std::move(other.remote_app);
      other.ClearSensitive();
    }
    return *this;
  }

  bool HasConnectRequest() const noexcept { return !connect_target.empty(); }
  void ClearSensitive() noexcept { SecureClearString(connect_password); }
};

namespace detail {

inline constexpr std::string_view kActivationWireV1 = "CrossDeck.Activate.v1";
inline constexpr std::string_view kActivationWireV2Prefix =
    "CrossDeck.Activate.v2";

inline constexpr std::uint8_t kActivationFlagViewOnly = 0x01;
inline constexpr std::uint8_t kActivationFlagFileTransfer = 0x02;
inline constexpr std::uint8_t kActivationFlagPortForward = 0x04;
inline constexpr std::uint8_t kActivationFlagRemoteApp = 0x08;
inline constexpr std::uint8_t kActivationKnownFlagsMask = 0x0F;

inline bool HasControlChars(std::string_view text) noexcept {
  for (unsigned char ch : text) {
    if (ch < 0x20 || ch == 0x7F) return true;
  }
  return false;
}

inline void AppendU16Be(std::string& out, std::uint16_t value) {
  out.push_back(static_cast<char>((value >> 8) & 0xFF));
  out.push_back(static_cast<char>(value & 0xFF));
}

inline bool ReadU16Be(std::string_view input, std::size_t& offset,
                      std::uint16_t& value) noexcept {
  if (offset + 2 > input.size()) return false;
  const auto hi = static_cast<unsigned char>(input[offset]);
  const auto lo = static_cast<unsigned char>(input[offset + 1]);
  offset += 2;
  value = static_cast<std::uint16_t>((hi << 8) | lo);
  return true;
}

inline bool ReadLengthPrefixedString(std::string_view input,
                                     std::size_t& offset,
                                     std::size_t max_length,
                                     bool reject_control_chars,
                                     std::string& out) {
  std::uint16_t len = 0;
  if (!ReadU16Be(input, offset, len)) return false;
  if (len > max_length || offset + len > input.size()) return false;
  const std::string_view slice = input.substr(offset, len);
  offset += len;
  if (slice.find('\0') != std::string_view::npos) return false;
  if (reject_control_chars && HasControlChars(slice)) return false;
  out.assign(slice.data(), slice.size());
  return true;
}

}  // namespace detail

inline bool IsNineDigitDeviceIdTarget(std::string_view target,
                                      std::string* compact_out = nullptr) {
  std::size_t start = 0;
  std::size_t end = target.size();
  while (start < end && (target[start] == ' ' || target[start] == '\t')) {
    ++start;
  }
  while (end > start && (target[end - 1] == ' ' || target[end - 1] == '\t')) {
    --end;
  }
  if (start >= end) return false;
  const std::string_view trimmed = target.substr(start, end - start);
  if (trimmed.front() < '0' || trimmed.front() > '9' ||
      trimmed.back() < '0' || trimmed.back() > '9') {
    return false;
  }
  std::string compact;
  compact.reserve(9);
  for (char ch : trimmed) {
    if (ch >= '0' && ch <= '9') {
      compact.push_back(ch);
      if (compact.size() > 9) return false;
    } else if (ch == ' ' || ch == '-') {
      continue;
    } else {
      return false;
    }
  }
  if (compact.size() != 9) return false;
  if (compact_out) *compact_out = std::move(compact);
  return true;
}

inline bool EncodeActivationPayload(const InstanceActivationRequest& request,
                                    std::string& out, std::string& error) {
  SecureClearString(out);
  error.clear();

  if (request.activation_token.size() > kMaxActivationTokenLength ||
      request.activation_token.find('\0') != std::string::npos) {
    error = "Invalid activation token";
    return false;
  }
  if (request.connect_target.size() > kMaxActivationTargetLength ||
      request.connect_target.find('\0') != std::string::npos ||
      detail::HasControlChars(request.connect_target)) {
    error = "Invalid connect target";
    return false;
  }
  if (request.connect_password.size() > kMaxActivationPasswordLength ||
      request.connect_password.find('\0') != std::string::npos) {
    error = "Invalid connect password length";
    return false;
  }
  if (request.remote_app.size() > kMaxActivationRemoteAppLength ||
      request.remote_app.find('\0') != std::string::npos ||
      detail::HasControlChars(request.remote_app)) {
    error = "Invalid remote application name";
    return false;
  }

  const bool has_connect_fields =
      request.HasConnectRequest() || !request.connect_password.empty() ||
      request.view_only || request.file_transfer || request.port_forward ||
      request.remote_app_mode || !request.remote_app.empty();

  if (!has_connect_fields) {
    out.assign(detail::kActivationWireV1);
    if (!request.activation_token.empty()) {
      out.push_back('\0');
      out.append(request.activation_token);
    }
    return true;
  }

  if (!request.HasConnectRequest()) {
    error = "Connect payload requires a non-empty target";
    return false;
  }

  const bool remote_app_enabled =
      request.remote_app_mode || !request.remote_app.empty();
  std::uint8_t flags = 0;
  if (request.view_only) flags |= detail::kActivationFlagViewOnly;
  if (request.file_transfer) flags |= detail::kActivationFlagFileTransfer;
  if (request.port_forward) flags |= detail::kActivationFlagPortForward;
  if (remote_app_enabled) flags |= detail::kActivationFlagRemoteApp;

  const std::size_t total_size =
      detail::kActivationWireV2Prefix.size() + 1 + 2 + 8 +
      request.activation_token.size() + request.connect_target.size() +
      request.connect_password.size() + request.remote_app.size();
  if (total_size > kMaxActivationPayloadSize) {
    error = "Activation payload exceeds maximum size";
    return false;
  }

  out.reserve(total_size);
  out.append(detail::kActivationWireV2Prefix);
  out.push_back('\0');
  out.push_back(static_cast<char>(flags));
  out.push_back('\0');  // reserved
  detail::AppendU16Be(
      out, static_cast<std::uint16_t>(request.activation_token.size()));
  out.append(request.activation_token);
  detail::AppendU16Be(
      out, static_cast<std::uint16_t>(request.connect_target.size()));
  out.append(request.connect_target);
  detail::AppendU16Be(
      out, static_cast<std::uint16_t>(request.connect_password.size()));
  out.append(request.connect_password);
  detail::AppendU16Be(out,
                      static_cast<std::uint16_t>(request.remote_app.size()));
  out.append(request.remote_app);
  return true;
}

inline bool DecodeActivationPayload(std::string_view message,
                                    InstanceActivationRequest& out) {
  out.ClearSensitive();
  out = {};
  if (message.empty() || message.size() > kMaxActivationPayloadSize) {
    return false;
  }

  // Legacy v1 activation: bare or with Wayland XDG activation token.
  if (message == detail::kActivationWireV1) {
    return true;
  }
  if (message.size() > detail::kActivationWireV1.size() + 1 &&
      message.substr(0, detail::kActivationWireV1.size()) ==
          detail::kActivationWireV1 &&
      message[detail::kActivationWireV1.size()] == '\0') {
    const std::string_view token =
        message.substr(detail::kActivationWireV1.size() + 1);
    if (token.size() <= kMaxActivationTokenLength &&
        token.find('\0') == std::string_view::npos) {
      out.activation_token.assign(token.data(), token.size());
      return true;
    }
    return false;
  }

  // v2 activation payload with optional CLI connect request.
  const std::size_t prefix_len = detail::kActivationWireV2Prefix.size();
  if (message.size() < prefix_len + 1 + 2 + 8 ||
      message.substr(0, prefix_len) != detail::kActivationWireV2Prefix ||
      message[prefix_len] != '\0') {
    return false;
  }

  std::size_t offset = prefix_len + 1;
  const auto flags = static_cast<std::uint8_t>(message[offset++]);
  const auto reserved = static_cast<std::uint8_t>(message[offset++]);
  if ((flags & ~detail::kActivationKnownFlagsMask) != 0 || reserved != 0) {
    return false;
  }

  InstanceActivationRequest parsed;
  parsed.view_only = (flags & detail::kActivationFlagViewOnly) != 0;
  parsed.file_transfer = (flags & detail::kActivationFlagFileTransfer) != 0;
  parsed.port_forward = (flags & detail::kActivationFlagPortForward) != 0;
  parsed.remote_app_mode = (flags & detail::kActivationFlagRemoteApp) != 0;

  if (!detail::ReadLengthPrefixedString(message, offset,
                                        kMaxActivationTokenLength, false,
                                        parsed.activation_token) ||
      !detail::ReadLengthPrefixedString(message, offset,
                                        kMaxActivationTargetLength, true,
                                        parsed.connect_target) ||
      !detail::ReadLengthPrefixedString(message, offset,
                                        kMaxActivationPasswordLength, false,
                                        parsed.connect_password) ||
      !detail::ReadLengthPrefixedString(message, offset,
                                        kMaxActivationRemoteAppLength, true,
                                        parsed.remote_app) ||
      offset != message.size()) {
    return false;
  }

  if (!parsed.remote_app.empty()) parsed.remote_app_mode = true;
  if (parsed.connect_target.empty() &&
      (!parsed.connect_password.empty() || parsed.view_only ||
       parsed.file_transfer || parsed.port_forward || parsed.remote_app_mode)) {
    return false;
  }

  out = std::move(parsed);
  return true;
}

enum class CliConnectParseStatus { kNone, kOk, kError };

// Reads a password from a POSIX fd, Windows inherited handle, or stdin ("-").
// Trims trailing CR/LF, cleanses temporary buffers, and closes non-stdio handles.
bool ReadPasswordFromDescriptorSpec(std::string_view spec,
                                    std::string& out_password,
                                    std::string& error);

// Parses desktop `--connect` CLI arguments and loads credentials from
// `--password-fd` or `CROSSDECK_PASSWORD`/`CROSSDESK_PASSWORD`.
// Explicitly rejects plaintext `--password` on argv.
CliConnectParseStatus ParseCliConnectArguments(
    int argc, const char* const* argv, InstanceActivationRequest& out_request,
    std::string& error, bool clear_password_env = true);

// Process-local handoff for cold launches started with `--connect`.
void SetPendingLaunchActivationRequest(InstanceActivationRequest request);
bool TakePendingLaunchActivationRequest(InstanceActivationRequest& out);
void ClearPendingLaunchActivationRequest() noexcept;

// Created only by the interactive GUI, on its event-loop thread. Requests can
// arrive during startup and remain pending until the UI is ready to show
// itself.
class InstanceActivationReceiver {
 public:
  explicit InstanceActivationReceiver(std::string application = "CrossDeck");
  ~InstanceActivationReceiver();
  InstanceActivationReceiver(const InstanceActivationReceiver&) = delete;
  InstanceActivationReceiver& operator=(const InstanceActivationReceiver&) =
      delete;

  // The caller must hold this application's client single-instance lease.
  bool Start(std::string& error);
  bool TakeRequest(InstanceActivationRequest& request);
  bool TakeRequest(std::string* activation_token = nullptr);

 private:
  void EnqueueRequest(InstanceActivationRequest request);

  std::string application_;
  std::deque<InstanceActivationRequest> pending_requests_;
#ifdef _WIN32
  static LRESULT CALLBACK WindowProc(HWND window, UINT message, WPARAM wparam,
                                     LPARAM lparam);

  HWND window_ = nullptr;
  UINT activation_message_ = 0;
#else
  void DrainSocket();

  int socket_ = -1;
  std::string socket_path_;
  std::uint64_t socket_device_ = 0;
  std::uint64_t socket_inode_ = 0;
#endif
};

// Targets the current user's GUI on the current desktop, including a daemon
// child. Waits briefly for startup/restart, without waiting on its UI thread.
bool RequestInstanceActivation(std::string& error,
                               const std::string& application = "CrossDeck");
bool RequestInstanceActivation(const InstanceActivationRequest& request,
                               std::string& error,
                               const std::string& application = "CrossDeck");

}  // namespace crossdesk::platform

#endif
