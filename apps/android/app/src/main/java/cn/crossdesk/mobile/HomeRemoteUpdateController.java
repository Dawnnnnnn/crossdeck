package cn.crossdesk.mobile;

import android.app.Activity;
import android.app.AlertDialog;
import android.view.View;
import android.widget.Button;
import android.widget.LinearLayout;
import android.widget.ProgressBar;
import android.widget.TextView;
import org.json.JSONObject;

/**
 * Manages the home-screen three-dot menu "Check / Remote Update" modal dialog
 * and headless state machine without navigating into the remote video screen.
 */
final class HomeRemoteUpdateController {
    interface Host {
        NativeSession currentSession();
        String currentConnectedRemote();
        String serverKey();
        RemoteHostUpdater hostUpdater();
        RemoteVersionCheck versionCheck();
        RemoteHostUpdater.ReconnectTracker reconnectTracker();
        void startHeadlessRemoteUpdateSession(String remoteId);
        void closeTemporaryRemoteUpdateSession(boolean preserveReconnect);
        void promoteRemoteUpdateToDesktop();
        void cancelHomeReconnect();
        void toast(String message);
    }

    private enum Phase {
        IDLE,
        CONNECTING,
        CHECKING,
        UP_TO_DATE,
        AVAILABLE,
        DOWNLOADING,
        VERIFYING,
        READY_FOR_AUTH,
        INSTALLING,
        RECONNECTING,
        SUCCEEDED,
        VERSION_UNCHANGED,
        UNSUPPORTED,
        FAILED
    }

    private final Activity activity;
    private final MobileUi ui;
    private final Host host;

    private AlertDialog dialog;
    private TextView versionText;
    private TextView statusText;
    private TextView hintText;
    private ProgressBar progressBar;

    private boolean active;
    private boolean borrowedSession;
    private boolean waitingForPassword;
    private boolean dismissingProgrammatically;
    private boolean backgroundWaiting;

    private String targetId = "";
    private String targetTitle = "";
    private String connectionProgressText = "";
    private String failureMessage = "";
    private String verifiedMessage = "";

    private boolean hostInfoReceived;
    private boolean checkSent;
    private boolean legacyPromoted;
    private boolean legacyRetryConsumed;
    private int lastSentAction = -1;
    private Phase phase = Phase.IDLE;

    HomeRemoteUpdateController(Activity activity, MobileUi ui, Host host) {
        this.activity = activity;
        this.ui = ui;
        this.host = host;
    }

    boolean isActive() {
        return active;
    }

    boolean isShowing() {
        return dialog != null && dialog.isShowing();
    }

    boolean isBorrowedSession() {
        return borrowedSession;
    }

    String targetId() {
        return targetId;
    }

    void start(JSONObject deviceItem) {
        if (deviceItem == null) return;
        String id = deviceItem.optString("id", "");
        if (id.isEmpty()) return;
        String platform = deviceItem.optString("platform", "");
        if ("android".equals(platform) || "ios".equals(platform) || "harmonyos".equals(platform)) {
            host.toast(RemoteExtendedDisplay.bi(
                    "远程升级仅支持 Windows、macOS 与 Linux 桌面被控端。",
                    "Remote update is only supported on Windows, macOS, and Linux desktop hosts."));
            return;
        }
        String title = RecentConnections.displayName(deviceItem);

        // Reuse existing active session to the same target without creating a conflicting session.
        NativeSession current = host.currentSession();
        if (current != null && !current.isClosed()) {
            if (id.equals(host.currentConnectedRemote())) {
                resetInternalState(id, title, true);
                active = true;
                showOrUpdateDialog();
                if (current.hasHostInfo()) {
                    onHostInfo(null);
                } else {
                    phase = Phase.CONNECTING;
                    connectionProgressText = RemoteExtendedDisplay.bi("正在获取被控端版本信息…", "Reading host version…");
                    render();
                }
                return;
            }
            host.toast(RemoteExtendedDisplay.bi(
                    "当前已有活跃远程连接，请先断开后再检查其他设备升级。",
                    "Another remote session is active. Disconnect it before checking another device."));
            return;
        }

        // If a home reconnect is already running for this target, re-open the progress dialog.
        RemoteHostUpdater.ReconnectTracker tracker = host.reconnectTracker();
        if (tracker.isActive() && tracker.isRemoteUpdateOnly()
                && tracker.matches(host.serverKey(), id)) {
            resetInternalState(id, title, false);
            active = true;
            backgroundWaiting = false;
            phase = Phase.RECONNECTING;
            showOrUpdateDialog();
            render();
            return;
        }

        resetInternalState(id, title, false);
        active = true;
        waitingForPassword = true;
        host.startHeadlessRemoteUpdateSession(id);
    }

    void onPasswordSheetDismissedWithoutConnect() {
        if (active && waitingForPassword && host.currentSession() == null) {
            waitingForPassword = false;
            active = false;
            phase = Phase.IDLE;
        }
    }

    void onHeadlessSessionStarted() {
        if (!active) return;
        waitingForPassword = false;
        backgroundWaiting = false;
        hostInfoReceived = false;
        checkSent = false;
        legacyPromoted = false;
        legacyRetryConsumed = false;
        lastSentAction = -1;
        failureMessage = "";
        RemoteHostUpdater.ReconnectTracker tracker = host.reconnectTracker();
        if (tracker.isActive() && tracker.isRemoteUpdateOnly()
                && tracker.matches(host.serverKey(), targetId)) {
            phase = Phase.RECONNECTING;
            if (isShowing()) render();
            return;
        }
        phase = Phase.CONNECTING;
        connectionProgressText = RemoteExtendedDisplay.bi("正在无画面连接被控端…", "Connecting without screen…");
        showOrUpdateDialog();
        render();
    }

    void onConnectionStatus(String text) {
        if (!active || phase != Phase.CONNECTING) return;
        if (text != null && !text.isEmpty()) {
            connectionProgressText = text;
            render();
        }
    }

    void onSessionConnected() {
        if (!active) return;
        RemoteHostUpdater.ReconnectTracker tracker = host.reconnectTracker();
        if (tracker.isActive() && tracker.matches(host.serverKey(), targetId)) {
            phase = Phase.RECONNECTING;
            render();
            return;
        }
        phase = Phase.CONNECTING;
        connectionProgressText = RemoteExtendedDisplay.bi("已连接，正在读取被控端版本信息…",
                "Connected. Reading remote host version…");
        render();
    }

    void onHostInfo(JSONObject info) {
        if (!active) return;
        RemoteHostUpdater.ReconnectTracker tracker = host.reconnectTracker();
        if (tracker.isActive() && tracker.matches(host.serverKey(), targetId) && tracker.attempts() > 0) {
            // Reconnect verification is handled in onReconnectVerified().
            return;
        }
        if (hostInfoReceived) {
            render();
            return;
        }
        hostInfoReceived = true;
        NativeSession current = host.currentSession();
        RemoteHostUpdater updater = host.hostUpdater();
        if (current == null || current.isClosed()) return;

        if (!updater.isSupported()) {
            phase = Phase.UNSUPPORTED;
            render();
            return;
        }

        if (current.supportsHeadlessRemoteUpdate()
                || (borrowedSession && !current.isNoScreenOnly())
                || legacyPromoted) {
            if (!checkSent) {
                checkSent = true;
                sendCommand(RemoteHostUpdater.ACTION_CHECK_ONLY);
            }
        } else {
            // Legacy host (supports_headless_remote_update == false):
            // Pre-check version against official channel with ZERO video/screen disturbance.
            phase = Phase.CHECKING;
            evaluateLegacyVersionCheck();
        }
        render();
    }

    void onVersionCheckCompleted() {
        if (!active || !hostInfoReceived) return;
        NativeSession current = host.currentSession();
        if (current == null || current.isClosed()) return;
        if (!current.supportsHeadlessRemoteUpdate()
                && !(borrowedSession && !current.isNoScreenOnly())
                && !legacyPromoted
                && phase == Phase.CHECKING) {
            evaluateLegacyVersionCheck();
        }
        render();
    }

    private void evaluateLegacyVersionCheck() {
        RemoteVersionCheck vc = host.versionCheck();
        RemoteHostUpdater updater = host.hostUpdater();
        if (!vc.isCompleted()) {
            phase = Phase.CHECKING;
            return;
        }
        if (vc.isFetchFailed()) {
            // Local phone couldn't fetch version.json; allow user to query host directly via legacy promote.
            phase = Phase.FAILED;
            failureMessage = RemoteExtendedDisplay.bi(
                    "无法从本机获取最新版本清单，点击「重试」可直接通过被控端检查更新。",
                    "Unable to fetch latest version metadata locally. Tap Retry to let the host check directly.");
            return;
        }
        boolean outdated = updater.isKnownOutdated(vc.latestVersion(), vc.isUpdateAvailable());
        phase = outdated ? Phase.AVAILABLE : Phase.UP_TO_DATE;
    }

    /**
     * Called when RemoteUpdateStatus arrives. Returns true if the failure was
     * intercepted for automatic legacy headless downgrade retry.
     */
    boolean onRemoteUpdateStatus() {
        if (!active) return false;
        RemoteHostUpdater updater = host.hostUpdater();
        NativeSession current = host.currentSession();
        if (current == null || current.isClosed()) return false;

        if (updater.stage() == RemoteHostUpdater.Stage.FAILED
                && "unauthorized_session".equals(updater.reason())
                && !legacyPromoted && !legacyRetryConsumed
                && !(borrowedSession && !current.isNoScreenOnly())) {
            legacyRetryConsumed = true;
            int actionToRetry = lastSentAction >= 0 ? lastSentAction : RemoteHostUpdater.ACTION_CHECK_ONLY;
            promoteLegacyAndRun(actionToRetry);
            return true;
        }

        syncPhaseFromUpdater();
        render();
        return false;
    }

    void onRemoteUpdateSendFailed() {
        if (!active) return;
        failureMessage = "";
        phase = Phase.FAILED;
        render();
    }

    void onEnteringRestartingReconnect() {
        if (!active) return;
        phase = Phase.RECONNECTING;
        render();
    }

    void onReconnectTick() {
        if (!active || phase != Phase.RECONNECTING) return;
        render();
    }

    void onReconnectVerified(RemoteHostUpdater.ReconnectTracker.Phase resultPhase,
                             String confirmedVersion, String message) {
        verifiedMessage = message == null ? "" : message;
        if (resultPhase == RemoteHostUpdater.ReconnectTracker.Phase.SUCCEEDED) {
            phase = Phase.SUCCEEDED;
        } else {
            phase = Phase.VERSION_UNCHANGED;
        }
        if (!active || backgroundWaiting) {
            if (!verifiedMessage.isEmpty()) host.toast(verifiedMessage);
            active = false;
            backgroundWaiting = false;
            return;
        }
        showOrUpdateDialog();
        render();
    }

    void onReconnectTimedOut(String message) {
        failureMessage = message == null ? "" : message;
        phase = Phase.FAILED;
        if (!active || backgroundWaiting) {
            if (!failureMessage.isEmpty()) host.toast(failureMessage);
            active = false;
            backgroundWaiting = false;
            return;
        }
        showOrUpdateDialog();
        render();
    }

    void onSessionEnded(String reason) {
        if (!active) return;
        RemoteHostUpdater.ReconnectTracker tracker = host.reconnectTracker();
        if (tracker.isActive() && tracker.matches(host.serverKey(), targetId)) {
            phase = Phase.RECONNECTING;
            render();
            return;
        }
        if (phase == Phase.SUCCEEDED || phase == Phase.VERSION_UNCHANGED || phase == Phase.UP_TO_DATE) {
            render();
            return;
        }
        failureMessage = (reason == null || reason.isEmpty())
                ? L10n.tr("连接已断开") : reason;
        phase = Phase.FAILED;
        render();
    }

    void onPasswordRejectedForRetry() {
        if (!active) return;
        waitingForPassword = true;
        dismissDialogOnly();
    }

    void dismissAndCleanup() {
        dismissDialogOnly();
        active = false;
        borrowedSession = false;
        waitingForPassword = false;
        backgroundWaiting = false;
        phase = Phase.IDLE;
    }

    private void resetInternalState(String id, String title, boolean borrowed) {
        targetId = id;
        targetTitle = (title == null || title.isEmpty()) ? id : title;
        borrowedSession = borrowed;
        waitingForPassword = false;
        backgroundWaiting = false;
        hostInfoReceived = false;
        checkSent = false;
        legacyPromoted = false;
        legacyRetryConsumed = false;
        lastSentAction = -1;
        connectionProgressText = "";
        failureMessage = "";
        verifiedMessage = "";
        phase = Phase.CONNECTING;
    }

    private void syncPhaseFromUpdater() {
        RemoteHostUpdater updater = host.hostUpdater();
        phase = switch (updater.stage()) {
            case CHECKING -> Phase.CHECKING;
            case UP_TO_DATE -> Phase.UP_TO_DATE;
            case AVAILABLE -> Phase.AVAILABLE;
            case DOWNLOADING -> Phase.DOWNLOADING;
            case VERIFYING -> Phase.VERIFYING;
            case READY_FOR_AUTH -> Phase.READY_FOR_AUTH;
            case INSTALLING -> Phase.INSTALLING;
            case RESTARTING -> Phase.RECONNECTING;
            case FAILED -> Phase.FAILED;
            case IDLE -> phase == Phase.CONNECTING ? Phase.CHECKING : phase;
        };
    }

    private void sendCommand(int action) {
        NativeSession current = host.currentSession();
        RemoteHostUpdater updater = host.hostUpdater();
        if (current == null || current.isClosed() || !current.isConnected()) {
            failureMessage = L10n.tr("连接已断开");
            phase = Phase.FAILED;
            render();
            return;
        }
        if (current.isViewOnly()) {
            failureMessage = L10n.tr("当前处于仅观看模式");
            phase = Phase.FAILED;
            render();
            return;
        }
        lastSentAction = action;
        long reqId = updater.nextRequestId();
        updater.markRequestStarted(action);
        current.remoteUpdate(action, reqId);
        syncPhaseFromUpdater();
        render();
    }

    private void promoteLegacyAndRun(int action) {
        NativeSession current = host.currentSession();
        if (current == null || current.isClosed() || !current.isConnected()) {
            failureMessage = L10n.tr("连接已断开");
            phase = Phase.FAILED;
            render();
            return;
        }
        phase = (action == RemoteHostUpdater.ACTION_START_UPGRADE) ? Phase.DOWNLOADING : Phase.CHECKING;
        render();
        current.promoteHeadlessForLegacyUpdate(ok -> {
            if (!active || host.currentSession() != current || current.isClosed()) return;
            if (!Boolean.TRUE.equals(ok)) {
                failureMessage = L10n.tr("指令发送失败，请重试");
                phase = Phase.FAILED;
                render();
                return;
            }
            legacyPromoted = true;
            sendCommand(action);
        });
    }

    private void triggerStartUpgrade() {
        NativeSession current = host.currentSession();
        if (current == null || current.isClosed()) {
            retryFromScratch();
            return;
        }
        if (!current.supportsHeadlessRemoteUpdate()
                && !(borrowedSession && !current.isNoScreenOnly())
                && !legacyPromoted) {
            promoteLegacyAndRun(RemoteHostUpdater.ACTION_START_UPGRADE);
        } else {
            sendCommand(RemoteHostUpdater.ACTION_START_UPGRADE);
        }
    }

    private void retryAction() {
        NativeSession current = host.currentSession();
        if (current == null || current.isClosed() || !current.isConnected()) {
            retryFromScratch();
            return;
        }
        RemoteHostUpdater updater = host.hostUpdater();
        if (!updater.isSupported()) {
            phase = Phase.UNSUPPORTED;
            render();
            return;
        }
        int action = (lastSentAction == RemoteHostUpdater.ACTION_START_UPGRADE)
                ? RemoteHostUpdater.ACTION_START_UPGRADE
                : RemoteHostUpdater.ACTION_CHECK_ONLY;
        if (!current.supportsHeadlessRemoteUpdate()
                && !(borrowedSession && !current.isNoScreenOnly())
                && !legacyPromoted) {
            promoteLegacyAndRun(action);
        } else {
            sendCommand(action);
        }
    }

    private void retryFromScratch() {
        if (targetId.isEmpty()) return;
        failureMessage = "";
        verifiedMessage = "";
        hostInfoReceived = false;
        checkSent = false;
        legacyPromoted = false;
        legacyRetryConsumed = false;
        lastSentAction = -1;
        phase = Phase.CONNECTING;
        connectionProgressText = RemoteExtendedDisplay.bi("正在重新无画面连接…", "Reconnecting without screen…");
        render();
        host.startHeadlessRemoteUpdateSession(targetId);
    }

    private void cancelAndClose() {
        boolean shouldCloseTemp = !borrowedSession;
        boolean wasReconnecting = (phase == Phase.RECONNECTING);
        dismissDialogOnly();
        active = false;
        borrowedSession = false;
        waitingForPassword = false;
        backgroundWaiting = false;
        phase = Phase.IDLE;
        if (wasReconnecting) {
            host.cancelHomeReconnect();
        }
        if (shouldCloseTemp) {
            host.closeTemporaryRemoteUpdateSession(false);
        }
    }

    private void dismissDialogOnly() {
        if (dialog != null) {
            dismissingProgrammatically = true;
            try {
                dialog.dismiss();
            } finally {
                dismissingProgrammatically = false;
                dialog = null;
            }
        }
        versionText = null;
        statusText = null;
        hintText = null;
        progressBar = null;
    }

    private void showOrUpdateDialog() {
        if (activity.isFinishing() || activity.isDestroyed()) return;
        if (dialog != null && dialog.isShowing()) {
            render();
            return;
        }

        LinearLayout body = ui.column();
        body.setPadding(ui.dp(22), ui.dp(14), ui.dp(22), ui.dp(8));

        versionText = ui.text("", 14, true);
        versionText.setTextColor(ui.ink);
        versionText.setVisibility(View.GONE);
        body.addView(versionText);
        ui.gap(body, 6);

        statusText = ui.text("", 14, false);
        statusText.setTextColor(ui.ink);
        body.addView(statusText);
        ui.gap(body, 10);

        progressBar = new ProgressBar(activity, null, android.R.attr.progressBarStyleHorizontal);
        progressBar.setMax(100);
        progressBar.setIndeterminate(true);
        body.addView(progressBar, ui.size(-1, 14));
        ui.gap(body, 8);

        hintText = ui.text("", 12, false);
        hintText.setTextColor(ui.secondary);
        hintText.setVisibility(View.GONE);
        body.addView(hintText);

        String title = targetTitle + " · " + RemoteExtendedDisplay.bi("检查 / 远程升级", "Check / Remote Update");
        AlertDialog created = new AlertDialog.Builder(activity)
                .setTitle(title)
                .setView(body)
                .setPositiveButton(L10n.tr("确定"), null)
                .setNeutralButton(RemoteExtendedDisplay.bi("打开远控桌面", "Open Remote Desktop"), null)
                .setNegativeButton(L10n.tr("取消"), null)
                .create();
        created.setCanceledOnTouchOutside(false);
        created.setOnCancelListener(d -> {
            if (!dismissingProgrammatically) {
                cancelAndClose();
            }
        });
        created.setOnDismissListener(d -> {
            if (dialog == created) {
                dialog = null;
                versionText = null;
                statusText = null;
                hintText = null;
                progressBar = null;
            }
        });
        dialog = created;
        created.show();
        render();
    }

    void render() {
        if (dialog == null || !dialog.isShowing() || statusText == null || progressBar == null) return;
        RemoteHostUpdater updater = host.hostUpdater();
        RemoteVersionCheck vc = host.versionCheck();
        RemoteHostUpdater.ReconnectTracker tracker = host.reconnectTracker();
        NativeSession current = host.currentSession();
        boolean canPromoteToDesktop = !borrowedSession && current != null && !current.isClosed()
                && current.isConnected() && current.isNoScreenOnly();

        String curVer = !updater.currentVersion().isEmpty() ? updater.currentVersion() : vc.hostVersion();
        String targetVer = updater.targetVersionHint(vc.latestVersion());
        if (!curVer.isEmpty() && !targetVer.isEmpty() && (phase == Phase.AVAILABLE
                || phase == Phase.DOWNLOADING || phase == Phase.VERIFYING
                || phase == Phase.READY_FOR_AUTH || phase == Phase.INSTALLING)) {
            versionText.setText("v" + curVer + "  →  v" + targetVer);
            versionText.setVisibility(View.VISIBLE);
        } else if (!curVer.isEmpty()) {
            versionText.setText(RemoteExtendedDisplay.biFormat("当前版本：v{0}", "Current version: v{0}", curVer));
            versionText.setVisibility(View.VISIBLE);
        } else {
            versionText.setVisibility(View.GONE);
        }

        hintText.setVisibility(View.GONE);
        Button pos = dialog.getButton(AlertDialog.BUTTON_POSITIVE);
        Button neu = dialog.getButton(AlertDialog.BUTTON_NEUTRAL);
        Button neg = dialog.getButton(AlertDialog.BUTTON_NEGATIVE);
        if (pos == null || neu == null || neg == null) return;
        pos.setVisibility(View.GONE);
        neu.setVisibility(View.GONE);
        neg.setVisibility(View.VISIBLE);

        switch (phase) {
            case CONNECTING -> {
                statusText.setText(connectionProgressText.isEmpty()
                        ? RemoteExtendedDisplay.bi("正在无画面连接被控端…", "Connecting without screen…")
                        : connectionProgressText);
                progressBar.setVisibility(View.VISIBLE);
                progressBar.setIndeterminate(true);
                neg.setText(L10n.tr("取消"));
                neg.setOnClickListener(v -> cancelAndClose());
            }
            case CHECKING -> {
                statusText.setText(L10n.tr("正在检查被控端可用更新…"));
                progressBar.setVisibility(View.VISIBLE);
                progressBar.setIndeterminate(true);
                neg.setText(L10n.tr("取消"));
                neg.setOnClickListener(v -> cancelAndClose());
            }
            case UP_TO_DATE -> {
                statusText.setText(!curVer.isEmpty()
                        ? L10n.format("被控端已是最新版本 (v{0})。", curVer)
                        : L10n.tr("被控端已是最新版本。"));
                progressBar.setVisibility(View.GONE);
                pos.setVisibility(View.VISIBLE);
                pos.setText(L10n.tr("关闭"));
                pos.setOnClickListener(v -> cancelAndClose());
                neg.setVisibility(View.GONE);
            }
            case AVAILABLE -> {
                statusText.setText(!targetVer.isEmpty()
                        ? L10n.format("发现新版本 v{0}，点击即可开始升级。", targetVer)
                        : L10n.tr("发现可用新版本，点击即可开始升级。"));
                progressBar.setVisibility(View.GONE);
                String modeHint = (updater.isSilentCapable() && !updater.requiresLocalAuth())
                        ? L10n.tr("被控端支持后台静默升级，安装完成后将自动重启，控制端会自动重连。")
                        : L10n.tr("被控端将先在后台下载并验签更新包，安装时需要在远端桌面确认系统管理员授权。");
                hintText.setText(modeHint);
                hintText.setVisibility(View.VISIBLE);
                pos.setVisibility(View.VISIBLE);
                pos.setText(L10n.tr("立即远程升级"));
                pos.setOnClickListener(v -> triggerStartUpgrade());
                neg.setText(L10n.tr("取消"));
                neg.setOnClickListener(v -> cancelAndClose());
            }
            case DOWNLOADING -> {
                int pct = updater.downloadPercent();
                statusText.setText(L10n.format("正在下载被控端更新包… {0}%", pct));
                progressBar.setVisibility(View.VISIBLE);
                progressBar.setIndeterminate(pct <= 0);
                if (pct > 0) progressBar.setProgress(pct);
                neg.setText(L10n.tr("取消"));
                neg.setOnClickListener(v -> cancelAndClose());
            }
            case VERIFYING -> {
                statusText.setText(L10n.tr("正在校验更新包签名与完整性…"));
                progressBar.setVisibility(View.VISIBLE);
                progressBar.setIndeterminate(true);
                neg.setText(L10n.tr("取消"));
                neg.setOnClickListener(v -> cancelAndClose());
            }
            case READY_FOR_AUTH -> {
                statusText.setText(L10n.tr("更新包已验签就绪，请在远端桌面确认系统管理员授权以继续安装。"));
                progressBar.setVisibility(View.GONE);
                if (canPromoteToDesktop) {
                    pos.setVisibility(View.VISIBLE);
                    pos.setText(RemoteExtendedDisplay.bi("打开远控桌面", "Open Remote Desktop"));
                    pos.setOnClickListener(v -> {
                        dismissDialogOnly();
                        active = false;
                        host.promoteRemoteUpdateToDesktop();
                    });
                }
                neg.setText(L10n.tr("关闭"));
                neg.setOnClickListener(v -> cancelAndClose());
            }
            case INSTALLING -> {
                statusText.setText(L10n.tr("被控端正在静默安装更新…"));
                progressBar.setVisibility(View.VISIBLE);
                progressBar.setIndeterminate(true);
                neg.setText(L10n.tr("取消"));
                neg.setOnClickListener(v -> cancelAndClose());
            }
            case RECONNECTING -> {
                long now = android.os.SystemClock.elapsedRealtime();
                String msg = tracker.isActive()
                        ? tracker.bannerMessage(now)
                        : L10n.tr("被控端正在升级并重启，等待自动重连…");
                statusText.setText(msg);
                hintText.setText(RemoteExtendedDisplay.bi(
                        "将在后台无画面回连验证新版本，验证完成后自动断开临时连接。",
                        "Will verify the new version headlessly and close the temporary connection automatically."));
                hintText.setVisibility(View.VISIBLE);
                progressBar.setVisibility(View.VISIBLE);
                progressBar.setIndeterminate(true);
                pos.setVisibility(View.VISIBLE);
                pos.setText(RemoteExtendedDisplay.bi("后台等待", "Wait in Background"));
                pos.setOnClickListener(v -> {
                    backgroundWaiting = true;
                    dismissDialogOnly();
                });
                neg.setText(L10n.tr("取消重连"));
                neg.setOnClickListener(v -> cancelAndClose());
            }
            case SUCCEEDED, VERSION_UNCHANGED -> {
                statusText.setText(!verifiedMessage.isEmpty()
                        ? verifiedMessage
                        : (phase == Phase.SUCCEEDED
                        ? RemoteExtendedDisplay.bi("被控端已成功完成远程升级。", "Remote host updated successfully.")
                        : RemoteExtendedDisplay.bi("已重新连接至被控端。", "Reconnected to remote host.")));
                progressBar.setVisibility(View.GONE);
                pos.setVisibility(View.VISIBLE);
                pos.setText(L10n.tr("关闭"));
                pos.setOnClickListener(v -> cancelAndClose());
                neg.setVisibility(View.GONE);
            }
            case UNSUPPORTED -> {
                statusText.setText(RemoteExtendedDisplay.bi(
                        "当前被控端版本暂不支持远程自动升级，请升级至最新版被控端或手动更新。",
                        "This remote host version does not support remote automatic updates."));
                progressBar.setVisibility(View.GONE);
                if (canPromoteToDesktop) {
                    pos.setVisibility(View.VISIBLE);
                    pos.setText(RemoteExtendedDisplay.bi("打开远控桌面", "Open Remote Desktop"));
                    pos.setOnClickListener(v -> {
                        dismissDialogOnly();
                        active = false;
                        host.promoteRemoteUpdateToDesktop();
                    });
                }
                neg.setText(L10n.tr("关闭"));
                neg.setOnClickListener(v -> cancelAndClose());
            }
            case FAILED -> {
                String msg = !failureMessage.isEmpty()
                        ? failureMessage
                        : RemoteHostUpdater.failedReasonText(updater.reason());
                statusText.setText(msg);
                progressBar.setVisibility(View.GONE);
                pos.setVisibility(View.VISIBLE);
                pos.setText(L10n.tr("重试"));
                pos.setOnClickListener(v -> retryAction());
                if (canPromoteToDesktop) {
                    neu.setVisibility(View.VISIBLE);
                    neu.setText(RemoteExtendedDisplay.bi("打开远控桌面", "Open Remote Desktop"));
                    neu.setOnClickListener(v -> {
                        dismissDialogOnly();
                        active = false;
                        host.promoteRemoteUpdateToDesktop();
                    });
                }
                neg.setText(L10n.tr("关闭"));
                neg.setOnClickListener(v -> cancelAndClose());
            }
            default -> { }
        }
    }
}
