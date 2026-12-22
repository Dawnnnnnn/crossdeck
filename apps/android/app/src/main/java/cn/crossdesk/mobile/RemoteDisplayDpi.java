package cn.crossdesk.mobile;

import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.Collections;
import java.util.HashMap;
import java.util.List;
import java.util.Map;
import org.json.JSONArray;
import org.json.JSONObject;

/** Host-confirmed Windows DPI scaling per display; all access belongs to the main thread. */
final class RemoteDisplayDpi {
    static final long REQUEST_TIMEOUT_MS = 10_000L;
    private static final int MIN_SCALE = 100;
    private static final int MAX_SCALE = 300;
    private static final int MAX_OBSERVED_SCALE = 500;
    private static final int MAX_SCALES = 16;

    static final class Entry {
        final int displayId;
        String displayKey = "";
        boolean supported;
        int currentDpiPercent;
        int recommendedDpiPercent;
        final List<Integer> supportedScales = new ArrayList<>();
        long pendingRequestId;
        long pendingRequestedAt;
        boolean pendingIsSet;
        boolean failed;
        String reason = "";
        boolean received;

        Entry(int displayId) {
            this.displayId = displayId;
        }

        boolean isPending() {
            return pendingRequestId != 0;
        }

        boolean hasChoices() {
            return supported && !supportedScales.isEmpty();
        }
    }

    static final class Request {
        final int displayId;
        final String displayKey;
        final int dpiPercent;
        final long id;
        final boolean isSet;

        Request(int displayId, String displayKey, int dpiPercent, long id, boolean isSet) {
            this.displayId = displayId;
            this.displayKey = displayKey;
            this.dpiPercent = dpiPercent;
            this.id = id;
            this.isSet = isSet;
        }
    }

    private boolean hostSupported;
    private final Map<Integer, Entry> entries = new HashMap<>();
    private long nextRequestId;

    boolean isHostSupported() {
        return hostSupported;
    }

    Entry entry(int displayId) {
        return entries.get(displayId);
    }

    void reset() {
        hostSupported = false;
        entries.clear();
        nextRequestId = 0;
    }

    boolean needsQuery(int displayId) {
        if (!hostSupported || displayId < 0 || displayId >= 32) return false;
        return !entries.containsKey(displayId);
    }

    private long allocateRequestId() {
        nextRequestId = (nextRequestId + 1) & 0xffffffffL;
        if (nextRequestId == 0) nextRequestId = 1;
        return nextRequestId;
    }

    Request beginQuery(int displayId, String displayKey, long now) {
        if (!hostSupported || displayId < 0 || displayId >= 32) return null;
        Entry entry = entries.computeIfAbsent(displayId, Entry::new);
        if (entry.pendingRequestId != 0) return null;
        String safeKey = sanitizeKey(displayKey);
        long id = allocateRequestId();
        entry.displayKey = safeKey;
        entry.pendingRequestId = id;
        entry.pendingRequestedAt = now;
        entry.pendingIsSet = false;
        entry.failed = false;
        entry.reason = "";
        return new Request(displayId, safeKey, 0, id, false);
    }

    Request beginSet(int displayId, int dpiPercent, long now) {
        if (!hostSupported || dpiPercent < MIN_SCALE || dpiPercent > MAX_SCALE) return null;
        Entry entry = entries.get(displayId);
        if (entry == null || !entry.hasChoices() || entry.pendingRequestId != 0) return null;
        if (!entry.supportedScales.contains(dpiPercent) || dpiPercent == entry.currentDpiPercent) {
            return null;
        }
        long id = allocateRequestId();
        entry.pendingRequestId = id;
        entry.pendingRequestedAt = now;
        entry.pendingIsSet = true;
        entry.failed = false;
        entry.reason = "";
        return new Request(displayId, entry.displayKey, dpiPercent, id, true);
    }

    boolean receive(JSONObject message) {
        if (message == null) return false;
        int type = message.optInt("type", -1);
        if (type == 3) {
            JSONObject info = message.optJSONObject("host_info");
            boolean nextSupported = info != null && info.optBoolean("supports_remote_dpi", false);
            if (nextSupported == hostSupported) return false;
            hostSupported = nextSupported;
            if (!hostSupported) entries.clear();
            return true;
        }
        if (type != 29) return false;
        JSONObject status = message.optJSONObject("display_dpi_status");
        if (status == null) return false;
        int displayId = status.optInt("display_id", -1);
        if (displayId < 0 || displayId >= 32) return false;
        Object rawKey = status.opt("display_key");
        if (!(rawKey instanceof String)) return false;
        String displayKey = sanitizeKey((String) rawKey);
        if (displayKey == null) return false;

        Entry entry = entries.computeIfAbsent(displayId, Entry::new);
        entry.displayKey = displayKey;
        entry.supported = status.optBoolean("supported", false);

        int current = status.optInt("current_dpi_percent", 0);
        if (current == 0 || (current >= MIN_SCALE && current <= MAX_OBSERVED_SCALE)) {
            entry.currentDpiPercent = current;
        }
        int recommended = status.optInt("recommended_dpi_percent", 0);
        if (recommended == 0 || (recommended >= MIN_SCALE && recommended <= MAX_OBSERVED_SCALE)) {
            entry.recommendedDpiPercent = recommended;
        }

        entry.supportedScales.clear();
        JSONArray scales = status.optJSONArray("supported_dpi_scales");
        if (scales != null) {
            int limit = Math.min(scales.length(), MAX_SCALES);
            for (int i = 0; i < limit; i++) {
                int scale = scales.optInt(i, -1);
                if (scale >= MIN_SCALE && scale <= MAX_SCALE && !entry.supportedScales.contains(scale)) {
                    entry.supportedScales.add(scale);
                }
            }
            Collections.sort(entry.supportedScales);
        }

        long reqId = status.optLong("request_id", 0);
        boolean failed = status.optBoolean("failed", false);
        boolean accepted = status.optBoolean("accepted", false);
        String reason = status.optString("reason", "");
        entry.received = true;

        if (entry.pendingRequestId != 0) {
            if (reqId == 0 || reqId == entry.pendingRequestId) {
                boolean wasSet = entry.pendingIsSet;
                entry.pendingRequestId = 0;
                entry.pendingRequestedAt = 0;
                entry.pendingIsSet = false;
                entry.failed = failed || (wasSet && !accepted);
                entry.reason = entry.failed ? reason : "";
            }
        } else if (failed) {
            entry.failed = true;
            entry.reason = reason;
        } else {
            entry.failed = false;
            entry.reason = "";
        }
        return true;
    }

    boolean expire(long requestId) {
        if (requestId <= 0) return false;
        boolean changed = false;
        for (Entry entry : entries.values()) {
            if (entry.pendingRequestId == requestId) {
                entry.pendingRequestId = 0;
                entry.pendingRequestedAt = 0;
                boolean wasSet = entry.pendingIsSet;
                entry.pendingIsSet = false;
                if (wasSet) {
                    entry.failed = true;
                    entry.reason = "timeout";
                }
                changed = true;
            }
        }
        return changed;
    }

    boolean tick(long now) {
        boolean changed = false;
        for (Entry entry : entries.values()) {
            if (entry.pendingRequestId != 0 && now - entry.pendingRequestedAt >= REQUEST_TIMEOUT_MS) {
                entry.pendingRequestId = 0;
                entry.pendingRequestedAt = 0;
                boolean wasSet = entry.pendingIsSet;
                entry.pendingIsSet = false;
                if (wasSet) {
                    entry.failed = true;
                    entry.reason = "timeout";
                }
                changed = true;
            }
        }
        return changed;
    }

    static String scaleLabel(int scale, int recommended) {
        String text = scale + "%";
        return scale == recommended ? L10n.format("{0}（推荐）", text) : text;
    }

    String currentLabel(int displayId) {
        Entry entry = entries.get(displayId);
        if (entry == null || !entry.hasChoices()) return L10n.tr("设备不支持");
        if (entry.currentDpiPercent <= 0) return "—";
        return scaleLabel(entry.currentDpiPercent, entry.recommendedDpiPercent);
    }

    String feedback(int displayId) {
        Entry entry = entries.get(displayId);
        if (entry == null) return "";
        if (entry.pendingRequestId != 0 && entry.pendingIsSet) {
            return L10n.tr("正在应用缩放比例…");
        }
        if (!entry.failed) return "";
        if ("desktop_inactive".equals(entry.reason)) {
            return L10n.tr("远端处于锁屏或非活动桌面，无法修改缩放比例。");
        }
        if ("custom_dpi_active".equals(entry.reason)) {
            return L10n.tr("远端已启用自定义缩放，无法自动调节。");
        }
        return L10n.tr("切换缩放比例失败，请重试。");
    }

    private static String sanitizeKey(String value) {
        if (value == null) return "";
        if (value.indexOf('\0') >= 0 || value.getBytes(StandardCharsets.UTF_8).length > 1024) {
            return null;
        }
        return value;
    }
}
