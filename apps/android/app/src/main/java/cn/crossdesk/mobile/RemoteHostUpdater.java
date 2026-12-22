package cn.crossdesk.mobile;

import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;
import org.json.JSONObject;

/**
 * Remote host silent-upgrade state machine and 90-second exponential-backoff
 * auto-reconnect tracker. All UI-facing calls run on the main thread.
 */
final class RemoteHostUpdater {
    static final int ACTION_CHECK_ONLY = 0;
    static final int ACTION_START_UPGRADE = 1;

    enum Stage {
        IDLE,
        CHECKING,
        UP_TO_DATE,
        AVAILABLE,
        DOWNLOADING,
        VERIFYING,
        READY_FOR_AUTH,
        INSTALLING,
        RESTARTING,
        FAILED;

        static Stage fromWire(String name) {
            if (name == null) return IDLE;
            return switch (name) {
                case "checking" -> CHECKING;
                case "up_to_date" -> UP_TO_DATE;
                case "available" -> AVAILABLE;
                case "downloading" -> DOWNLOADING;
                case "verifying" -> VERIFYING;
                case "ready_for_auth" -> READY_FOR_AUTH;
                case "installing" -> INSTALLING;
                case "restarting" -> RESTARTING;
                case "failed" -> FAILED;
                default -> IDLE;
            };
        }

        boolean isBusy() {
            return this == CHECKING || this == DOWNLOADING || this == VERIFYING
                    || this == INSTALLING || this == RESTARTING;
        }
    }

    private boolean supported;
    private boolean silentCapable;
    private boolean requiresLocalAuth;
    private Stage stage = Stage.IDLE;
    private String currentVersion = "";
    private String latestVersion = "";
    private int downloadPercent;
    private int estimatedRestartSeconds = 30;
    private String reason = "";
    private long nextRequestId;
    private boolean bannerDismissed;
    private boolean restartingPending;

    boolean isSupported() { return supported; }
    boolean isSilentCapable() { return silentCapable; }
    boolean requiresLocalAuth() { return requiresLocalAuth; }
    Stage stage() { return stage; }
    String currentVersion() { return currentVersion; }
    String latestVersion() { return latestVersion; }
    int downloadPercent() { return downloadPercent; }
    int estimatedRestartSeconds() { return estimatedRestartSeconds; }
    String reason() { return reason; }
    boolean isBusy() { return stage.isBusy(); }
    boolean isBannerDismissed() { return bannerDismissed; }
    void dismissBanner() { bannerDismissed = true; }

    boolean consumeRestartingTrigger() {
        if (!restartingPending) return false;
        restartingPending = false;
        return true;
    }

    void reset() {
        supported = false;
        silentCapable = false;
        requiresLocalAuth = false;
        stage = Stage.IDLE;
        currentVersion = "";
        latestVersion = "";
        downloadPercent = 0;
        estimatedRestartSeconds = 30;
        reason = "";
        nextRequestId = 0;
        bannerDismissed = false;
        restartingPending = false;
    }

    long nextRequestId() {
        nextRequestId = (nextRequestId + 1) & 0xffffffffL;
        if (nextRequestId == 0) nextRequestId = 1;
        return nextRequestId;
    }

    void markRequestStarted(int action) {
        bannerDismissed = false;
        reason = "";
        if (action == ACTION_CHECK_ONLY) {
            stage = Stage.CHECKING;
        } else if (action == ACTION_START_UPGRADE && !stage.isBusy()) {
            stage = Stage.DOWNLOADING;
            downloadPercent = 0;
        }
    }

    void markRequestFailed() {
        stage = Stage.FAILED;
        reason = "";
        bannerDismissed = false;
    }

    boolean receive(JSONObject message) {
        if (message == null) return false;
        int type = message.optInt("type", -1);
        if (type == 3) {
            JSONObject info = message.optJSONObject("host_info");
            if (info == null) return false;
            supported = info.optBoolean("remote_update_supported", false);
            silentCapable = info.optBoolean("remote_update_silent_capable", false);
            requiresLocalAuth = info.optBoolean("remote_update_requires_local_auth", false);
            String ruVer = info.optString("remote_update_current_version", "");
            String appVer = info.optString("app_version", "");
            currentVersion = !ruVer.isEmpty() ? ruVer : appVer;
            return true;
        }
        if (type != 31) return false;
        JSONObject status = message.optJSONObject("remote_update_status");
        if (status == null) return false;
        Stage next = Stage.fromWire(status.optString("stage", "idle"));
        if (next != stage) {
            bannerDismissed = false;
            if (next == Stage.RESTARTING) {
                restartingPending = true;
            }
        }
        stage = next;
        String ver = status.optString("latest_version", "");
        if (!ver.isEmpty()) latestVersion = ver;
        int pct = status.optInt("download_percent", downloadPercent);
        downloadPercent = Math.max(0, Math.min(100, pct));
        int est = status.optInt("estimated_restart_seconds", 0);
        if (est > 0) estimatedRestartSeconds = Math.min(est, 600);
        if (status.has("silent_capable")) silentCapable = status.optBoolean("silent_capable", silentCapable);
        if (status.has("requires_local_auth")) requiresLocalAuth = status.optBoolean("requires_local_auth", requiresLocalAuth);
        reason = status.optString("reason", "");
        return true;
    }

    boolean isKnownOutdated(String fallbackLatestVersion, boolean versionCheckOutdated) {
        if (stage == Stage.AVAILABLE) return true;
        if (versionCheckOutdated) return true;
        if (!currentVersion.isEmpty() && fallbackLatestVersion != null && !fallbackLatestVersion.isEmpty()) {
            return isNewerVersion(currentVersion, fallbackLatestVersion);
        }
        return false;
    }

    String targetVersionHint(String fallbackLatestVersion) {
        if (!latestVersion.isEmpty()) return latestVersion;
        return fallbackLatestVersion == null ? "" : fallbackLatestVersion;
    }

    String confirmMessage(String fallbackLatestVersion) {
        String targetVer = targetVersionHint(fallbackLatestVersion);
        String first = !targetVer.isEmpty()
                ? L10n.format("将把被控端升级至 v{0}。", targetVer)
                : L10n.tr("将把被控端升级至官方最新签名版本。");
        String second = (silentCapable && !requiresLocalAuth)
                ? L10n.tr("被控端支持后台静默升级，安装完成后将自动重启，控制端会自动重连。")
                : L10n.tr("被控端将先在后台下载并验签更新包，安装时需要在远端桌面确认系统管理员授权。");
        return first + "\n" + second;
    }

    String buttonText(String fallbackLatestVersion, boolean versionCheckOutdated) {
        String targetVer = targetVersionHint(fallbackLatestVersion);
        boolean knownOutdated = isKnownOutdated(fallbackLatestVersion, versionCheckOutdated);
        return switch (stage) {
            case CHECKING -> L10n.tr("正在检查更新…");
            case UP_TO_DATE -> L10n.tr("检查被控端更新");
            case AVAILABLE -> !targetVer.isEmpty()
                    ? L10n.format("升级至 v{0}", targetVer) : L10n.tr("立即远程升级");
            case DOWNLOADING -> L10n.format("下载中 {0}%", downloadPercent);
            case VERIFYING -> L10n.tr("正在验签…");
            case READY_FOR_AUTH -> L10n.tr("等待远端授权");
            case INSTALLING -> L10n.tr("正在安装…");
            case RESTARTING -> L10n.tr("正在重启…");
            case FAILED -> L10n.tr("重试远程升级");
            case IDLE -> (knownOutdated && !targetVer.isEmpty())
                    ? L10n.format("升级至 v{0}", targetVer) : L10n.tr("检查被控端更新");
        };
    }

    String statusText(String fallbackLatestVersion) {
        String targetVer = targetVersionHint(fallbackLatestVersion);
        return switch (stage) {
            case CHECKING -> L10n.tr("正在检查被控端可用更新…");
            case UP_TO_DATE -> !currentVersion.isEmpty()
                    ? L10n.format("被控端已是最新版本 (v{0})。", currentVersion)
                    : L10n.tr("被控端已是最新版本。");
            case AVAILABLE -> !targetVer.isEmpty()
                    ? L10n.format("发现新版本 v{0}，点击即可开始升级。", targetVer)
                    : L10n.tr("发现可用新版本，点击即可开始升级。");
            case DOWNLOADING -> L10n.format("正在下载被控端更新包… {0}%", downloadPercent);
            case VERIFYING -> L10n.tr("正在校验更新包签名与完整性…");
            case READY_FOR_AUTH -> L10n.tr("更新包已验签就绪，请在远端桌面确认系统管理员授权以继续安装。");
            case INSTALLING -> L10n.tr("被控端正在静默安装更新…");
            case RESTARTING -> L10n.tr("被控端正在升级并重启，等待自动重连…");
            case FAILED -> failedReasonText(reason);
            case IDLE -> {
                if (silentCapable && !requiresLocalAuth) {
                    yield L10n.tr("支持后台静默升级并自动重连。");
                }
                if (requiresLocalAuth) {
                    yield L10n.tr("支持后台下载验签，安装时需远端授权。");
                }
                yield "";
            }
        };
    }

    boolean shouldShowStageBanner() {
        if (stage == Stage.RESTARTING) return true;
        if (bannerDismissed) return false;
        return stage == Stage.AVAILABLE || stage == Stage.DOWNLOADING
                || stage == Stage.VERIFYING || stage == Stage.READY_FOR_AUTH
                || stage == Stage.INSTALLING || stage == Stage.FAILED;
    }

    int progressBarPercent() {
        if (stage == Stage.DOWNLOADING) return downloadPercent;
        if (stage == Stage.VERIFYING) return 100;
        return -1;
    }

    static String failedReasonText(String reason) {
        if ("remote_update_disabled".equals(reason)) {
            return L10n.tr("被控端已禁止远程升级。");
        }
        if ("portable_build".equals(reason)) {
            return L10n.tr("绿色便携版暂不支持远程自动升级。");
        }
        if ("non_interactive_elevation".equals(reason)) {
            return L10n.tr("无图形授权环境暂不支持远程升级。");
        }
        if ("already_running".equals(reason)) {
            return L10n.tr("被控端已有升级任务正在进行中。");
        }
        if ("unauthorized_session".equals(reason)) {
            return RemoteExtendedDisplay.bi("当前会话未获远程升级授权，请重试或打开远控桌面。",
                    "This session is not authorized for remote update. Retry or open Remote Desktop.");
        }
        if (reason != null && !reason.isEmpty()) {
            return L10n.format("远程升级失败：{0}", reason);
        }
        return L10n.tr("远程升级失败，请稍后重试。");
    }

    /**
     * Tracks automatic exponential-backoff reconnect while a remote host restarts
     * after applying an upgrade. Mirrors desktop RemoteUpdateReconnectTracker.
     */
    static final class ReconnectTracker {
        static final long MAX_WAIT_MS = 90_000L;
        static final int[] BACKOFF_SECONDS = {5, 6, 8, 10, 12, 15};

        enum Phase {
            IDLE,
            WAITING_FOR_RESTART,
            RECONNECTING,
            SUCCEEDED,
            VERSION_UNCHANGED,
            TIMED_OUT
        }

        private String server = "";
        private String remoteId = "";
        private char[] password;
        private boolean rememberPassword;
        private boolean savedCredential;
        private boolean remoteUpdateOnly;
        private String expectedHostKey = "";
        private String previousVersion = "";
        private String expectedVersion = "";
        private String confirmedVersion = "";
        private int estimatedRestartSeconds = 30;
        private Phase phase = Phase.IDLE;
        private long deadlineMs;
        private long nextAttemptMs;
        private boolean disconnectedSeen;
        private boolean attemptInFlight;
        private int attempts;

        void begin(String server, String remoteId, String passwordText, boolean rememberPassword,
                   boolean savedCredential, String expectedHostKey, String previousVersion,
                   String expectedVersion, int estimatedRestartSeconds, long nowMs) {
            begin(server, remoteId, passwordText, rememberPassword, savedCredential, expectedHostKey,
                    previousVersion, expectedVersion, estimatedRestartSeconds, nowMs, false);
        }

        void begin(String server, String remoteId, String passwordText, boolean rememberPassword,
                   boolean savedCredential, String expectedHostKey, String previousVersion,
                   String expectedVersion, int estimatedRestartSeconds, long nowMs,
                   boolean remoteUpdateOnly) {
            scrubPassword();
            this.server = server == null ? "" : server;
            this.remoteId = remoteId == null ? "" : remoteId;
            if (passwordText != null && !passwordText.isEmpty()) {
                this.password = passwordText.toCharArray();
            }
            this.rememberPassword = rememberPassword;
            this.savedCredential = savedCredential;
            this.remoteUpdateOnly = remoteUpdateOnly;
            this.expectedHostKey = expectedHostKey == null ? "" : expectedHostKey;
            this.previousVersion = previousVersion == null ? "" : previousVersion;
            this.expectedVersion = expectedVersion == null ? "" : expectedVersion;
            this.confirmedVersion = "";
            this.estimatedRestartSeconds = estimatedRestartSeconds > 0 ? estimatedRestartSeconds : 30;
            this.phase = Phase.WAITING_FOR_RESTART;
            this.deadlineMs = nowMs + MAX_WAIT_MS;
            this.disconnectedSeen = false;
            this.attemptInFlight = false;
            this.attempts = 0;
            this.nextAttemptMs = nowMs + computeInitialDelaySeconds(this.estimatedRestartSeconds) * 1000L;
        }

        void cancel() {
            scrubPassword();
            server = "";
            remoteId = "";
            rememberPassword = false;
            savedCredential = false;
            remoteUpdateOnly = false;
            expectedHostKey = "";
            previousVersion = "";
            expectedVersion = "";
            confirmedVersion = "";
            phase = Phase.IDLE;
            deadlineMs = 0;
            nextAttemptMs = 0;
            disconnectedSeen = false;
            attemptInFlight = false;
            attempts = 0;
        }

        boolean isActive() {
            return phase == Phase.WAITING_FOR_RESTART || phase == Phase.RECONNECTING;
        }

        boolean matches(String serverKey, String targetRemoteId) {
            return !remoteId.isEmpty() && remoteId.equals(targetRemoteId)
                    && (server.isEmpty() || server.equals(serverKey));
        }

        Phase phase() { return phase; }
        String remoteId() { return remoteId; }
        String server() { return server; }
        boolean rememberPassword() { return rememberPassword; }
        boolean savedCredential() { return savedCredential; }
        boolean isRemoteUpdateOnly() { return remoteUpdateOnly; }
        String expectedHostKey() { return expectedHostKey; }
        String previousVersion() { return previousVersion; }
        String expectedVersion() { return expectedVersion; }
        String confirmedVersion() { return confirmedVersion; }
        int attempts() { return attempts; }
        boolean isAttemptInFlight() { return attemptInFlight; }

        String copyPasswordForAttempt() {
            return password == null ? "" : new String(password);
        }

        int remainingSeconds(long nowMs) {
            if (!isActive() || nowMs >= deadlineMs) return 0;
            return (int) Math.max(0L, (deadlineMs - nowMs) / 1000L);
        }

        void onDisconnected(long nowMs) {
            if (!isActive()) return;
            disconnectedSeen = true;
            attemptInFlight = false;
            if (nowMs >= deadlineMs) {
                finishTimeout();
                return;
            }
            phase = Phase.RECONNECTING;
            if (attempts == 0) {
                int delay = computeDisconnectInitialDelaySeconds(estimatedRestartSeconds);
                nextAttemptMs = Math.min(deadlineMs, nowMs + delay * 1000L);
            } else {
                scheduleNextAttempt(nowMs);
            }
        }

        void onAttemptFailed(long nowMs) {
            if (!isActive()) return;
            attemptInFlight = false;
            if (nowMs >= deadlineMs) {
                finishTimeout();
                return;
            }
            phase = Phase.RECONNECTING;
            scheduleNextAttempt(nowMs);
        }

        boolean pollShouldAttempt(long nowMs) {
            if (!isActive()) return false;
            if (nowMs >= deadlineMs) {
                finishTimeout();
                return false;
            }
            if (!disconnectedSeen || attemptInFlight || nowMs < nextAttemptMs) return false;
            phase = Phase.RECONNECTING;
            attemptInFlight = true;
            attempts++;
            nextAttemptMs = Math.min(deadlineMs, nowMs + backoffForAttempt(attempts) * 1000L);
            return true;
        }

        Phase onReconnectedWithVersion(String currentVersion) {
            if (!isActive()) return phase;
            attemptInFlight = false;
            confirmedVersion = currentVersion == null ? "" : currentVersion;
            scrubPassword();
            phase = isUpgradeVerified(previousVersion, expectedVersion, confirmedVersion)
                    ? Phase.SUCCEEDED : Phase.VERSION_UNCHANGED;
            return phase;
        }

        String bannerMessage(long nowMs) {
            if (isActive()) {
                return L10n.format("被控端正在升级并重启，等待自动重连… ({0}s)", remainingSeconds(nowMs));
            }
            if (phase == Phase.SUCCEEDED && !confirmedVersion.isEmpty()) {
                return L10n.format("被控端已成功升级至 v{0}！", confirmedVersion);
            }
            if (phase == Phase.VERSION_UNCHANGED) {
                return !confirmedVersion.isEmpty()
                        ? L10n.format("已重新连接，被控端当前版本仍为 v{0}。", confirmedVersion)
                        : L10n.tr("已重新连接至被控端。");
            }
            if (phase == Phase.TIMED_OUT) {
                return L10n.tr("等待被控端重启超时，请稍后手动重连。");
            }
            return "";
        }

        static int backoffForAttempt(int attempt) {
            if (attempt <= 1) return BACKOFF_SECONDS[0];
            int idx = Math.min(attempt - 1, BACKOFF_SECONDS.length - 1);
            return BACKOFF_SECONDS[idx];
        }

        private static int computeInitialDelaySeconds(int est) {
            if (est <= 0) return 6;
            return Math.max(5, Math.min(10, est / 4));
        }

        private static int computeDisconnectInitialDelaySeconds(int est) {
            if (est <= 0) return 5;
            return Math.max(4, Math.min(8, est / 5));
        }

        private void scheduleNextAttempt(long nowMs) {
            nextAttemptMs = Math.min(deadlineMs, nowMs + backoffForAttempt(attempts) * 1000L);
        }

        private void finishTimeout() {
            scrubPassword();
            attemptInFlight = false;
            phase = Phase.TIMED_OUT;
        }

        void scrubPassword() {
            if (password != null) {
                Arrays.fill(password, '\0');
                password = null;
            }
        }
    }

    static boolean isUpgradeVerified(String previousVersion, String expectedVersion, String currentVersion) {
        if (currentVersion == null || currentVersion.isEmpty()) return false;
        if (previousVersion != null && !previousVersion.isEmpty() && previousVersion.equals(currentVersion)) {
            return false;
        }
        if (expectedVersion != null && !expectedVersion.isEmpty() && expectedVersion.equals(currentVersion)) {
            return true;
        }
        if (previousVersion != null && !previousVersion.isEmpty()) {
            return isNewerVersion(previousVersion, currentVersion);
        }
        return parseVersion(currentVersion) != null;
    }

    static boolean isNewerVersion(String current, String candidate) {
        ParsedVersion a = parseVersion(current);
        ParsedVersion b = parseVersion(candidate);
        if (a == null || b == null) return false;
        int len = Math.max(a.numbers.size(), b.numbers.size());
        for (int i = 0; i < len; i++) {
            int va = i < a.numbers.size() ? a.numbers.get(i) : 0;
            int vb = i < b.numbers.size() ? b.numbers.get(i) : 0;
            if (va != vb) return vb > va;
        }
        return b.patch > a.patch;
    }

    private static final class ParsedVersion {
        final List<Integer> numbers;
        final int patch;

        ParsedVersion(List<Integer> numbers, int patch) {
            this.numbers = numbers;
            this.patch = patch;
        }
    }

    private static ParsedVersion parseVersion(String raw) {
        if (raw == null) return null;
        String text = raw.trim();
        if (text.isEmpty()) return null;
        int start = 0;
        while (start < text.length() && !Character.isDigit(text.charAt(start))) start++;
        int end = start;
        while (end < text.length() && (Character.isDigit(text.charAt(end)) || text.charAt(end) == '.')) {
            end++;
        }
        if (end <= start) return null;
        String core = text.substring(start, end);
        String[] parts = core.split("\\.", -1);
        List<Integer> numbers = new ArrayList<>(parts.length);
        for (String part : parts) {
            if (part.isEmpty()) return null;
            try {
                numbers.add(Integer.parseInt(part));
            } catch (NumberFormatException error) {
                return null;
            }
        }
        int patch = 0;
        String suffix = text.substring(end);
        int pos = 0;
        while (pos < suffix.length()) {
            while (pos < suffix.length() && !Character.isLetterOrDigit(suffix.charAt(pos))) pos++;
            int tokenStart = pos;
            while (pos < suffix.length() && Character.isLetterOrDigit(suffix.charAt(pos))) pos++;
            if (pos <= tokenStart) continue;
            String token = suffix.substring(tokenStart, pos);
            if (token.length() <= 4 && token.matches("[0-9]+")) {
                try {
                    patch = Integer.parseInt(token);
                    break;
                } catch (NumberFormatException ignored) { }
            }
        }
        return new ParsedVersion(numbers, patch);
    }
}
