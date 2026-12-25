#include "keyboard_capturer.h"

#include <chrono>
#include <cstring>
#include <map>

#if defined(CROSSDESK_HAS_WAYLAND_CAPTURER) && CROSSDESK_HAS_WAYLAND_CAPTURER
#include <X11/XKBlib.h>
#include <X11/Xlib.h>
#include <X11/keysym.h>

#include <dbus/dbus.h>
#include <linux/input-event-codes.h>
#endif

#include "linux_evdev_keycode.h"
#include "rd_log.h"
#include "wayland_ei_client.h"
#include "wayland_portal_shared.h"

namespace crossdesk {

extern std::map<int, int> vkCodeToX11KeySym;

#if defined(CROSSDESK_HAS_WAYLAND_CAPTURER) && CROSSDESK_HAS_WAYLAND_CAPTURER
namespace {

constexpr const char* kPortalBusName = "org.freedesktop.portal.Desktop";
constexpr const char* kPortalObjectPath = "/org/freedesktop/portal/desktop";
constexpr const char* kPortalRemoteDesktopInterface =
    "org.freedesktop.portal.RemoteDesktop";
constexpr const char* kPortalRequestInterface =
    "org.freedesktop.portal.Request";
constexpr const char* kPortalRequestPathPrefix =
    "/org/freedesktop/portal/desktop/request/";
constexpr const char* kPortalSessionPathPrefix =
    "/org/freedesktop/portal/desktop/session/";

constexpr uint32_t kRemoteDesktopDeviceKeyboard = 1u;
constexpr uint32_t kKeyboardReleased = 0u;
constexpr uint32_t kKeyboardPressed = 1u;
constexpr int kPortalSetupReplyTimeoutMs = 3000;
constexpr int kPortalStartPromptTimeoutMs = 10000;
constexpr int kPortalDbusCallTimeoutMs = 3000;

int NormalizeFallbackKeysym(int keysym) {
  if (keysym >= XK_A && keysym <= XK_Z) {
    return keysym - XK_A + XK_a;
  }
  return keysym;
}

bool ResolveStandardKeysymToEvdev(int keysym, int* evdev_out,
                                  bool* needs_shift_out) {
  if (!evdev_out || !needs_shift_out) return false;
  auto set = [&](int code, bool shift) {
    *evdev_out = code;
    *needs_shift_out = shift;
    return true;
  };
  switch (keysym) {
    case XK_Return:
    case XK_KP_Enter:
      return set(KEY_ENTER, false);
    case XK_Tab:
      return set(KEY_TAB, false);
    case XK_BackSpace:
      return set(KEY_BACKSPACE, false);
    case XK_Escape:
      return set(KEY_ESC, false);
    case XK_space:
      return set(KEY_SPACE, false);
    case XK_minus:
      return set(KEY_MINUS, false);
    case XK_underscore:
      return set(KEY_MINUS, true);
    case XK_equal:
      return set(KEY_EQUAL, false);
    case XK_plus:
      return set(KEY_EQUAL, true);
    case XK_bracketleft:
      return set(KEY_LEFTBRACE, false);
    case XK_braceleft:
      return set(KEY_LEFTBRACE, true);
    case XK_bracketright:
      return set(KEY_RIGHTBRACE, false);
    case XK_braceright:
      return set(KEY_RIGHTBRACE, true);
    case XK_backslash:
      return set(KEY_BACKSLASH, false);
    case XK_bar:
      return set(KEY_BACKSLASH, true);
    case XK_semicolon:
      return set(KEY_SEMICOLON, false);
    case XK_colon:
      return set(KEY_SEMICOLON, true);
    case XK_apostrophe:
      return set(KEY_APOSTROPHE, false);
    case XK_quotedbl:
      return set(KEY_APOSTROPHE, true);
    case XK_grave:
      return set(KEY_GRAVE, false);
    case XK_asciitilde:
      return set(KEY_GRAVE, true);
    case XK_comma:
      return set(KEY_COMMA, false);
    case XK_less:
      return set(KEY_COMMA, true);
    case XK_period:
      return set(KEY_DOT, false);
    case XK_greater:
      return set(KEY_DOT, true);
    case XK_slash:
      return set(KEY_SLASH, false);
    case XK_question:
      return set(KEY_SLASH, true);
    case XK_exclam:
      return set(KEY_1, true);
    case XK_at:
      return set(KEY_2, true);
    case XK_numbersign:
      return set(KEY_3, true);
    case XK_dollar:
      return set(KEY_4, true);
    case XK_percent:
      return set(KEY_5, true);
    case XK_asciicircum:
      return set(KEY_6, true);
    case XK_ampersand:
      return set(KEY_7, true);
    case XK_asterisk:
      return set(KEY_8, true);
    case XK_parenleft:
      return set(KEY_9, true);
    case XK_parenright:
      return set(KEY_0, true);
    default:
      break;
  }
  if (keysym >= XK_0 && keysym <= XK_9) {
    static constexpr int kDigitEvdev[10] = {
        KEY_0, KEY_1, KEY_2, KEY_3, KEY_4,
        KEY_5, KEY_6, KEY_7, KEY_8, KEY_9};
    return set(kDigitEvdev[keysym - XK_0], false);
  }
  static constexpr int kLetterEvdev[26] = {
      KEY_A, KEY_B, KEY_C, KEY_D, KEY_E, KEY_F, KEY_G, KEY_H, KEY_I,
      KEY_J, KEY_K, KEY_L, KEY_M, KEY_N, KEY_O, KEY_P, KEY_Q, KEY_R,
      KEY_S, KEY_T, KEY_U, KEY_V, KEY_W, KEY_X, KEY_Y, KEY_Z};
  if (keysym >= XK_a && keysym <= XK_z) {
    return set(kLetterEvdev[keysym - XK_a], false);
  }
  if (keysym >= XK_A && keysym <= XK_Z) {
    return set(kLetterEvdev[keysym - XK_A], true);
  }
  return false;
}

std::string MakeToken(const char* prefix) {
  const auto now = std::chrono::steady_clock::now().time_since_epoch().count();
  return std::string(prefix) + "_" + std::to_string(now);
}

void LogDbusError(const char* action, DBusError* error) {
  if (error && dbus_error_is_set(error)) {
    LOG_ERROR("{} failed: {} ({})", action,
              error->message ? error->message : "unknown",
              error->name ? error->name : "unknown");
  } else {
    LOG_ERROR("{} failed", action);
  }
}

void AppendDictEntryString(DBusMessageIter* dict, const char* key,
                           const std::string& value) {
  DBusMessageIter entry;
  DBusMessageIter variant;
  const char* key_cstr = key;
  const char* value_cstr = value.c_str();

  dbus_message_iter_open_container(dict, DBUS_TYPE_DICT_ENTRY, nullptr, &entry);
  dbus_message_iter_append_basic(&entry, DBUS_TYPE_STRING, &key_cstr);
  dbus_message_iter_open_container(&entry, DBUS_TYPE_VARIANT, "s", &variant);
  dbus_message_iter_append_basic(&variant, DBUS_TYPE_STRING, &value_cstr);
  dbus_message_iter_close_container(&entry, &variant);
  dbus_message_iter_close_container(dict, &entry);
}

void AppendDictEntryUint32(DBusMessageIter* dict, const char* key,
                           uint32_t value) {
  DBusMessageIter entry;
  DBusMessageIter variant;
  const char* key_cstr = key;

  dbus_message_iter_open_container(dict, DBUS_TYPE_DICT_ENTRY, nullptr, &entry);
  dbus_message_iter_append_basic(&entry, DBUS_TYPE_STRING, &key_cstr);
  dbus_message_iter_open_container(&entry, DBUS_TYPE_VARIANT, "u", &variant);
  dbus_message_iter_append_basic(&variant, DBUS_TYPE_UINT32, &value);
  dbus_message_iter_close_container(&entry, &variant);
  dbus_message_iter_close_container(dict, &entry);
}

void AppendEmptyOptionsDict(DBusMessageIter* iter) {
  DBusMessageIter options;
  dbus_message_iter_open_container(iter, DBUS_TYPE_ARRAY, "{sv}", &options);
  dbus_message_iter_close_container(iter, &options);
}

bool ReadPathLikeVariant(DBusMessageIter* variant, std::string* value) {
  if (!variant || !value) {
    return false;
  }

  const int type = dbus_message_iter_get_arg_type(variant);
  if (type == DBUS_TYPE_OBJECT_PATH || type == DBUS_TYPE_STRING) {
    const char* temp = nullptr;
    dbus_message_iter_get_basic(variant, &temp);
    if (temp && temp[0] != '\0') {
      *value = temp;
      return true;
    }
  }

  return false;
}

bool ReadUint32Like(DBusMessageIter* iter, uint32_t* value) {
  if (!iter || !value) {
    return false;
  }

  const int type = dbus_message_iter_get_arg_type(iter);
  if (type == DBUS_TYPE_UINT32) {
    uint32_t temp = 0;
    dbus_message_iter_get_basic(iter, &temp);
    *value = temp;
    return true;
  }

  if (type == DBUS_TYPE_INT32) {
    int32_t temp = 0;
    dbus_message_iter_get_basic(iter, &temp);
    if (temp < 0) {
      return false;
    }
    *value = static_cast<uint32_t>(temp);
    return true;
  }

  return false;
}

std::string BuildSessionHandleFromRequestPath(
    const std::string& request_path, const std::string& session_handle_token) {
  if (request_path.rfind(kPortalRequestPathPrefix, 0) != 0 ||
      session_handle_token.empty()) {
    return "";
  }

  const size_t sender_start = strlen(kPortalRequestPathPrefix);
  const size_t token_sep = request_path.find('/', sender_start);
  if (token_sep == std::string::npos || token_sep <= sender_start) {
    return "";
  }

  const std::string sender =
      request_path.substr(sender_start, token_sep - sender_start);
  if (sender.empty()) {
    return "";
  }

  return std::string(kPortalSessionPathPrefix) + sender + "/" +
         session_handle_token;
}

struct PortalResponseState {
  std::string request_path;
  bool received = false;
  DBusMessage* message = nullptr;
};

DBusHandlerResult HandlePortalResponseSignal(DBusConnection* connection,
                                             DBusMessage* message,
                                             void* user_data) {
  (void)connection;
  auto* state = static_cast<PortalResponseState*>(user_data);
  if (!state || !message) {
    return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
  }

  if (!dbus_message_is_signal(message, kPortalRequestInterface, "Response")) {
    return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
  }

  const char* path = dbus_message_get_path(message);
  if (!path || state->request_path != path) {
    return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
  }

  if (state->message) {
    dbus_message_unref(state->message);
    state->message = nullptr;
  }

  state->message = dbus_message_ref(message);
  state->received = true;
  return DBUS_HANDLER_RESULT_HANDLED;
}

DBusMessage* WaitForPortalResponse(DBusConnection* connection,
                                   const std::string& request_path,
                                   const std::atomic<bool>& stopping,
                                   int timeout_ms = kPortalStartPromptTimeoutMs) {
  if (!connection || request_path.empty() ||
      stopping.load(std::memory_order_acquire)) {
    return nullptr;
  }

  PortalResponseState state;
  state.request_path = request_path;

  DBusError error;
  dbus_error_init(&error);

  const std::string match_rule =
      "type='signal',interface='" + std::string(kPortalRequestInterface) +
      "',member='Response',path='" + request_path + "'";
  dbus_bus_add_match(connection, match_rule.c_str(), &error);
  if (dbus_error_is_set(&error)) {
    LogDbusError("dbus_bus_add_match", &error);
    dbus_error_free(&error);
    return nullptr;
  }

  dbus_connection_add_filter(connection, HandlePortalResponseSignal, &state,
                             nullptr);

  auto deadline =
      std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  while (!stopping.load(std::memory_order_acquire) && !state.received &&
         std::chrono::steady_clock::now() < deadline) {
    if (!dbus_connection_read_write(connection, 50)) {
      break;
    }
    while (dbus_connection_dispatch(connection) == DBUS_DISPATCH_DATA_REMAINS) {
    }
  }

  dbus_connection_remove_filter(connection, HandlePortalResponseSignal, &state);

  DBusError remove_error;
  dbus_error_init(&remove_error);
  dbus_bus_remove_match(connection, match_rule.c_str(), &remove_error);
  if (dbus_error_is_set(&remove_error)) {
    dbus_error_free(&remove_error);
  }

  return state.message;
}

bool ExtractRequestPath(DBusMessage* reply, std::string* request_path) {
  if (!reply || !request_path) {
    return false;
  }

  const char* path = nullptr;
  DBusError error;
  dbus_error_init(&error);
  const dbus_bool_t ok = dbus_message_get_args(
      reply, &error, DBUS_TYPE_OBJECT_PATH, &path, DBUS_TYPE_INVALID);
  if (!ok || !path) {
    LogDbusError("dbus_message_get_args(request_path)", &error);
    dbus_error_free(&error);
    return false;
  }

  *request_path = path;
  return true;
}

bool ExtractPortalResponse(DBusMessage* message, uint32_t* response_code,
                           DBusMessageIter* results_array) {
  if (!message || !response_code || !results_array) {
    return false;
  }

  DBusMessageIter iter;
  if (!dbus_message_iter_init(message, &iter) ||
      dbus_message_iter_get_arg_type(&iter) != DBUS_TYPE_UINT32) {
    return false;
  }

  dbus_message_iter_get_basic(&iter, response_code);
  if (!dbus_message_iter_next(&iter) ||
      dbus_message_iter_get_arg_type(&iter) != DBUS_TYPE_ARRAY) {
    return false;
  }

  *results_array = iter;
  return true;
}

bool SendPortalRequestAndHandleResponse(
    DBusConnection* connection, const char* interface_name,
    const char* method_name, const char* action_name,
    const std::function<bool(DBusMessage*)>& append_message_args,
    const std::atomic<bool>& stopping, int response_timeout_ms,
    const std::function<bool(uint32_t, DBusMessageIter*)>& handle_results,
    std::string* request_path_out = nullptr, bool* unavailable = nullptr) {
  if (!connection || !interface_name || interface_name[0] == '\0' ||
      !method_name || method_name[0] == '\0' ||
      stopping.load(std::memory_order_acquire)) {
    return false;
  }

  DBusMessage* message = dbus_message_new_method_call(
      kPortalBusName, kPortalObjectPath, interface_name, method_name);
  if (!message) {
    LOG_ERROR("Failed to allocate {} message", method_name);
    return false;
  }

  if (append_message_args && !append_message_args(message)) {
    dbus_message_unref(message);
    LOG_ERROR("{} arguments are malformed", method_name);
    return false;
  }

  DBusError error;
  dbus_error_init(&error);
  DBusMessage* reply = dbus_connection_send_with_reply_and_block(
      connection, message, kPortalDbusCallTimeoutMs, &error);
  dbus_message_unref(message);
  if (!reply) {
    if (unavailable) {
      *unavailable = dbus_error_has_name(&error, DBUS_ERROR_SERVICE_UNKNOWN) ||
                     dbus_error_has_name(&error, DBUS_ERROR_UNKNOWN_METHOD) ||
                     dbus_error_has_name(&error, DBUS_ERROR_UNKNOWN_INTERFACE);
    }
    LogDbusError(action_name ? action_name : method_name, &error);
    dbus_error_free(&error);
    return false;
  }

  std::string request_path;
  const bool got_request_path = ExtractRequestPath(reply, &request_path);
  dbus_message_unref(reply);
  if (!got_request_path) {
    return false;
  }
  if (request_path_out) {
    *request_path_out = request_path;
  }

  DBusMessage* response =
      WaitForPortalResponse(connection, request_path, stopping,
                            response_timeout_ms);
  if (!response) {
    LOG_ERROR("Timed out or interrupted waiting for {} response", method_name);
    return false;
  }

  uint32_t response_code = 1;
  DBusMessageIter results;
  const bool parsed = ExtractPortalResponse(response, &response_code, &results);
  if (!parsed) {
    dbus_message_unref(response);
    LOG_ERROR("{} response was malformed", method_name);
    return false;
  }

  const bool ok = handle_results ? handle_results(response_code, &results)
                                 : (response_code == 0);
  dbus_message_unref(response);
  return ok;
}

}  // namespace
#endif

#if defined(CROSSDESK_HAS_WAYLAND_CAPTURER) && CROSSDESK_HAS_WAYLAND_CAPTURER
bool PlatformKeyboardCapturer::HasWaylandTextBackend(bool allow_virtual_keyboard) const {
  // Inspect capabilities before advertising text. This does not open a remote
  // desktop session or request keyboard access.
  if (auto* bus = dbus_bus_get(DBUS_BUS_SESSION, nullptr)) {
    auto devices = AvailableWaylandDeviceTypes(bus);
    dbus_connection_unref(bus);
    if (devices) return (*devices & kRemoteDesktopDeviceKeyboard) != 0;
  }
  return allow_virtual_keyboard && HasVirtualKeyboardProtocol();
}
#endif

bool PlatformKeyboardCapturer::TryAttachSharedWaylandPortal() {
#if defined(CROSSDESK_HAS_WAYLAND_CAPTURER) && CROSSDESK_HAS_WAYLAND_CAPTURER
  if (stopping_.load(std::memory_order_acquire)) {
    return false;
  }
  SharedWaylandPortalSessionInfo shared_session;
  if (!AcquireSharedWaylandPortalSessionForKeyboard(&shared_session)) {
    return false;
  }
  CleanupWaylandPortal();
  dbus_connection_ = shared_session.connection;
  wayland_session_handle_ = shared_session.session_handle;
  wayland_ei_client_ = shared_session.ei_client;
  using_shared_wayland_session_ = true;
  wayland_portal_unavailable_ = false;
  LOG_INFO(
      "Keyboard controller attached to shared Wayland portal session "
      "(libei={})",
      wayland_ei_client_ != nullptr);
  return true;
#else
  return false;
#endif
}

bool PlatformKeyboardCapturer::InitWaylandPortal() {
#if defined(CROSSDESK_HAS_WAYLAND_CAPTURER) && CROSSDESK_HAS_WAYLAND_CAPTURER
  CleanupWaylandPortal();
  if (stopping_.load(std::memory_order_acquire)) {
    return false;
  }

  if (TryAttachSharedWaylandPortal()) {
    return true;
  }

  for (int attempt = 0; attempt < 2; ++attempt) {
    const bool allow_eis = (attempt == 0);
    DBusError error;
    dbus_error_init(&error);

    dbus_connection_ = dbus_bus_get_private(DBUS_BUS_SESSION, &error);
    if (!dbus_connection_) {
      wayland_portal_unavailable_ =
          dbus_error_has_name(&error, DBUS_ERROR_NO_SERVER) ||
          dbus_error_has_name(&error, DBUS_ERROR_FILE_NOT_FOUND) ||
          dbus_error_has_name(&error, DBUS_ERROR_NOT_SUPPORTED);
      LogDbusError("dbus_bus_get_private", &error);
      dbus_error_free(&error);
      return false;
    }
    dbus_connection_set_exit_on_disconnect(dbus_connection_, FALSE);

    const std::string session_handle_token =
        MakeToken("crossdeck_keyboard_session");
    std::string request_path;
    const bool create_ok = SendPortalRequestAndHandleResponse(
        dbus_connection_, kPortalRemoteDesktopInterface, "CreateSession",
        "CreateSession",
        [&](DBusMessage* message) {
          DBusMessageIter iter;
          DBusMessageIter options;
          dbus_message_iter_init_append(message, &iter);
          dbus_message_iter_open_container(&iter, DBUS_TYPE_ARRAY, "{sv}",
                                           &options);
          AppendDictEntryString(&options, "session_handle_token",
                                session_handle_token);
          AppendDictEntryString(&options, "handle_token",
                                MakeToken("crossdeck_keyboard_req"));
          dbus_message_iter_close_container(&iter, &options);
          return true;
        },
        stopping_, kPortalSetupReplyTimeoutMs,
        [&](uint32_t response_code, DBusMessageIter* results) {
          if (response_code != 0) {
            LOG_ERROR("RemoteDesktop.CreateSession denied, response={}",
                      response_code);
            return false;
          }

          DBusMessageIter dict;
          dbus_message_iter_recurse(results, &dict);
          while (dbus_message_iter_get_arg_type(&dict) != DBUS_TYPE_INVALID) {
            if (dbus_message_iter_get_arg_type(&dict) == DBUS_TYPE_DICT_ENTRY) {
              DBusMessageIter entry;
              dbus_message_iter_recurse(&dict, &entry);

              const char* key = nullptr;
              dbus_message_iter_get_basic(&entry, &key);
              if (key && dbus_message_iter_next(&entry) &&
                  dbus_message_iter_get_arg_type(&entry) == DBUS_TYPE_VARIANT &&
                  strcmp(key, "session_handle") == 0) {
                DBusMessageIter variant;
                std::string parsed_handle;
                dbus_message_iter_recurse(&entry, &variant);
                if (ReadPathLikeVariant(&variant, &parsed_handle) &&
                    !parsed_handle.empty()) {
                  wayland_session_handle_ = parsed_handle;
                  break;
                }
              }
            }
            dbus_message_iter_next(&dict);
          }
          return true;
        },
        &request_path, &wayland_portal_unavailable_);

    if (!create_ok) {
      CleanupWaylandPortal();
      return false;
    }

    if (wayland_session_handle_.empty()) {
      wayland_session_handle_ =
          BuildSessionHandleFromRequestPath(request_path, session_handle_token);
    }

    if (wayland_session_handle_.empty()) {
      LOG_ERROR("RemoteDesktop.CreateSession did not return session handle");
      CleanupWaylandPortal();
      return false;
    }

    const char* session_handle = wayland_session_handle_.c_str();
    const bool select_ok = SendPortalRequestAndHandleResponse(
        dbus_connection_, kPortalRemoteDesktopInterface, "SelectDevices",
        "SelectDevices",
        [&](DBusMessage* message) {
          DBusMessageIter iter;
          DBusMessageIter options;
          dbus_message_iter_init_append(message, &iter);
          dbus_message_iter_append_basic(&iter, DBUS_TYPE_OBJECT_PATH,
                                         &session_handle);
          dbus_message_iter_open_container(&iter, DBUS_TYPE_ARRAY, "{sv}",
                                           &options);
          AppendDictEntryUint32(&options, "types",
                                kRemoteDesktopDeviceKeyboard);
          AppendDictEntryString(&options, "handle_token",
                                MakeToken("crossdeck_keyboard_req"));
          dbus_message_iter_close_container(&iter, &options);
          return true;
        },
        stopping_, kPortalSetupReplyTimeoutMs,
        [](uint32_t response_code, DBusMessageIter*) {
          if (response_code != 0) {
            LOG_ERROR("RemoteDesktop.SelectDevices denied, response={}",
                      response_code);
            return false;
          }
          return true;
        });

    if (!select_ok) {
      CleanupWaylandPortal();
      return false;
    }

    const char* parent_window = "";
    bool keyboard_granted = false;
    const bool start_ok = SendPortalRequestAndHandleResponse(
        dbus_connection_, kPortalRemoteDesktopInterface, "Start", "Start",
        [&](DBusMessage* message) {
          DBusMessageIter iter;
          DBusMessageIter options;
          dbus_message_iter_init_append(message, &iter);
          dbus_message_iter_append_basic(&iter, DBUS_TYPE_OBJECT_PATH,
                                         &session_handle);
          dbus_message_iter_append_basic(&iter, DBUS_TYPE_STRING,
                                         &parent_window);
          dbus_message_iter_open_container(&iter, DBUS_TYPE_ARRAY, "{sv}",
                                           &options);
          AppendDictEntryString(&options, "handle_token",
                                MakeToken("crossdeck_keyboard_req"));
          dbus_message_iter_close_container(&iter, &options);
          return true;
        },
        stopping_, kPortalStartPromptTimeoutMs,
        [&](uint32_t response_code, DBusMessageIter* results) {
          if (response_code != 0) {
            LOG_ERROR("RemoteDesktop.Start denied, response={}", response_code);
            return false;
          }

          uint32_t granted_devices = 0;
          DBusMessageIter dict;
          dbus_message_iter_recurse(results, &dict);
          while (dbus_message_iter_get_arg_type(&dict) != DBUS_TYPE_INVALID) {
            if (dbus_message_iter_get_arg_type(&dict) == DBUS_TYPE_DICT_ENTRY) {
              DBusMessageIter entry;
              dbus_message_iter_recurse(&dict, &entry);

              const char* key = nullptr;
              dbus_message_iter_get_basic(&entry, &key);
              if (key && dbus_message_iter_next(&entry) &&
                  dbus_message_iter_get_arg_type(&entry) == DBUS_TYPE_VARIANT) {
                DBusMessageIter variant;
                dbus_message_iter_recurse(&entry, &variant);
                if (strcmp(key, "devices") == 0) {
                  ReadUint32Like(&variant, &granted_devices);
                }
              }
            }
            dbus_message_iter_next(&dict);
          }

          keyboard_granted =
              (granted_devices & kRemoteDesktopDeviceKeyboard) != 0;
          if (!keyboard_granted) {
            LOG_ERROR(
                "RemoteDesktop.Start granted devices mask={}, keyboard not "
                "allowed",
                granted_devices);
            return false;
          }
          return true;
        });

    if (!start_ok) {
      CleanupWaylandPortal();
      return false;
    }

    if (!keyboard_granted) {
      LOG_ERROR("RemoteDesktop session started without keyboard permission");
      CleanupWaylandPortal();
      return false;
    }

    if (allow_eis) {
      WaylandEiConnectStatus ei_status = WaylandEiConnectStatus::kNotAttempted;
      wayland_ei_client_ = TryCreateWaylandEiClientForPortalSession(
          dbus_connection_, wayland_session_handle_, kEiCapKeyboard,
          &ei_status);
      if (ei_status == WaylandEiConnectStatus::kHandshakeFailed) {
        LOG_WARN(
            "Standalone Wayland keyboard EIS handshake failed after "
            "ConnectToEIS; closing EIS-tainted session and recreating a pure "
            "D-Bus session");
        CleanupWaylandPortal();
        continue;
      }
    }

    return true;
  }

  return false;
#else
  return false;
#endif
}

void PlatformKeyboardCapturer::CleanupWaylandPortal() {
  if (!using_shared_wayland_session_ && wayland_ei_client_) {
    wayland_ei_client_->Disconnect();
  }
  wayland_ei_client_.reset();
#if defined(CROSSDESK_HAS_WAYLAND_CAPTURER) && CROSSDESK_HAS_WAYLAND_CAPTURER
  if (using_shared_wayland_session_) {
    DBusConnection* close_connection = nullptr;
    std::string close_session_handle;
    ReleaseSharedWaylandPortalSession(wayland_session_handle_, false,
                                      &close_connection, &close_session_handle);
    if (close_connection) {
      CloseWaylandPortalSessionAndConnection(
          close_connection, close_session_handle,
          "RemoteDesktop.Session.Close");
    }
    dbus_connection_ = nullptr;
  } else if (dbus_connection_) {
    CloseWaylandPortalSessionAndConnection(dbus_connection_,
                                           wayland_session_handle_,
                                           "RemoteDesktop.Session.Close");
    dbus_connection_ = nullptr;
  }
#endif

  using_shared_wayland_session_ = false;
  use_wayland_portal_ = false;
  wayland_session_handle_.clear();
}

int PlatformKeyboardCapturer::SendWaylandKeyboardCommand(int key_code, bool is_down,
                                                 uint32_t scan_code,
                                                 bool extended) {
#if defined(CROSSDESK_HAS_WAYLAND_CAPTURER) && CROSSDESK_HAS_WAYLAND_CAPTURER
  if (!dbus_connection_ || wayland_session_handle_.empty()) {
    return -1;
  }

  const uint32_t key_state = is_down ? kKeyboardPressed : kKeyboardReleased;

  const int evdev_keycode =
      ResolveLinuxEvdevKeycodeFromWindowsKey(key_code, scan_code, extended);
  if (evdev_keycode >= 0) {
    if (NotifyWaylandKeyboardKeycode(evdev_keycode, key_state)) {
      return 0;
    }
    if (wayland_ei_client_) {
      LOG_ERROR(
          "Failed to send Wayland EIS keyboard keycode event, vk_code={}, "
          "evdev_keycode={}, is_down={}",
          key_code, evdev_keycode, is_down);
      return -3;
    }
  }

  const auto key_it = vkCodeToX11KeySym.find(key_code);
  if (key_it == vkCodeToX11KeySym.end()) {
    if (evdev_keycode >= 0) {
      LOG_ERROR(
          "Failed to send Wayland keyboard keycode event, vk_code={}, "
          "evdev_keycode={}, is_down={}",
          key_code, evdev_keycode, is_down);
      return -3;
    }
    return 0;
  }

  // Prefer keycode injection to preserve physical-key semantics and avoid
  // implicit Shift interpretation for uppercase keysyms.
  if (display_) {
    std::lock_guard<std::mutex> lock(x11_injection_mutex_);
    const int keysym = key_it->second;
    const KeyCode x11_keycode =
        XKeysymToKeycode(display_, static_cast<KeySym>(keysym));
    if (x11_keycode > 8) {
      const int x11_evdev_keycode = static_cast<int>(x11_keycode) - 8;
      if (NotifyWaylandKeyboardKeycode(x11_evdev_keycode, key_state)) {
        return 0;
      }
    }
  }

  const int keysym = key_it->second;
  const int fallback_keysym = NormalizeFallbackKeysym(keysym);
  if (NotifyWaylandKeyboardKeysym(fallback_keysym, key_state)) {
    return 0;
  }

  LOG_ERROR("Failed to send Wayland keyboard event, vk_code={}, is_down={}",
            key_code, is_down);
  return -3;
#else
  (void)key_code;
  (void)is_down;
  (void)scan_code;
  (void)extended;
  return -1;
#endif
}

bool PlatformKeyboardCapturer::NotifyWaylandKeyboardKeysym(int keysym, uint32_t state) {
#if defined(CROSSDESK_HAS_WAYLAND_CAPTURER) && CROSSDESK_HAS_WAYLAND_CAPTURER
  if (wayland_ei_client_) {
    // Portal spec disables D-Bus NotifyKeyboardKeysym after ConnectToEIS.
    // Translate to a legal evdev keycode (+ Shift when required) for EIS,
    // and never blindly issue a disabled D-Bus call.
    int evdev_keycode = -1;
    bool needs_shift = false;
    if (display_) {
      std::lock_guard<std::mutex> lock(x11_injection_mutex_);
      const KeyCode x11_keycode =
          XKeysymToKeycode(display_, static_cast<KeySym>(keysym));
      if (x11_keycode > 8) {
        const KeySym level0 = XkbKeycodeToKeysym(display_, x11_keycode, 0, 0);
        const KeySym level1 = XkbKeycodeToKeysym(display_, x11_keycode, 0, 1);
        if (level0 == static_cast<KeySym>(keysym)) {
          evdev_keycode = static_cast<int>(x11_keycode) - 8;
          needs_shift = false;
        } else if (level1 == static_cast<KeySym>(keysym)) {
          evdev_keycode = static_cast<int>(x11_keycode) - 8;
          needs_shift = true;
        }
      }
    }
    if (evdev_keycode < 0) {
      ResolveStandardKeysymToEvdev(keysym, &evdev_keycode, &needs_shift);
    }
    if (evdev_keycode < 0) {
      static std::atomic<bool> logged_eis_keysym_unsupported{false};
      if (!logged_eis_keysym_unsupported.exchange(true,
                                                  std::memory_order_relaxed)) {
        LOG_WARN(
            "Wayland EIS does not support raw keysym 0x{:x} and D-Bus "
            "NotifyKeyboardKeysym is disabled after ConnectToEIS; skipping",
            static_cast<uint32_t>(keysym));
      }
      return false;
    }

    const bool is_press = (state == kKeyboardPressed);
    if (needs_shift && is_press) {
      if (!wayland_ei_client_->SendKeyboardKey(KEY_LEFTSHIFT, true)) {
        return false;
      }
      if (!wayland_ei_client_->SendKeyboardKey(
              static_cast<uint32_t>(evdev_keycode), true)) {
        (void)wayland_ei_client_->SendKeyboardKey(KEY_LEFTSHIFT, false);
        return false;
      }
      return true;
    }
    const bool ok = wayland_ei_client_->SendKeyboardKey(
        static_cast<uint32_t>(evdev_keycode), is_press);
    if (needs_shift && !is_press) {
      (void)wayland_ei_client_->SendKeyboardKey(KEY_LEFTSHIFT, false);
    }
    return ok;
  }
  return SendWaylandPortalVoidCall(
      "NotifyKeyboardKeysym", [&](DBusMessageIter* iter) {
        const char* session_handle = wayland_session_handle_.c_str();
        int32_t key_sym = keysym;
        uint32_t key_state = state;
        dbus_message_iter_append_basic(iter, DBUS_TYPE_OBJECT_PATH,
                                       &session_handle);
        AppendEmptyOptionsDict(iter);
        dbus_message_iter_append_basic(iter, DBUS_TYPE_INT32, &key_sym);
        dbus_message_iter_append_basic(iter, DBUS_TYPE_UINT32, &key_state);
      });
#else
  (void)keysym;
  (void)state;
  return false;
#endif
}

bool PlatformKeyboardCapturer::NotifyWaylandKeyboardKeycode(int keycode,
                                                    uint32_t state) {
#if defined(CROSSDESK_HAS_WAYLAND_CAPTURER) && CROSSDESK_HAS_WAYLAND_CAPTURER
  if (wayland_ei_client_) {
    return keycode >= 0 &&
           wayland_ei_client_->SendKeyboardKey(static_cast<uint32_t>(keycode),
                                               state == kKeyboardPressed);
  }
  return SendWaylandPortalVoidCall(
      "NotifyKeyboardKeycode", [&](DBusMessageIter* iter) {
        const char* session_handle = wayland_session_handle_.c_str();
        int32_t key_code = keycode;
        uint32_t key_state = state;
        dbus_message_iter_append_basic(iter, DBUS_TYPE_OBJECT_PATH,
                                       &session_handle);
        AppendEmptyOptionsDict(iter);
        dbus_message_iter_append_basic(iter, DBUS_TYPE_INT32, &key_code);
        dbus_message_iter_append_basic(iter, DBUS_TYPE_UINT32, &key_state);
      });
#else
  (void)keycode;
  (void)state;
  return false;
#endif
}

bool PlatformKeyboardCapturer::SendWaylandPortalVoidCall(
    const char* method_name,
    const std::function<void(DBusMessageIter*)>& append_args) {
#if defined(CROSSDESK_HAS_WAYLAND_CAPTURER) && CROSSDESK_HAS_WAYLAND_CAPTURER
  if (!dbus_connection_ || !method_name || method_name[0] == '\0') {
    return false;
  }

  DBusMessage* message = dbus_message_new_method_call(
      kPortalBusName, kPortalObjectPath, kPortalRemoteDesktopInterface,
      method_name);
  if (!message) {
    LOG_ERROR("Failed to allocate {} message", method_name);
    return false;
  }

  DBusMessageIter iter;
  dbus_message_iter_init_append(message, &iter);
  if (append_args) {
    append_args(&iter);
  }

  DBusError error;
  dbus_error_init(&error);
  DBusMessage* reply = dbus_connection_send_with_reply_and_block(
      dbus_connection_, message, kPortalDbusCallTimeoutMs, &error);
  dbus_message_unref(message);
  if (!reply) {
    const bool session_invalidated =
        !dbus_connection_get_is_connected(dbus_connection_) ||
        dbus_error_has_name(&error, DBUS_ERROR_DISCONNECTED) ||
        dbus_error_has_name(&error, DBUS_ERROR_ACCESS_DENIED) ||
        dbus_error_has_name(&error, DBUS_ERROR_UNKNOWN_OBJECT) ||
        dbus_error_has_name(&error, "org.freedesktop.portal.Error.InvalidArgument") ||
        dbus_error_has_name(&error, "org.freedesktop.portal.Error.NotAllowed") ||
        dbus_error_has_name(&error, "org.freedesktop.portal.Error.Failed");
    LogDbusError(method_name, &error);
    dbus_error_free(&error);
    if (session_invalidated) {
      // Session was revoked (e.g. stopped from the system top bar). Reset so
      // subsequent input can reattach to a shared session or retry after cooldown.
      CleanupWaylandPortal();
      wayland_init_attempted_ = true;
      next_wayland_init_attempt_ =
          std::chrono::steady_clock::now() + std::chrono::seconds(2);
    }
    return false;
  }

  if (dbus_message_get_type(reply) == DBUS_MESSAGE_TYPE_ERROR) {
    const char* error_name = dbus_message_get_error_name(reply);
    LOG_ERROR("{} returned DBus error: {}", method_name,
              error_name ? error_name : "unknown");
    dbus_message_unref(reply);
    CleanupWaylandPortal();
    wayland_init_attempted_ = true;
    next_wayland_init_attempt_ =
        std::chrono::steady_clock::now() + std::chrono::seconds(2);
    return false;
  }

  dbus_message_unref(reply);
  return true;
#else
  (void)method_name;
  (void)append_args;
  return false;
#endif
}

}  // namespace crossdesk
