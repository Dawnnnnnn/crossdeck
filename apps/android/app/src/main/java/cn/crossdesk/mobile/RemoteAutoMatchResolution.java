package cn.crossdesk.mobile;

import org.json.JSONObject;

/** Host-confirmed auto-match resolution & virtual display state; main-thread owned. */
final class RemoteAutoMatchResolution {
    static final String PREF_ENABLED = "autoMatchResolution";
    static final int MODE_OFF = 0;
    static final int MODE_PHYSICAL = 1;
    static final int MODE_VIRTUAL_DISPLAY = 2;
    static final int MODE_UNCHANGED = 3;
    static final long REQUEST_TIMEOUT_MS = 10_000L;

    boolean hostInfoReceived;
    boolean supported;
    boolean enabled;
    boolean pending;
    boolean active;
    int mode = MODE_OFF;
    int appliedWidth;
    int appliedHeight;
    boolean failed;
    String reason = "";
    boolean initialSent;
    long requestId;
    long requestedAt;

    void reset(boolean defaultEnabled) {
        hostInfoReceived = false;
        supported = false;
        enabled = defaultEnabled;
        pending = false;
        active = false;
        mode = MODE_OFF;
        appliedWidth = 0;
        appliedHeight = 0;
        failed = false;
        reason = "";
        initialSent = false;
        requestId = 0;
        requestedAt = 0;
    }

    long begin(boolean nextEnabled, long nowMs) {
        enabled = nextEnabled;
        initialSent = true;
        failed = false;
        reason = "";
        if (!supported) {
            pending = false;
            active = false;
            mode = MODE_OFF;
            return -1;
        }
        requestId = (requestId + 1) & 0xffffffffL;
        if (requestId == 0) requestId = 1;
        pending = true;
        requestedAt = nowMs;
        if (!nextEnabled) {
            active = false;
            mode = MODE_OFF;
        }
        return requestId;
    }

    boolean receive(JSONObject message) {
        if (message == null) return false;
        int type = message.optInt("type", -1);
        if (type == 3) {
            JSONObject info = message.optJSONObject("host_info");
            if (info == null) return false;
            hostInfoReceived = true;
            supported = info.optBoolean("supports_auto_match_resolution", false);
            if (!supported) {
                pending = false;
                active = false;
                mode = MODE_OFF;
            }
            return true;
        }
        if (type != 27) return false;
        JSONObject status = message.optJSONObject("auto_match_resolution_status");
        if (status == null) return false;
        long reqId = status.optLong("request_id", 0);
        if (pending && reqId != 0 && reqId != requestId) return false;
        supported = status.optBoolean("supported", supported);
        active = status.optBoolean("active", false);
        mode = status.optInt("mode", MODE_OFF);
        appliedWidth = Math.max(0, status.optInt("applied_width", 0));
        appliedHeight = Math.max(0, status.optInt("applied_height", 0));
        failed = status.optBoolean("failed", false);
        reason = status.optString("reason", "");
        pending = false;
        requestedAt = 0;
        return true;
    }

    boolean expire(long id) {
        if (!pending || (id > 0 && id != requestId)) return false;
        pending = false;
        requestedAt = 0;
        failed = true;
        reason = "timeout";
        return true;
    }

    boolean tick(long nowMs) {
        if (pending && nowMs - requestedAt >= REQUEST_TIMEOUT_MS) {
            return expire(requestId);
        }
        return false;
    }

    boolean shouldSendInitial() {
        return hostInfoReceived && supported && enabled && !initialSent && !pending;
    }

    static int[] sanitizeViewport(int width, int height) {
        if (width <= 0 || height <= 0) return null;
        int clampedW = Math.max(320, Math.min(8192, width)) & ~1;
        int clampedH = Math.max(240, Math.min(8192, height)) & ~1;
        return clampedW >= 320 && clampedH >= 240 ? new int[]{clampedW, clampedH} : null;
    }

    String feedback() {
        if (hostInfoReceived && !supported) {
            return L10n.tr("当前被控端版本不支持自动匹配分辨率。");
        }
        if (pending) {
            return L10n.tr("等待电脑端确认…");
        }
        if (failed) {
            return L10n.tr("未能切换到本机分辨率，已保留当前分辨率。");
        }
        if (active && mode == MODE_VIRTUAL_DISPLAY) {
            return L10n.tr("已通过虚拟屏匹配本机分辨率，断开后自动恢复。");
        }
        return L10n.tr("物理屏不支持时按需使用虚拟屏，断开自动恢复。");
    }
}
