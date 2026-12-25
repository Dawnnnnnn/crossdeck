#include "wayland_portal_shared.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

#if defined(CROSSDESK_HAS_WAYLAND_CAPTURER) && CROSSDESK_HAS_WAYLAND_CAPTURER
#include <dbus/dbus.h>
#endif

#include "../input/wayland_ei_client.h"
#include "rd_log.h"

namespace crossdesk {

namespace {

struct SharedSessionEntry {
  SharedWaylandPortalSessionInfo info;
  int refs = 0;
  bool retired = false;
};

std::mutex& SharedSessionMutex() {
  static std::mutex mutex;
  return mutex;
}

std::unordered_map<std::string, SharedSessionEntry>& SharedSessions() {
  static std::unordered_map<std::string, SharedSessionEntry> sessions;
  return sessions;
}

std::string& ActiveSharedSessionHandle() {
  static std::string handle;
  return handle;
}

#if defined(CROSSDESK_HAS_WAYLAND_CAPTURER) && CROSSDESK_HAS_WAYLAND_CAPTURER
constexpr const char* kPortalBusName = "org.freedesktop.portal.Desktop";
constexpr const char* kPortalSessionInterface =
    "org.freedesktop.portal.Session";
constexpr int kPortalCloseWaitMs = 100;

void LogCloseDbusError(const char* action, DBusError* error) {
  if (error && dbus_error_is_set(error)) {
    LOG_ERROR("{} failed: {} ({})", action,
              error->message ? error->message : "unknown",
              error->name ? error->name : "unknown");
  } else {
    LOG_ERROR("{} failed", action);
  }
}

bool ReadStreamInteger(DBusMessageIter* iter, int* value) {
  const int type = dbus_message_iter_get_arg_type(iter);
  if (type != DBUS_TYPE_INT32 && type != DBUS_TYPE_UINT32) return false;
  dbus_message_iter_get_basic(iter, value);
  return true;
}

// The portal forwards absolute coordinates to Mutter in stream pixels. Its
// published monitor position and bounds, however, come from the logical layout.
double MutterAbsoluteScale(DBusConnection* connection,
                           const std::string& session, int x, int y) {
  using Message = std::unique_ptr<DBusMessage, decltype(&dbus_message_unref)>;
  // A Mutter desktop can also run other portal implementations. Only apply
  // its legacy coordinate conversion to a session exported by the GNOME
  // backend.
  Message probe(dbus_message_new_method_call(
                    "org.freedesktop.impl.portal.desktop.gnome",
                    session.c_str(), DBUS_INTERFACE_PROPERTIES, "Get"),
                dbus_message_unref);
  if (!probe) return 1.0;
  dbus_message_set_auto_start(probe.get(), false);
  const char* interface = "org.freedesktop.impl.portal.Session";
  const char* property = "version";
  dbus_message_append_args(probe.get(), DBUS_TYPE_STRING, &interface,
                           DBUS_TYPE_STRING, &property, DBUS_TYPE_INVALID);
  Message version(dbus_connection_send_with_reply_and_block(
                      connection, probe.get(), 1000, nullptr),
                  dbus_message_unref);
  if (!version || !dbus_message_has_signature(version.get(), "v")) return 1.0;

  constexpr char service[] = "org.gnome.Mutter.DisplayConfig";
  Message request(
      dbus_message_new_method_call(service, "/org/gnome/Mutter/DisplayConfig",
                                   service, "GetCurrentState"),
      dbus_message_unref);
  if (!request) return 1.0;
  dbus_message_set_auto_start(request.get(), false);
  Message reply(dbus_connection_send_with_reply_and_block(
                    connection, request.get(), 1000, nullptr),
                dbus_message_unref);
  if (!reply || !dbus_message_has_signature(
                    reply.get(),
                    "ua((ssss)a(siiddada{sv})a{sv})a(iiduba(ssss)a{sv})a{sv}"))
    return 1.0;

  DBusMessageIter args, monitors, props;
  dbus_message_iter_init(reply.get(), &args);
  dbus_message_iter_next(&args);  // Skip the serial and physical monitor list.
  dbus_message_iter_next(&args);
  dbus_message_iter_recurse(&args, &monitors);
  dbus_message_iter_next(&args);
  dbus_message_iter_recurse(&args, &props);
  while (dbus_message_iter_get_arg_type(&props) == DBUS_TYPE_DICT_ENTRY) {
    DBusMessageIter entry, value;
    const char* key = nullptr;
    dbus_message_iter_recurse(&props, &entry);
    dbus_message_iter_get_basic(&entry, &key);
    if (std::strcmp(key, "layout-mode") == 0) {
      dbus_message_iter_next(&entry);
      dbus_message_iter_recurse(&entry, &value);
      uint32_t mode = 0;
      if (dbus_message_iter_get_arg_type(&value) != DBUS_TYPE_UINT32)
        return 1.0;
      dbus_message_iter_get_basic(&value, &mode);
      if (mode != 1)
        return 1.0;  // Physical layout uses unscaled absolute motion.
      break;
    }
    dbus_message_iter_next(&props);
  }
  while (dbus_message_iter_get_arg_type(&monitors) == DBUS_TYPE_STRUCT) {
    DBusMessageIter monitor;
    dbus_message_iter_recurse(&monitors, &monitor);
    int32_t left, top;
    dbus_message_iter_get_basic(&monitor, &left);
    dbus_message_iter_next(&monitor);
    dbus_message_iter_get_basic(&monitor, &top);
    if (left == x && top == y) {
      double scale;
      dbus_message_iter_next(&monitor);
      dbus_message_iter_get_basic(&monitor, &scale);
      return std::isfinite(scale) && scale > 0 ? scale : 1.0;
    }
    dbus_message_iter_next(&monitors);
  }
  return 1.0;
}

#endif
}  // namespace

#if defined(CROSSDESK_HAS_WAYLAND_CAPTURER) && CROSSDESK_HAS_WAYLAND_CAPTURER
WaylandPortalStream ReadWaylandPortalStream(DBusConnection* connection,
                                            const std::string& session,
                                            DBusMessageIter* streams) {
  WaylandPortalStream result;
  DBusMessageIter items, stream, props;
  if (dbus_message_iter_get_arg_type(streams) != DBUS_TYPE_ARRAY) return result;
  dbus_message_iter_recurse(streams, &items);
  if (dbus_message_iter_get_arg_type(&items) != DBUS_TYPE_STRUCT) return result;
  dbus_message_iter_recurse(&items, &stream);
  if (dbus_message_iter_get_arg_type(&stream) != DBUS_TYPE_UINT32)
    return result;
  dbus_message_iter_get_basic(&stream, &result.id);
  if (!dbus_message_iter_next(&stream) ||
      dbus_message_iter_get_arg_type(&stream) != DBUS_TYPE_ARRAY)
    return result;
  dbus_message_iter_recurse(&stream, &props);

  int logical_width = 0, logical_height = 0;
  int x = 0, y = 0;
  bool has_position = false;
  while (dbus_message_iter_get_arg_type(&props) == DBUS_TYPE_DICT_ENTRY) {
    DBusMessageIter entry, value, pair;
    const char* key = nullptr;
    dbus_message_iter_recurse(&props, &entry);
    if (dbus_message_iter_get_arg_type(&entry) != DBUS_TYPE_STRING) break;
    dbus_message_iter_get_basic(&entry, &key);
    if (!dbus_message_iter_next(&entry) ||
        dbus_message_iter_get_arg_type(&entry) != DBUS_TYPE_VARIANT)
      break;
    dbus_message_iter_recurse(&entry, &value);
    if (std::strcmp(key, "mapping_id") == 0 &&
        dbus_message_iter_get_arg_type(&value) == DBUS_TYPE_STRING) {
      const char* mapping_id = nullptr;
      dbus_message_iter_get_basic(&value, &mapping_id);
      if (mapping_id && mapping_id[0] != '\0') {
        result.mapping_id = mapping_id;
      }
    } else if (dbus_message_iter_get_arg_type(&value) == DBUS_TYPE_STRUCT) {
      dbus_message_iter_recurse(&value, &pair);
      int first, second;
      if (ReadStreamInteger(&pair, &first) && dbus_message_iter_next(&pair) &&
          ReadStreamInteger(&pair, &second)) {
        if (std::strcmp(key, "position") == 0) {
          x = first;
          y = second;
          has_position = true;
        } else if (std::strcmp(key, "logical_size") == 0) {
          logical_width = first;
          logical_height = second;
        } else if (std::strcmp(key, "size") == 0) {
          result.width = first;
          result.height = second;
        }
      }
    }
    dbus_message_iter_next(&props);
  }
  if (logical_width > 0 && logical_height > 0) {
    result.width = logical_width;
    result.height = logical_height;
  } else if (has_position && result.width > 0 && result.height > 0) {
    result.absolute_scale = MutterAbsoluteScale(connection, session, x, y);
  }
  return result;
}

#if defined(CROSSDESK_HAS_WAYLAND_CAPTURER) && CROSSDESK_HAS_WAYLAND_CAPTURER
std::mutex& ClosedWatchMutex() {
  static std::mutex mutex;
  return mutex;
}

std::vector<WaylandPortalClosedWatch*>& ActiveClosedWatches() {
  static std::vector<WaylandPortalClosedWatch*> watches;
  return watches;
}
#endif

struct WaylandPortalClosedWatch::Filter {
  static DBusHandlerResult OnSignal(DBusConnection*, DBusMessage* message, void* data) {
    auto& watch = *static_cast<WaylandPortalClosedWatch*>(data);
    if (!watch.session_.empty() &&
        dbus_message_is_signal(message, kPortalSessionInterface, "Closed") &&
        dbus_message_has_path(message, watch.session_.c_str())) {
      watch.closed_ = true;
      return DBUS_HANDLER_RESULT_HANDLED;
    }
    return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
  }
};

void WaylandPortalClosedWatch::Detach() {
  if (!match_rule_.empty() && connection_) {
    dbus_connection_remove_filter(connection_, Filter::OnSignal, this);
    dbus_bus_remove_match(connection_, match_rule_.c_str(), nullptr);
    match_rule_.clear();
  }
}

void WaylandPortalClosedWatch::Attach(const std::string& session) {
  Detach();
  session_ = session;
  closed_.store(false);
  if (!connection_ || session_.empty()) return;
  const auto rule = "type='signal',sender='org.freedesktop.portal.Desktop',"
                    "interface='org.freedesktop.portal.Session',member='Closed',path='" + session_ + "'";
  DBusError error = DBUS_ERROR_INIT;
  dbus_bus_add_match(connection_, rule.c_str(), &error);
  if (dbus_error_is_set(&error)) {
    LogCloseDbusError("dbus_bus_add_match(Session.Closed)", &error);
    dbus_error_free(&error);
    return;
  }
  match_rule_ = rule;
  if (!dbus_connection_add_filter(connection_, Filter::OnSignal, this, nullptr)) {
    dbus_bus_remove_match(connection_, rule.c_str(), nullptr);
    match_rule_.clear();
  }
}

WaylandPortalClosedWatch::WaylandPortalClosedWatch(DBusConnection* connection,
                                                   const std::string& session)
    : connection_(connection) {
  Attach(session);
  std::lock_guard<std::mutex> lock(ClosedWatchMutex());
  ActiveClosedWatches().push_back(this);
}

WaylandPortalClosedWatch::~WaylandPortalClosedWatch() {
  {
    std::lock_guard<std::mutex> lock(ClosedWatchMutex());
    auto& watches = ActiveClosedWatches();
    watches.erase(std::remove(watches.begin(), watches.end(), this),
                  watches.end());
  }
  Detach();
}

void RebindWaylandPortalClosedWatch(DBusConnection* connection,
                                    const std::string& old_session,
                                    const std::string& new_session) {
  if (!connection) return;
  std::vector<WaylandPortalClosedWatch*> matching;
  {
    std::lock_guard<std::mutex> lock(ClosedWatchMutex());
    for (WaylandPortalClosedWatch* watch : ActiveClosedWatches()) {
      if (watch && watch->connection_ == connection &&
          watch->session_ == old_session) {
        matching.push_back(watch);
      }
    }
  }
  for (WaylandPortalClosedWatch* watch : matching) {
    watch->Attach(new_session);
  }
}

bool WaylandPortalClosedWatch::Poll(int timeout_ms) {
  if (match_rule_.empty() || closed_) return true;
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  do {
    if (!dbus_connection_read_write(connection_, timeout_ms)) return true;
    while (dbus_connection_dispatch(connection_) == DBUS_DISPATCH_DATA_REMAINS) {}
    if (closed_) return true;
    timeout_ms = static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(
        deadline - std::chrono::steady_clock::now()).count());
  } while (timeout_ms > 0);
  return false;
}
#endif

std::optional<uint32_t> AvailableWaylandDeviceTypes(DBusConnection* connection) {
  std::optional<uint32_t> devices;
#if defined(CROSSDESK_HAS_WAYLAND_CAPTURER) && CROSSDESK_HAS_WAYLAND_CAPTURER
  auto* request = dbus_message_new_method_call(kPortalBusName, "/org/freedesktop/portal/desktop",
      "org.freedesktop.DBus.Properties", "Get");
  if (!request) return devices;
  const char* interface = "org.freedesktop.portal.RemoteDesktop";
  const char* name = "AvailableDeviceTypes";
  dbus_message_append_args(request, DBUS_TYPE_STRING, &interface, DBUS_TYPE_STRING, &name, DBUS_TYPE_INVALID);
  auto* reply = dbus_connection_send_with_reply_and_block(connection, request, 1000, nullptr);
  dbus_message_unref(request);
  if (reply) {
    DBusMessageIter iter{}, value{};
    if (dbus_message_iter_init(reply, &iter) && dbus_message_iter_get_arg_type(&iter) == DBUS_TYPE_VARIANT) {
      dbus_message_iter_recurse(&iter, &value);
      if (dbus_message_iter_get_arg_type(&value) == DBUS_TYPE_UINT32) {
        uint32_t available = 0;
        dbus_message_iter_get_basic(&value, &available);
        devices = available;
      }
    }
    dbus_message_unref(reply);
  }
#else
  (void)connection;
#endif
  return devices;
}

uint32_t WaylandPointerDeviceTypes(DBusConnection* connection) {
  // Preserve pointer-only requests on older portals and add touch when supported.
  return 2u | (AvailableWaylandDeviceTypes(connection).value_or(0) & 4u);
}

uint32_t WaylandRemoteDesktopDeviceTypes(DBusConnection* connection) {
  // Request keyboard alongside pointer (and touch when supported) so the
  // screen capturer and input controllers share a single portal session.
  const auto available = AvailableWaylandDeviceTypes(connection);
  const uint32_t keyboard = available ? (*available & 1u) : 1u;
  const uint32_t touch = available ? (*available & 4u) : 0u;
  return 2u | keyboard | touch;
}

int ConnectWaylandPortalToEIS(DBusConnection* connection,
                              const std::string& session_handle) {
#if defined(CROSSDESK_HAS_WAYLAND_CAPTURER) && CROSSDESK_HAS_WAYLAND_CAPTURER
  if (!connection || session_handle.empty()) {
    return -1;
  }

  DBusMessage* message = dbus_message_new_method_call(
      kPortalBusName, "/org/freedesktop/portal/desktop",
      "org.freedesktop.portal.RemoteDesktop", "ConnectToEIS");
  if (!message) {
    return -1;
  }

  DBusMessageIter iter;
  DBusMessageIter options;
  const char* session_cstr = session_handle.c_str();
  dbus_message_iter_init_append(message, &iter);
  dbus_message_iter_append_basic(&iter, DBUS_TYPE_OBJECT_PATH, &session_cstr);
  dbus_message_iter_open_container(&iter, DBUS_TYPE_ARRAY, "{sv}", &options);
  dbus_message_iter_close_container(&iter, &options);

  DBusError error;
  dbus_error_init(&error);
  DBusMessage* reply = dbus_connection_send_with_reply_and_block(
      connection, message, 2000, &error);
  dbus_message_unref(message);
  if (!reply) {
    if (dbus_error_is_set(&error)) {
      LOG_INFO("RemoteDesktop.ConnectToEIS unavailable ({}): {}",
               error.name ? error.name : "unknown",
               error.message ? error.message : "unknown");
      dbus_error_free(&error);
    }
    return -1;
  }

  int eis_fd = -1;
  DBusMessageIter reply_iter;
  if (dbus_message_iter_init(reply, &reply_iter) &&
      dbus_message_iter_get_arg_type(&reply_iter) == DBUS_TYPE_UNIX_FD) {
    dbus_message_iter_get_basic(&reply_iter, &eis_fd);
  }
  dbus_message_unref(reply);
  return eis_fd;
#else
  (void)connection;
  (void)session_handle;
  return -1;
#endif
}

std::shared_ptr<WaylandEiClient> TryCreateWaylandEiClientForPortalSession(
    DBusConnection* connection, const std::string& session_handle,
    uint32_t requested_caps, WaylandEiConnectStatus* status_out) {
  auto set_status = [status_out](WaylandEiConnectStatus status) {
    if (status_out) *status_out = status;
  };
  if (!connection || session_handle.empty() || requested_caps == 0u) {
    set_status(WaylandEiConnectStatus::kNotAttempted);
    return nullptr;
  }
  // Never call ConnectToEIS unless explicitly opted in via
  // CROSSDESK_ENABLE_LIBEI=1 and libei.so.1 is available; calling ConnectToEIS
  // switches the portal session out of legacy D-Bus RPC mode and disables
  // D-Bus NotifyKeyboardKeysym (needed for full CJK/Unicode text input).
  if (!WaylandEiClient::IsOptInEnabled() ||
      !WaylandEiClient::IsRuntimeAvailable()) {
    set_status(WaylandEiConnectStatus::kNotAttempted);
    return nullptr;
  }

  const int eis_fd = ConnectWaylandPortalToEIS(connection, session_handle);
  if (eis_fd < 0) {
    set_status(WaylandEiConnectStatus::kPortalUnsupported);
    return nullptr;
  }

  auto client = std::make_shared<WaylandEiClient>();
  if (!client->ConnectFd(eis_fd, requested_caps)) {
    LOG_WARN(
        "libei EIS handshake failed after RemoteDesktop.ConnectToEIS; "
        "portal session can no longer use D-Bus Notify* and must be recreated "
        "without EIS");
    set_status(WaylandEiConnectStatus::kHandshakeFailed);
    return nullptr;
  }

  LOG_INFO("Wayland RemoteDesktop input connected via libei (EIS)");
  set_status(WaylandEiConnectStatus::kConnected);
  return client;
}

bool PublishSharedWaylandPortalSession(
    const SharedWaylandPortalSessionInfo& info) {
  if (!info.connection || info.session_handle.empty() || info.stream.id == 0) {
    return false;
  }

  std::lock_guard<std::mutex> lock(SharedSessionMutex());
  auto& sessions = SharedSessions();
  auto& active_handle = ActiveSharedSessionHandle();
  if (!active_handle.empty() && active_handle != info.session_handle) {
    auto prev = sessions.find(active_handle);
    if (prev != sessions.end()) {
      prev->second.retired = true;
    }
  }

  auto it = sessions.find(info.session_handle);
  if (it != sessions.end()) {
    it->second.info = info;
    it->second.retired = false;
    if (it->second.refs <= 0) {
      it->second.refs = 1;
    }
  } else {
    sessions.emplace(info.session_handle, SharedSessionEntry{info, 1, false});
  }
  active_handle = info.session_handle;
  return true;
}

bool AcquireSharedWaylandPortalSession(bool require_pointer,
                                       SharedWaylandPortalSessionInfo* out) {
  if (!out) {
    return false;
  }

  std::lock_guard<std::mutex> lock(SharedSessionMutex());
  const auto& active_handle = ActiveSharedSessionHandle();
  if (active_handle.empty()) {
    return false;
  }

  auto& sessions = SharedSessions();
  auto it = sessions.find(active_handle);
  if (it == sessions.end() || it->second.retired) {
    return false;
  }

  if (require_pointer && !it->second.info.pointer_granted) {
    return false;
  }

  ++it->second.refs;
  *out = it->second.info;
  return true;
}

bool AcquireSharedWaylandPortalSessionForKeyboard(
    SharedWaylandPortalSessionInfo* out) {
  if (!out) {
    return false;
  }

  std::lock_guard<std::mutex> lock(SharedSessionMutex());
  const auto& active_handle = ActiveSharedSessionHandle();
  if (active_handle.empty()) {
    return false;
  }

  auto& sessions = SharedSessions();
  auto it = sessions.find(active_handle);
  if (it == sessions.end() || it->second.retired ||
      !it->second.info.keyboard_granted) {
    return false;
  }

  ++it->second.refs;
  *out = it->second.info;
  return true;
}

bool IsSharedWaylandPortalSessionActive(const std::string& session_handle) {
  if (session_handle.empty()) {
    return false;
  }

  std::lock_guard<std::mutex> lock(SharedSessionMutex());
  if (ActiveSharedSessionHandle() != session_handle) {
    return false;
  }
  const auto& sessions = SharedSessions();
  const auto it = sessions.find(session_handle);
  return it != sessions.end() && !it->second.retired;
}

bool ReleaseSharedWaylandPortalSession(DBusConnection** connection_out,
                                       std::string* session_handle_out) {
  return ReleaseSharedWaylandPortalSession(std::string{}, false, connection_out,
                                           session_handle_out);
}

bool ReleaseSharedWaylandPortalSession(const std::string& session_handle,
                                       bool retire,
                                       DBusConnection** connection_out,
                                       std::string* session_handle_out) {
  if (connection_out) {
    *connection_out = nullptr;
  }
  if (session_handle_out) {
    session_handle_out->clear();
  }

  std::shared_ptr<WaylandEiClient> retired_ei_client;
  {
    std::lock_guard<std::mutex> lock(SharedSessionMutex());
    auto& sessions = SharedSessions();
    auto& active_handle = ActiveSharedSessionHandle();
    auto it = sessions.end();
    if (!session_handle.empty()) {
      it = sessions.find(session_handle);
    } else if (!active_handle.empty()) {
      it = sessions.find(active_handle);
    } else if (sessions.size() == 1) {
      it = sessions.begin();
    }
    if (it == sessions.end()) {
      return false;
    }

    if (retire) {
      it->second.retired = true;
      if (active_handle == it->first) {
        active_handle.clear();
      }
    }

    if (it->second.refs > 0) {
      --it->second.refs;
    }

    if (it->second.refs > 0) {
      return true;
    }

    if (connection_out) {
      *connection_out = it->second.info.connection;
    }
    if (session_handle_out) {
      *session_handle_out = it->second.info.session_handle;
    }
    retired_ei_client = std::move(it->second.info.ei_client);

    if (active_handle == it->first) {
      active_handle.clear();
    }
    sessions.erase(it);
  }
  if (retired_ei_client) {
    retired_ei_client->Disconnect();
  }
  return true;
}

void CloseWaylandPortalSessionOnly(DBusConnection* connection,
                                   const std::string& session_handle,
                                   const char* close_action) {
#if defined(CROSSDESK_HAS_WAYLAND_CAPTURER) && CROSSDESK_HAS_WAYLAND_CAPTURER
  if (!connection || session_handle.empty()) {
    return;
  }

  WaylandPortalClosedWatch closed(connection, session_handle);
  DBusMessage* message = dbus_message_new_method_call(
      kPortalBusName, session_handle.c_str(), kPortalSessionInterface, "Close");
  if (message) {
    DBusError error;
    dbus_error_init(&error);
    DBusMessage* reply = dbus_connection_send_with_reply_and_block(
        connection, message, 1000, &error);
    if (!reply && dbus_error_is_set(&error)) {
      LogCloseDbusError(close_action, &error);
      dbus_error_free(&error);
    }
    if (reply) {
      dbus_message_unref(reply);
    }
    dbus_message_unref(message);
  }

  if (!closed.Poll(kPortalCloseWaitMs))
    LOG_WARN("Timed out waiting for portal session to close: {}",
             session_handle);
#else
  (void)connection;
  (void)session_handle;
  (void)close_action;
#endif
}

void CloseWaylandPortalSessionAndConnection(DBusConnection* connection,
                                            const std::string& session_handle,
                                            const char* close_action) {
#if defined(CROSSDESK_HAS_WAYLAND_CAPTURER) && CROSSDESK_HAS_WAYLAND_CAPTURER
  if (!connection) {
    return;
  }

  CloseWaylandPortalSessionOnly(connection, session_handle, close_action);

  dbus_connection_close(connection);
  dbus_connection_unref(connection);
#else
  (void)connection;
  (void)session_handle;
  (void)close_action;
#endif
}

}  // namespace crossdesk
