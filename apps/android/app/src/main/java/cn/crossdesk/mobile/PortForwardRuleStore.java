package cn.crossdesk.mobile;

import android.content.Context;
import android.content.SharedPreferences;
import org.json.JSONArray;
import org.json.JSONException;
import org.json.JSONObject;
import java.util.ArrayList;
import java.util.List;
import java.util.Locale;
import java.util.UUID;

/** Per-device persisted TCP port-forwarding rules stored in private SharedPreferences. */
final class PortForwardRuleStore {
    static final String BIND_HOST = "127.0.0.1";
    static final int MAX_RULES_PER_DEVICE = 32;
    static final int MAX_ID_LENGTH = 64;
    static final int MAX_LABEL_LENGTH = 64;
    static final int MAX_REMOTE_HOST_LENGTH = 253;
    static final int MAX_SSH_USER_LENGTH = 64;

    static final class Rule {
        final String id;
        final String label;
        final int localPort;
        final String remoteHost;
        final int remotePort;
        final String sshUser;
        final boolean autoStart;

        Rule(String id, String label, int localPort, String remoteHost,
             int remotePort, String sshUser, boolean autoStart) {
            this.id = id == null ? "" : id.trim();
            this.label = label == null ? "" : label.trim();
            this.localPort = localPort;
            String normalizedHost = remoteHost == null ? "" : remoteHost.trim();
            this.remoteHost = normalizedHost.isEmpty() ? BIND_HOST : normalizedHost;
            this.remotePort = remotePort;
            this.sshUser = sshUser == null ? "" : sshUser.trim();
            this.autoStart = autoStart;
        }

        boolean isValid() {
            return isValidRuleId(id)
                    && isValidLabel(label)
                    && isValidLocalPort(localPort)
                    && isValidRemoteHost(remoteHost)
                    && isValidRemotePort(remotePort)
                    && isValidSshUser(sshUser);
        }

        JSONObject toJson() throws JSONException {
            return new JSONObject()
                    .put("id", id)
                    .put("label", label)
                    .put("bind_host", BIND_HOST)
                    .put("local_port", localPort)
                    .put("remote_host", remoteHost)
                    .put("remote_port", remotePort)
                    .put("ssh_user", sshUser)
                    .put("auto_start", autoStart);
        }

        static Rule fromJson(JSONObject object) {
            if (object == null) return null;
            Rule rule = new Rule(
                    object.optString("id", ""),
                    object.optString("label", ""),
                    object.optInt("local_port", -1),
                    object.optString("remote_host", BIND_HOST),
                    object.optInt("remote_port", -1),
                    object.optString("ssh_user", ""),
                    object.optBoolean("auto_start", false));
            return rule.isValid() ? rule : null;
        }
    }

    private final SharedPreferences preferences;

    PortForwardRuleStore(Context context) {
        preferences = context.getApplicationContext()
                .getSharedPreferences("port-forwarding-v1", Context.MODE_PRIVATE);
    }

    private static String deviceKey(String server, String deviceId) {
        String normalizedServer = server == null ? "" : server.toLowerCase(Locale.ROOT);
        String normalizedId = deviceId == null ? "" : deviceId;
        return "rules:" + RecentConnections.storageKey(normalizedServer, normalizedId);
    }

    static String generateRuleId() {
        return "pf-" + System.currentTimeMillis() + "-"
                + UUID.randomUUID().toString().substring(0, 8);
    }

    static boolean isValidRuleId(String id) {
        if (id == null || id.isEmpty() || id.length() > MAX_ID_LENGTH) return false;
        for (int i = 0; i < id.length(); i++) {
            char ch = id.charAt(i);
            boolean ok = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z')
                    || (ch >= '0' && ch <= '9') || ch == '.' || ch == '_' || ch == '-';
            if (!ok) return false;
        }
        return true;
    }

    static boolean isValidLabel(String label) {
        if (label == null) return true;
        if (label.length() > MAX_LABEL_LENGTH) return false;
        for (int i = 0; i < label.length(); i++) {
            char ch = label.charAt(i);
            if (ch < 0x20 || ch == 0x7F) return false;
        }
        return true;
    }

    static boolean isValidLocalPort(int port) {
        return port >= 0 && port <= 65535;
    }

    static boolean isValidRemotePort(int port) {
        return port >= 1 && port <= 65535;
    }

    static int parsePort(String text, boolean allowZero) {
        String trimmed = text == null ? "" : text.trim();
        if (trimmed.isEmpty()) return allowZero ? 0 : -1;
        if (trimmed.length() > 5) return -1;
        int value = 0;
        for (int i = 0; i < trimmed.length(); i++) {
            char ch = trimmed.charAt(i);
            if (ch < '0' || ch > '9') return -1;
            value = value * 10 + (ch - '0');
        }
        int min = allowZero ? 0 : 1;
        return value >= min && value <= 65535 ? value : -1;
    }

    static boolean isValidSshUser(String user) {
        if (user == null || user.isEmpty()) return true;
        if (user.length() > MAX_SSH_USER_LENGTH || user.charAt(0) == '-') return false;
        for (int i = 0; i < user.length(); i++) {
            char ch = user.charAt(i);
            boolean ok = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z')
                    || (ch >= '0' && ch <= '9') || ch == '.' || ch == '_' || ch == '-';
            if (!ok) return false;
        }
        return true;
    }

    static boolean isLoopbackHost(String host) {
        if (host == null) return false;
        String value = host.trim().toLowerCase(Locale.ROOT);
        return value.equals("127.0.0.1") || value.equals("::1")
                || value.equals("[::1]") || value.equals("localhost")
                || value.equals("localhost.");
    }

    static boolean isValidRemoteHost(String host) {
        if (host == null) return false;
        String value = host.trim();
        if (value.isEmpty() || value.length() > MAX_REMOTE_HOST_LENGTH) return false;
        for (int i = 0; i < value.length(); i++) {
            char ch = value.charAt(i);
            if (ch <= 0x20 || ch >= 0x7F || ch == '/' || ch == '\\'
                    || ch == '?' || ch == '#' || ch == '@') {
                return false;
            }
        }
        if (value.indexOf(':') >= 0) {
            String inner = value;
            if (inner.startsWith("[") || inner.endsWith("]")) {
                if (!inner.startsWith("[") || !inner.endsWith("]") || inner.length() < 4) return false;
                inner = inner.substring(1, inner.length() - 1);
            }
            if (inner.length() < 2 || inner.length() > 45) return false;
            for (int i = 0; i < inner.length(); i++) {
                char ch = inner.charAt(i);
                boolean hex = (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f')
                        || (ch >= 'A' && ch <= 'F') || ch == ':' || ch == '.';
                if (!hex) return false;
            }
            return true;
        }
        if (value.endsWith(".")) {
            value = value.substring(0, value.length() - 1);
            if (value.isEmpty()) return false;
        }
        if (value.startsWith(".") || value.contains("..")) return false;
        String[] labels = value.split("\\.", -1);
        for (String label : labels) {
            if (label.isEmpty() || label.length() > 63
                    || label.startsWith("-") || label.endsWith("-")) {
                return false;
            }
            for (int i = 0; i < label.length(); i++) {
                char ch = label.charAt(i);
                boolean ok = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z')
                        || (ch >= '0' && ch <= '9') || ch == '-';
                if (!ok) return false;
            }
        }
        return true;
    }

    static boolean isSshRule(int remotePort, String sshUser) {
        return remotePort == 22 || (sshUser != null && !sshUser.trim().isEmpty());
    }

    static String browserScheme(int remotePort) {
        if (remotePort == 443 || remotePort == 8443) return "https";
        if (remotePort == 80 || remotePort == 8080) return "http";
        return "";
    }

    static String buildAddress(int port) {
        return isValidRemotePort(port) ? BIND_HOST + ":" + port : "";
    }

    static String buildSshCommand(int port, String sshUser) {
        String user = sshUser == null ? "" : sshUser.trim();
        if (!isValidRemotePort(port) || !isValidSshUser(user)) return "";
        String target = user.isEmpty() ? BIND_HOST : user + "@" + BIND_HOST;
        return "ssh -p " + port + " " + target;
    }

    static String buildSshUri(int port, String sshUser) {
        String user = sshUser == null ? "" : sshUser.trim();
        if (!isValidRemotePort(port) || !isValidSshUser(user)) return "";
        String prefix = user.isEmpty() ? "" : user + "@";
        return "ssh://" + prefix + BIND_HOST + ":" + port;
    }

    List<Rule> list(String server, String deviceId) {
        List<Rule> result = new ArrayList<>();
        if (server == null || server.isEmpty() || deviceId == null || deviceId.isEmpty()) {
            return result;
        }
        String raw = preferences.getString(deviceKey(server, deviceId), "[]");
        try {
            JSONArray array = new JSONArray(raw);
            for (int i = 0; i < array.length() && result.size() < MAX_RULES_PER_DEVICE; i++) {
                Rule parsed = Rule.fromJson(array.optJSONObject(i));
                if (parsed != null) result.add(parsed);
            }
        } catch (JSONException ignored) {
        }
        return result;
    }

    Rule find(String server, String deviceId, String ruleId) {
        if (ruleId == null || ruleId.isEmpty()) return null;
        for (Rule rule : list(server, deviceId)) {
            if (ruleId.equals(rule.id)) return rule;
        }
        return null;
    }

    boolean upsert(String server, String deviceId, Rule rule) {
        if (server == null || server.isEmpty() || deviceId == null || deviceId.isEmpty()
                || rule == null || !rule.isValid()) {
            return false;
        }
        List<Rule> existing = list(server, deviceId);
        int replaceIndex = -1;
        for (int i = 0; i < existing.size(); i++) {
            if (rule.id.equals(existing.get(i).id)) {
                replaceIndex = i;
                break;
            }
        }
        if (replaceIndex >= 0) {
            existing.set(replaceIndex, rule);
        } else {
            if (existing.size() >= MAX_RULES_PER_DEVICE) return false;
            existing.add(rule);
        }
        return saveList(server, deviceId, existing);
    }

    boolean remove(String server, String deviceId, String ruleId) {
        if (server == null || server.isEmpty() || deviceId == null || deviceId.isEmpty()
                || ruleId == null || ruleId.isEmpty()) {
            return false;
        }
        List<Rule> existing = list(server, deviceId);
        boolean removed = existing.removeIf(item -> ruleId.equals(item.id));
        if (!removed) return false;
        return saveList(server, deviceId, existing);
    }

    void removeDevice(String server, String deviceId) {
        if (server == null || server.isEmpty() || deviceId == null || deviceId.isEmpty()) return;
        preferences.edit().remove(deviceKey(server, deviceId)).apply();
    }

    private boolean saveList(String server, String deviceId, List<Rule> rules) {
        JSONArray array = new JSONArray();
        try {
            for (Rule item : rules) array.put(item.toJson());
        } catch (JSONException error) {
            return false;
        }
        return preferences.edit().putString(deviceKey(server, deviceId), array.toString()).commit();
    }
}
