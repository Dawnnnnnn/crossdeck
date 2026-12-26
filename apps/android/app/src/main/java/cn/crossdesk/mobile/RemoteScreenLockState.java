package cn.crossdesk.mobile;

import org.json.JSONObject;

/**
 * Cross-platform remote screen lock & reentrant unlock state machine.
 * Pure Java (zero Android SDK dependency) so it runs in both Android and host Pure-JVM tests.
 */
final class RemoteScreenLockState {
    static final long MANUAL_REQUEST_TIMEOUT_MS = 15_000L;
    static final long PENDING_OFFER_TTL_MS = 120_000L;

    private boolean protocolReceived;
    private boolean locked;
    private boolean unlockable;
    private boolean passwordSupported = true;
    private boolean pinSupported;
    private int defaultMode; // 0 = password, 1 = pin
    private long cooldownUntilElapsedMs;
    private long revision;
    private String platform = "";
    private String reason = "";
    private boolean legacyFallback;
    private String legacyStage = "";

    private boolean requestInFlight;
    private long requestStartedAtMs;
    private boolean manualTrigger;
    private boolean lastCredentialRejected;
    private boolean dismissedForCurrentLock;

    private JSONObject pendingOffer;
    private long pendingOfferReceivedAtMs;

    static boolean isLegacyLockedStage(String stage) {
        return "lock-screen".equals(stage)
                || "credential-ui".equals(stage)
                || "secure-desktop".equals(stage);
    }

    static String normalizePlatform(String raw) {
        if ("windows".equals(raw) || "macos".equals(raw) || "linux".equals(raw)) {
            return raw;
        }
        return "";
    }

    static boolean isCredentialRejection(String state, String reason) {
        if (!"rejected".equals(state)) return false;
        if (reason == null || reason.isEmpty()) return true;
        return "password_rejected".equals(reason)
                || "pin_rejected".equals(reason)
                || "invalid_credentials".equals(reason)
                || "bad_password".equals(reason);
    }

    static boolean shouldDeleteSavedCredential(String state, String reason, boolean fromStore) {
        return fromStore && isCredentialRejection(state, reason);
    }

    static String unavailableReasonText(String reason) {
        if (reason == null) reason = "";
        return switch (reason) {
            case "no_accessibility" -> L10n.tr("请在被控端授予辅助功能权限以启用一键解锁");
            case "unsupported_desktop" -> L10n.tr("当前桌面环境暂不支持自动解锁");
            case "provider_unavailable" -> L10n.tr("被控端锁屏服务暂不可用，请手动解锁");
            case "password_auth_disabled" -> L10n.tr("被控端未启用自动解锁，请手动解锁");
            default -> L10n.tr("暂不支持自动解锁，请手动解锁");
        };
    }

    boolean isProtocolReceived() { return protocolReceived; }
    boolean isLocked() { return locked; }
    boolean isUnlockable() { return locked && unlockable; }
    boolean isPasswordSupported() { return passwordSupported; }
    boolean isPinSupported() { return pinSupported; }
    int defaultMode() { return defaultMode; }
    long revision() { return revision; }
    String platform() { return platform; }
    String reason() { return reason; }
    boolean isLegacyFallback() { return legacyFallback; }
    boolean isRequestInFlight() { return requestInFlight; }
    boolean isManualTrigger() { return manualTrigger; }
    boolean wasLastCredentialRejected() { return lastCredentialRejected; }

    long cooldownRemainingMs(long nowMs) {
        if (cooldownUntilElapsedMs <= 0L) return 0L;
        return Math.max(0L, cooldownUntilElapsedMs - nowMs);
    }

    int cooldownSeconds(long nowMs) {
        long ms = cooldownRemainingMs(nowMs);
        if (ms <= 0L) return 0;
        long sec = (ms + 999L) / 1000L;
        return sec > Integer.MAX_VALUE ? Integer.MAX_VALUE : (int) sec;
    }

    boolean applyScreenLockStatus(JSONObject status, long nowMs) {
        if (status == null || !(status.opt("locked") instanceof Boolean)) return false;
        boolean nextLocked = status.optBoolean("locked", false);
        long nextRev = status.optLong("revision", 0L);
        if (nextRev < 0L || nextRev > 0xffffffffL) return false;
        if (protocolReceived && nextRev > 0L && revision > 0L && (int)(nextRev - revision) < 0) {
            return false;
        }
        boolean nextUnlockable = nextLocked && status.optBoolean("unlockable", false);
        boolean nextPasswordSupported = status.optBoolean("password_supported", true);
        boolean nextPinSupported = status.optBoolean("pin_supported", false);
        int rawDefaultMode = status.optInt("default_mode", 0);
        int nextDefaultMode = rawDefaultMode == 1 ? 1 : 0;
        long nextCooldownMs = Math.max(0L, status.optLong("cooldown_remaining_ms", 0L));
        String nextPlatform = normalizePlatform(status.optString("platform", ""));
        String nextReason = status.optString("reason", "");

        boolean newLockCycle = nextLocked && (!locked || (nextRev > 0L && nextRev != revision));
        if (newLockCycle) {
            dismissedForCurrentLock = false;
            lastCredentialRejected = false;
        }
        if (!nextLocked) {
            dismissedForCurrentLock = false;
            lastCredentialRejected = false;
            requestInFlight = false;
            manualTrigger = false;
            pendingOffer = null;
            pendingOfferReceivedAtMs = 0L;
        }

        protocolReceived = true;
        legacyFallback = false;
        locked = nextLocked;
        unlockable = nextUnlockable;
        passwordSupported = nextPasswordSupported;
        pinSupported = nextPinSupported;
        defaultMode = nextDefaultMode;
        cooldownUntilElapsedMs = nextCooldownMs > 0L ? nowMs + nextCooldownMs : 0L;
        revision = nextRev;
        if (!nextPlatform.isEmpty()) platform = nextPlatform;
        reason = nextReason;
        return true;
    }

    /**
     * Fallback for legacy Windows hosts that only emit service_status.interactive_stage.
     * Once an authoritative ControlType::screen_lock_status message is received, this
     * fallback is ignored so Windows UAC secure-desktop transitions never false-trigger.
     */
    boolean applyLegacyServiceStage(String stage, String hostPlatform) {
        legacyStage = stage == null ? "" : stage;
        if (protocolReceived) return false;
        boolean nextLocked = isLegacyLockedStage(legacyStage);
        boolean changed = nextLocked != locked || !legacyFallback;
        if (nextLocked && !locked) {
            dismissedForCurrentLock = false;
            lastCredentialRejected = false;
        }
        if (!nextLocked) {
            dismissedForCurrentLock = false;
            lastCredentialRejected = false;
            requestInFlight = false;
            manualTrigger = false;
            pendingOffer = null;
            pendingOfferReceivedAtMs = 0L;
        }
        locked = nextLocked;
        legacyFallback = true;
        String normalized = normalizePlatform(hostPlatform);
        if (platform.isEmpty() && !normalized.isEmpty()) {
            platform = normalized;
        }
        unlockable = nextLocked;
        passwordSupported = true;
        pinSupported = false;
        defaultMode = 0;
        reason = "";
        return changed;
    }

    void stashPendingOffer(JSONObject offer, long nowMs) {
        pendingOffer = offer;
        pendingOfferReceivedAtMs = offer != null ? nowMs : 0L;
    }

    boolean hasPendingOffer(long nowMs) {
        if (pendingOffer == null) return false;
        if (nowMs - pendingOfferReceivedAtMs >= PENDING_OFFER_TTL_MS) {
            pendingOffer = null;
            pendingOfferReceivedAtMs = 0L;
            return false;
        }
        return true;
    }

    JSONObject takePendingOffer(long nowMs) {
        if (!hasPendingOffer(nowMs)) return null;
        JSONObject offer = pendingOffer;
        pendingOffer = null;
        pendingOfferReceivedAtMs = 0L;
        return offer;
    }

    void clearPendingOfferIfTarget(String target) {
        if (pendingOffer != null && target != null && target.equals(pendingOffer.optString("target", ""))) {
            pendingOffer = null;
            pendingOfferReceivedAtMs = 0L;
        }
    }

    boolean beginManualRequest(long nowMs) {
        if (requestInFlight || cooldownRemainingMs(nowMs) > 0L) return false;
        requestInFlight = true;
        manualTrigger = true;
        requestStartedAtMs = nowMs;
        return true;
    }

    void onManualRequestFailed() {
        requestInFlight = false;
        manualTrigger = false;
    }

    void onUnlockOfferArrived(boolean manual, long cooldownMs, long nowMs) {
        requestInFlight = false;
        if (manual) manualTrigger = true;
        if (cooldownMs > 0L) {
            long until = nowMs + cooldownMs;
            if (until > cooldownUntilElapsedMs) cooldownUntilElapsedMs = until;
        }
    }

    void onUnlockSubmitted(long nowMs) {
        requestInFlight = true;
        requestStartedAtMs = nowMs;
    }

    void onUnlockFinished(String state, String resultReason, long cooldownMs, long nowMs) {
        requestInFlight = false;
        manualTrigger = false;
        if (cooldownMs > 0L) {
            cooldownUntilElapsedMs = nowMs + cooldownMs;
        }
        if ("accepted".equals(state)) {
            locked = false;
            unlockable = false;
            lastCredentialRejected = false;
            dismissedForCurrentLock = false;
            pendingOffer = null;
            pendingOfferReceivedAtMs = 0L;
        } else if (isCredentialRejection(state, resultReason)) {
            lastCredentialRejected = true;
        }
    }

    void onUnlockCancelled() {
        requestInFlight = false;
        manualTrigger = false;
    }

    boolean tick(long nowMs) {
        boolean changed = false;
        if (requestInFlight && nowMs - requestStartedAtMs >= MANUAL_REQUEST_TIMEOUT_MS) {
            requestInFlight = false;
            manualTrigger = false;
            changed = true;
        }
        if (cooldownUntilElapsedMs > 0L && nowMs >= cooldownUntilElapsedMs) {
            cooldownUntilElapsedMs = 0L;
            changed = true;
        }
        if (pendingOffer != null && nowMs - pendingOfferReceivedAtMs >= PENDING_OFFER_TTL_MS) {
            pendingOffer = null;
            pendingOfferReceivedAtMs = 0L;
            changed = true;
        }
        return changed;
    }

    void dismissBanner() {
        dismissedForCurrentLock = true;
    }

    boolean shouldShowBanner(boolean unlockDialogShowing, boolean pictureInPicture) {
        return locked && !unlockDialogShowing && !dismissedForCurrentLock && !pictureInPicture;
    }

    boolean canTriggerOneTapUnlock(boolean viewOnly, long nowMs) {
        return locked && unlockable && !viewOnly && !requestInFlight && cooldownRemainingMs(nowMs) == 0L;
    }

    String oneTapButtonLabel(long nowMs) {
        if (requestInFlight) return L10n.tr("解锁中…");
        int seconds = cooldownSeconds(nowMs);
        if (seconds > 0) return L10n.format("冷却中 ({0}s)", seconds);
        return L10n.tr("一键解锁");
    }

    String bannerSubtitle(long nowMs) {
        if (locked && !unlockable) {
            return unavailableReasonText(reason);
        }
        return "";
    }
}
