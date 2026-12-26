package cn.crossdesk.mobile;

import org.json.JSONObject;

/** Host-confirmed privacy state; all access belongs to the main thread. */
final class RemotePrivacyScreen {
    static final long SYNC_STALE_MS = 3500L;
    static final long QUERY_THROTTLE_MS = 3000L;

    static final class ReconnectRestoreTracker {
        private boolean desiredEnabled;
        private boolean restorePending;

        boolean isDesiredEnabled() { return desiredEnabled; }
        boolean isRestorePending() { return restorePending; }

        void resetSession() {
            desiredEnabled = false;
            restorePending = false;
        }

        void setDesiredEnabled(boolean enabled) {
            desiredEnabled = enabled;
            if (!enabled) restorePending = false;
        }

        void onUserAction(boolean enabling) {
            desiredEnabled = enabling;
            restorePending = false;
        }

        void onLocalUnlock() {
            desiredEnabled = false;
            restorePending = false;
        }

        void onAutoReconnected(boolean viewOnly) {
            restorePending = desiredEnabled && !viewOnly;
        }

        /**
         * Evaluates the host-confirmed privacy status and returns true once when an
         * auto-reconnected session receives its first authoritative OFF status
         * (without local unlock) and should silently re-enable privacy screen.
         */
        boolean observeStatus(RemotePrivacyScreen screen, long now, boolean viewOnly) {
            if (screen == null || !screen.received) return false;
            if (screen.unlockNotice) {
                desiredEnabled = false;
                restorePending = false;
                return false;
            }
            if (screen.enabled(now)) {
                if (!screen.disableRequested && screen.failure.isEmpty()) {
                    desiredEnabled = true;
                }
                restorePending = false;
                return false;
            }
            if (!restorePending) return false;
            if (viewOnly || !screen.supported || screen.state == 0 || screen.state == 5) {
                restorePending = false;
                return false;
            }
            if (screen.active()) {
                restorePending = false;
                return false;
            }
            if (screen.state == 1 && screen.canToggle(now)) {
                restorePending = false;
                return true;
            }
            return false;
        }
    }

    private boolean userDesktop = true, lockScreenSupported;
    boolean desktopAvailable() { return userDesktop || lockScreenSupported; }
    boolean received, supported, inputBlockSupported, overlay, inputBlocked, remotePaused, pending;
    boolean unlockNotice;
    long localUnlockRevision;
    int state;
    long revision, requestRevision, requestId, receivedAt, requestedAt;
    String reason = "", failure = "";
    private String lastHostFailure;
    private boolean sawFailureAtRevision;
    private boolean disableRequested;
    private boolean unexpectedProtectionDropped;
    private boolean hasQueried;
    private long lastQueryAt;

    void setInteractiveStage(String stage) {
        userDesktop = !"lock-screen".equals(stage) &&
                !"credential-ui".equals(stage) && !"secure-desktop".equals(stage);
    }

    void setRemoteLocked(boolean locked) {
        userDesktop = !locked;
    }

    void receive(JSONObject message, long now) {
        try {
            if (message.getInt("type") != 10) return;
            JSONObject value = message.getJSONObject("privacy_status");
            int next = value.getInt("state");
            long rev = value.getLong("revision");
            if (next < 0 || next > 5 || rev < 0 || rev > 0xffffffffL ||
                    received && (int)(rev - revision) < 0) return;
            boolean support = value.getBoolean("supported"), cover = value.getBoolean("overlay_active");
            boolean paused = value.getBoolean("remote_paused");
            if (next == 3 && (!support || !cover || paused)) return;
            boolean blockSupport = value.getBoolean("input_block_supported"), blocked = value.getBoolean("input_blocked");
            String detail = value.getString("reason");
            long unlock = value.has("local_unlock_revision") ? value.getLong("local_unlock_revision") : 0;
            if (unlock < 0 || unlock > 0xffffffffL) return;
            boolean locallyUnlocked = received && (int)(unlock - localUnlockRevision) > 0;
            boolean wasProtected = received && (state == 2 || state == 3 || overlay);
            boolean enableAttemptInFlight = pending && !disableRequested;
            boolean nextActive = cover || paused || next == 2 || next == 3 || next == 4;
            if (locallyUnlocked) unlockNotice = true;
            if (next == 3) unlockNotice = false;
            // The host can temporarily report unsupported without changing the revision.
            if (rev != revision) sawFailureAtRevision = false;
            if (next == 5) {
                if (!sawFailureAtRevision) lastHostFailure = detail;
                sawFailureAtRevision = true;
                unexpectedProtectionDropped = false;
            } else if (locallyUnlocked || next == 2 || next == 3) {
                lastHostFailure = null;
                unexpectedProtectionDropped = false;
            } else if ((wasProtected || enableAttemptInFlight)
                    && ((next == 1 && !nextActive && !disableRequested) || !support || next == 0)) {
                unexpectedProtectionDropped = true;
            }
            if ((next == 1 && !nextActive) || next == 5 || !support || next == 0) {
                disableRequested = false;
            }
            localUnlockRevision = unlock;
            state = next; revision = rev; supported = support; overlay = cover; remotePaused = paused;
            lockScreenSupported = support && Boolean.TRUE.equals(value.opt("lock_screen_supported"));
            inputBlockSupported = blockSupport; inputBlocked = blocked; reason = detail;
            received = true; receivedAt = now; failure = "";
            if (pending && (int)(revision - requestRevision) > 0 && state != 2 && state != 4) {
                pending = false;
                disableRequested = false;
            }
        } catch (org.json.JSONException ignored) { }
    }
    boolean isDisableRequested() { return disableRequested; }
    boolean active() { return overlay || remotePaused || state == 2 || state == 3 || state == 4; }
    boolean needsSync(long now) { return received && now - receivedAt >= SYNC_STALE_MS; }
    boolean consumeQuerySlot(long now, boolean force) {
        if (!force && !needsSync(now)) return false;
        if (hasQueried && now - lastQueryAt < QUERY_THROTTLE_MS) return false;
        hasQueried = true;
        lastQueryAt = now;
        return true;
    }
    boolean enabled(long now) { return received && state == 3 && overlay && !remotePaused; }
    String buttonTitle(long now) {
        if (enabled(now)) return L10n.tr("隐私屏已开启");
        if (received && supported && state == 1 && !active()) return L10n.tr("隐私屏已关闭");
        return L10n.tr("隐私屏");
    }
    String sessionWarning(long now) {
        if (!received) return "";
        if (state == 5 || unexpectedProtectionDropped
                || (lastHostFailure != null && (state == 1 && !active() || !supported || state == 0))) {
            return L10n.tr("当前屏幕未受保护，被控电脑前的人可能看到你的操作。");
        }
        return "";
    }
    String feedback(long now) {
        if (!desktopAvailable()) return "";
        if (failure.isEmpty() && (pending || received && (state == 2 || state == 4))) return "";
        if (failure.isEmpty() && received && supported) {
            if (enabled(now)) return "";
            if (state == 1 && !active()) {
                return lastHostFailure == null ? "" : withDetail(L10n.tr("隐私屏异常"), lastHostFailure);
            }
        }
        return withDetail(status(now), detail(now));
    }
    private static String withDetail(String status, String detail) {
        return detail.isEmpty() ? status : status + "：" + detail;
    }
    boolean canToggle(long now) {
        return desktopAvailable() && !pending && received && state != 4 && (active() || supported && state == 1);
    }
    boolean canLock(long now) {
        return desktopAvailable() && !pending && received && supported;
    }
    long begin(long now) { return begin(now, false); }
    long begin(long now, boolean lock) {
        tick(now);
        if (!(lock ? canLock(now) : canToggle(now))) return -1;
        disableRequested = !lock && active();
        pending = true; requestedAt = now; requestRevision = revision; failure = "";
        lastHostFailure = null;
        unexpectedProtectionDropped = false;
        return ++requestId;
    }
    void failed(long id) {
        if (pending && requestId == id) {
            pending = false;
            disableRequested = false;
            failure = L10n.tr("指令发送失败，请重试");
        }
    }
    void tick(long now) {
        if (pending && now - requestedAt >= 15000) {
            pending = false;
            disableRequested = false;
            failure = L10n.tr("请求超时，尚未确认电脑的隐私屏状态");
        }
    }
    String status(long now) {
        if (!failure.isEmpty()) return failure;
        if (!received) return L10n.tr("等待电脑返回隐私屏状态；旧版电脑端可能不支持");
        if (state == 2) return L10n.tr("正在开启隐私屏…");
        if (state == 4) return L10n.tr("正在关闭隐私屏…");
        if (pending) return L10n.tr("指令已发送，等待电脑确认…");
        if (state == 5) return L10n.tr("隐私屏异常");
        if (!supported || state == 0) return L10n.tr("隐私屏暂不可用");
        if (state == 3 && overlay && !remotePaused)
            return L10n.tr("隐私屏已开启");
        return state == 1 && !active() ? L10n.tr("隐私屏已关闭") : L10n.tr("隐私屏状态待确认");
    }
    String detail(long now) {
        return received && (state == 0 || state == 5 || !supported) ? reason : "";
    }
}
