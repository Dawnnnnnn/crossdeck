package cn.crossdesk.mobile;

import android.content.ActivityNotFoundException;
import android.content.Intent;
import android.graphics.Color;
import android.graphics.Typeface;
import android.graphics.drawable.GradientDrawable;
import android.net.Uri;
import android.text.InputType;
import android.text.TextUtils;
import android.view.Gravity;
import android.view.View;
import android.view.inputmethod.EditorInfo;
import android.widget.EditText;
import android.widget.HorizontalScrollView;
import android.widget.LinearLayout;
import android.widget.Switch;
import android.widget.TextView;
import org.json.JSONArray;
import org.json.JSONObject;
import java.util.HashMap;
import java.util.List;
import java.util.Locale;
import java.util.Map;

/** Shared port-forwarding form and live rule manager for standalone tunnel mode and session modal. */
@android.annotation.SuppressLint("ViewConstructor")
final class PortForwardView extends LinearLayout {
    interface Callbacks {
        void onPromoteToDesktop();
        void onCopyLocalOnly(String text);
        void onToast(String message);
    }

    private final MobileUi ui;
    private final NativeSession session;
    private final PortForwardRuleStore store;
    private final String serverKey;
    private final String deviceId;
    private final Callbacks callbacks;

    private final LinearLayout bannerBox;
    private final TextView bannerText;
    private final View promoteButton;
    private final View[] presetButtons = new View[5];
    private final EditText localPortInput;
    private final EditText remoteHostInput;
    private final EditText remotePortInput;
    private final EditText labelInput;
    private final EditText sshUserInput;
    private final Switch autoStartSwitch;
    private final TextView formHintText;
    private final TextView addButton;
    private final TextView rulesCountBadge;
    private final LinearLayout rulesContainer;

    private String formError = "";
    private boolean submitting;
    private String lastRulesDigest = "";

    PortForwardView(MobileUi ui, NativeSession session, PortForwardRuleStore store,
                    String serverKey, String deviceId, String deviceTitle,
                    boolean allowPromoteToDesktop, Callbacks callbacks) {
        super(ui.context);
        this.ui = ui;
        this.session = session;
        this.store = store;
        this.serverKey = serverKey;
        this.deviceId = deviceId;
        this.callbacks = callbacks;
        setOrientation(VERTICAL);

        // Header summary card (peer identity + optional hot-switch to desktop).
        if (allowPromoteToDesktop) {
            LinearLayout headerCard = ui.column();
            headerCard.setPadding(ui.dp(16), ui.dp(14), ui.dp(16), ui.dp(14));
            ui.card(headerCard, 16);
            LinearLayout topRow = ui.row();
            LinearLayout titleCol = ui.column();
            TextView peerTitle = ui.text(deviceTitle.isEmpty() ? deviceId : deviceTitle, 17, true);
            peerTitle.setSingleLine();
            peerTitle.setEllipsize(TextUtils.TruncateAt.END);
            titleCol.addView(peerTitle);
            if (!deviceTitle.isEmpty() && !deviceTitle.equals(deviceId)) {
                ui.gap(titleCol, 3);
                TextView sub = ui.text(deviceId.contains(":") ? deviceId : "ID " + deviceId, 12, false);
                sub.setTextColor(ui.secondary);
                sub.setSingleLine();
                sub.setEllipsize(TextUtils.TruncateAt.END);
                titleCol.addView(sub);
            }
            topRow.addView(titleCol, new LayoutParams(0, -2, 1));
            promoteButton = FileUi.button(ui, "display", L10n.tr("打开远程桌面"),
                    ui.blue, FileUi.tint(ui.blue), callbacks::onPromoteToDesktop);
            LayoutParams promoteParams = ui.size(-2, 40);
            promoteParams.setMarginStart(ui.dp(10));
            promoteButton.setPaddingRelative(ui.dp(12), 0, ui.dp(12), 0);
            topRow.addView(promoteButton, promoteParams);
            headerCard.addView(topRow);
            addView(headerCard, ui.size(-1, -2));
            ui.gap(this, 12);
        } else {
            promoteButton = null;
        }

        // Policy / connection notice banner.
        bannerBox = ui.row();
        bannerBox.setPadding(ui.dp(14), ui.dp(10), ui.dp(14), ui.dp(10));
        bannerText = ui.text("", 13, false);
        bannerText.setLineSpacing(ui.dp(2), 1f);
        bannerText.setAccessibilityLiveRegion(ACCESSIBILITY_LIVE_REGION_POLITE);
        bannerBox.addView(bannerText, new LayoutParams(0, -2, 1));
        bannerBox.setVisibility(GONE);
        LayoutParams bannerParams = ui.size(-1, -2);
        bannerParams.bottomMargin = ui.dp(12);
        addView(bannerBox, bannerParams);

        // Rule creation form card.
        LinearLayout formCard = ui.column();
        formCard.setPadding(ui.dp(16), ui.dp(14), ui.dp(16), ui.dp(16));
        ui.card(formCard, 16);

        TextView presetsTitle = ui.text(L10n.tr("常用预设"), 13, true);
        presetsTitle.setTextColor(ui.secondary);
        formCard.addView(presetsTitle);
        ui.gap(formCard, 8);

        HorizontalScrollView presetScroll = new HorizontalScrollView(ui.context);
        presetScroll.setHorizontalScrollBarEnabled(false);
        LinearLayout presetRow = ui.row();
        String[][] presets = {
                {"SSH (22)", "SSH", "2222", "22"},
                {"RDP (3389)", "RDP", "13389", "3389"},
                {"HTTP (80)", "HTTP", "8080", "80"},
                {"HTTPS (443)", "HTTPS", "8443", "443"},
                {"Web (8080)", "Web", "8080", "8080"},
        };
        for (int i = 0; i < presets.length; i++) {
            String title = presets[i][0];
            String presetLabel = presets[i][1];
            String presetLocal = presets[i][2];
            String presetRemote = presets[i][3];
            TextView pill = ui.text(title, 12, true);
            pill.setTextColor(ui.blue);
            pill.setGravity(Gravity.CENTER);
            pill.setPadding(ui.dp(12), ui.dp(7), ui.dp(12), ui.dp(7));
            pill.setMinHeight(ui.dp(34));
            pill.setBackground(ui.background(ui.accentSurface, 17));
            pill.setClickable(true);
            pill.setFocusable(true);
            pill.setOnClickListener(v -> applyPreset(presetLabel, presetLocal, presetRemote));
            LayoutParams pillParams = ui.size(-2, -2);
            if (i > 0) pillParams.setMarginStart(ui.dp(8));
            presetRow.addView(pill, pillParams);
            presetButtons[i] = pill;
        }
        presetScroll.addView(presetRow);
        formCard.addView(presetScroll, ui.size(-1, -2));
        ui.gap(formCard, 12);

        // Local bind row: 127.0.0.1 : <localPort>
        formCard.addView(fieldLabel(L10n.tr("本地端口")));
        ui.gap(formCard, 5);
        LinearLayout localRow = ui.row();
        TextView loopbackPrefix = ui.text("127.0.0.1:", 15, true);
        loopbackPrefix.setTypeface(Typeface.MONOSPACE);
        loopbackPrefix.setTextColor(ui.secondary);
        loopbackPrefix.setGravity(Gravity.CENTER);
        loopbackPrefix.setPadding(ui.dp(12), 0, ui.dp(12), 0);
        GradientDrawable prefixBg = ui.background(ui.control, 12);
        loopbackPrefix.setBackground(prefixBg);
        localRow.addView(loopbackPrefix, ui.size(-2, 46));
        localPortInput = createInput(L10n.tr("自动 (0)"), InputType.TYPE_CLASS_NUMBER);
        LayoutParams localInputParams = new LayoutParams(0, ui.dp(46), 1);
        localInputParams.setMarginStart(ui.dp(8));
        localRow.addView(localPortInput, localInputParams);
        formCard.addView(localRow, ui.size(-1, -2));
        ui.gap(formCard, 12);

        // Remote target row: <remoteHost> : <remotePort>
        LinearLayout targetRow = ui.row();
        LinearLayout hostCol = ui.column();
        hostCol.addView(fieldLabel(L10n.tr("远端主机")));
        ui.gap(hostCol, 5);
        remoteHostInput = createInput(PortForwardRuleStore.BIND_HOST,
                InputType.TYPE_CLASS_TEXT | InputType.TYPE_TEXT_VARIATION_URI | InputType.TYPE_TEXT_FLAG_NO_SUGGESTIONS);
        remoteHostInput.setImeOptions(remoteHostInput.getImeOptions() | EditorInfo.IME_FLAG_FORCE_ASCII);
        remoteHostInput.setText(PortForwardRuleStore.BIND_HOST);
        hostCol.addView(remoteHostInput, ui.size(-1, 46));
        targetRow.addView(hostCol, new LayoutParams(0, -2, 1.5f));

        LinearLayout remotePortCol = ui.column();
        remotePortCol.addView(fieldLabel(L10n.tr("远端端口")));
        ui.gap(remotePortCol, 5);
        remotePortInput = createInput("22", InputType.TYPE_CLASS_NUMBER);
        remotePortCol.addView(remotePortInput, ui.size(-1, 46));
        LayoutParams remotePortParams = new LayoutParams(0, -2, 1f);
        remotePortParams.setMarginStart(ui.dp(8));
        targetRow.addView(remotePortCol, remotePortParams);
        formCard.addView(targetRow, ui.size(-1, -2));
        ui.gap(formCard, 12);

        // Label + optional SSH user row.
        LinearLayout metaRow = ui.row();
        LinearLayout labelCol = ui.column();
        labelCol.addView(fieldLabel(L10n.tr("备注（可选）")));
        ui.gap(labelCol, 5);
        labelInput = createInput(L10n.tr("例如 SSH"), InputType.TYPE_CLASS_TEXT);
        labelCol.addView(labelInput, ui.size(-1, 46));
        metaRow.addView(labelCol, new LayoutParams(0, -2, 1));

        LinearLayout userCol = ui.column();
        userCol.addView(fieldLabel(L10n.tr("SSH 用户名（可选）")));
        ui.gap(userCol, 5);
        sshUserInput = createInput(L10n.tr("例如 root"),
                InputType.TYPE_CLASS_TEXT | InputType.TYPE_TEXT_VARIATION_VISIBLE_PASSWORD | InputType.TYPE_TEXT_FLAG_NO_SUGGESTIONS);
        sshUserInput.setImeOptions(sshUserInput.getImeOptions() | EditorInfo.IME_FLAG_FORCE_ASCII);
        userCol.addView(sshUserInput, ui.size(-1, 46));
        LayoutParams userParams = new LayoutParams(0, -2, 1);
        userParams.setMarginStart(ui.dp(8));
        metaRow.addView(userCol, userParams);
        formCard.addView(metaRow, ui.size(-1, -2));
        ui.gap(formCard, 10);

        // Auto-start toggle row.
        LinearLayout autoRow = ui.row();
        TextView autoLabel = ui.text(L10n.tr("连接时自动启动"), 14, false);
        autoRow.addView(autoLabel, new LayoutParams(0, -2, 1));
        autoStartSwitch = new Switch(ui.context);
        autoStartSwitch.setContentDescription(L10n.tr("连接时自动启动"));
        autoRow.addView(autoStartSwitch);
        formCard.addView(autoRow, ui.size(-1, 44));

        // Security hint or validation error.
        formHintText = ui.text("", 12, false);
        formHintText.setLineSpacing(ui.dp(2), 1f);
        formHintText.setAccessibilityLiveRegion(ACCESSIBILITY_LIVE_REGION_POLITE);
        formCard.addView(formHintText, ui.size(-1, -2));
        ui.gap(formCard, 12);

        addButton = ui.primary(L10n.tr("添加并启动"), this::submitRule);
        formCard.addView(addButton, ui.size(-1, 46));
        addView(formCard, ui.size(-1, -2));
        ui.gap(this, 14);

        // Rules list card.
        LinearLayout listCard = ui.column();
        listCard.setPadding(ui.dp(16), ui.dp(14), ui.dp(16), ui.dp(14));
        ui.card(listCard, 16);

        LinearLayout listHeader = ui.row();
        listHeader.addView(ui.text(L10n.tr("转发规则"), 16, true), new LayoutParams(0, -2, 1));
        rulesCountBadge = ui.text("0", 12, true);
        rulesCountBadge.setTextColor(ui.secondary);
        rulesCountBadge.setPadding(ui.dp(9), ui.dp(3), ui.dp(9), ui.dp(3));
        rulesCountBadge.setBackground(ui.background(ui.control, 10));
        listHeader.addView(rulesCountBadge);
        listCard.addView(listHeader);
        ui.gap(listCard, 10);

        rulesContainer = ui.column();
        listCard.addView(rulesContainer, ui.size(-1, -2));
        addView(listCard, ui.size(-1, -2));

        refresh();
    }

    private TextView fieldLabel(String text) {
        TextView label = ui.text(text, 12, false);
        label.setTextColor(ui.secondary);
        return label;
    }

    private EditText createInput(String hint, int inputType) {
        EditText input = new EditText(ui.context);
        input.setHint(hint);
        input.setContentDescription(hint);
        input.setInputType(inputType);
        input.setSingleLine(true);
        input.setTextSize(15);
        input.setTextColor(ui.ink);
        input.setHintTextColor(ui.secondary);
        input.setPadding(ui.dp(12), 0, ui.dp(12), 0);
        input.setBackground(ui.fieldBackground());
        input.setImportantForAutofill(View.IMPORTANT_FOR_AUTOFILL_NO);
        return input;
    }

    private boolean tunnelAvailable() {
        return session != null && !session.isClosed() && session.isConnected()
                && session.hasHostInfo() && session.supportsPortForward()
                && session.isPortForwardAllowed();
    }

    private void applyPreset(String label, String suggestedLocal, String remotePort) {
        if (!tunnelAvailable()) return;
        formError = "";
        labelInput.setText(label);
        localPortInput.setText(suggestedLocal);
        remotePortInput.setText(remotePort);
        if (!session.isPortForwardLanAllowed()
                || remoteHostInput.getText().toString().trim().isEmpty()) {
            remoteHostInput.setText(PortForwardRuleStore.BIND_HOST);
        }
        renderFormState();
    }

    private void submitRule() {
        if (!tunnelAvailable() || submitting) return;
        int localPort = PortForwardRuleStore.parsePort(localPortInput.getText().toString(), true);
        if (localPort < 0) {
            formError = L10n.tr("端口范围须为 1–65535");
            renderFormState();
            return;
        }
        int remotePort = PortForwardRuleStore.parsePort(remotePortInput.getText().toString(), false);
        if (remotePort < 0) {
            formError = L10n.tr("端口范围须为 1–65535");
            renderFormState();
            return;
        }
        String label = labelInput.getText().toString().trim();
        if (!PortForwardRuleStore.isValidLabel(label)) {
            formError = L10n.tr("保存失败，请重试");
            renderFormState();
            return;
        }
        boolean lanAllowed = session.isPortForwardLanAllowed();
        String targetHost = lanAllowed ? remoteHostInput.getText().toString().trim()
                : PortForwardRuleStore.BIND_HOST;
        if (targetHost.isEmpty()) targetHost = PortForwardRuleStore.BIND_HOST;
        if (!PortForwardRuleStore.isValidRemoteHost(targetHost)) {
            formError = L10n.tr("无效的远端主机地址");
            renderFormState();
            return;
        }
        if (!lanAllowed && !PortForwardRuleStore.isLoopbackHost(targetHost)) {
            formError = L10n.tr("远端拒绝访问该目标地址");
            renderFormState();
            return;
        }
        String sshUser = sshUserInput.getText().toString().trim();
        if (!PortForwardRuleStore.isValidSshUser(sshUser)) {
            formError = L10n.tr("无效的 SSH 用户名");
            renderFormState();
            return;
        }
        List<PortForwardRuleStore.Rule> existing = store.list(serverKey, deviceId);
        if (existing.size() >= PortForwardRuleStore.MAX_RULES_PER_DEVICE) {
            formError = L10n.tr("已达到单设备规则数量上限");
            renderFormState();
            return;
        }

        PortForwardRuleStore.Rule rule = new PortForwardRuleStore.Rule(
                PortForwardRuleStore.generateRuleId(),
                label,
                localPort,
                targetHost,
                remotePort,
                sshUser,
                autoStartSwitch.isChecked());

        formError = "";
        submitting = true;
        renderFormState();

        session.addPortForwardRule(rule, response -> {
            submitting = false;
            if (response != null && response.optBoolean("ok")) {
                if (!store.upsert(serverKey, deviceId, rule)) {
                    session.removePortForwardRule(rule.id, null);
                    formError = L10n.tr("保存失败，请重试");
                } else {
                    formError = "";
                    labelInput.setText("");
                    localPortInput.setText("");
                    remotePortInput.setText("");
                    sshUserInput.setText("");
                    autoStartSwitch.setChecked(false);
                    if (!session.isPortForwardLanAllowed()) {
                        remoteHostInput.setText(PortForwardRuleStore.BIND_HOST);
                    }
                }
            } else {
                String code = response == null ? "engine_unavailable" : response.optString("error", "");
                formError = localizeError(code);
            }
            lastRulesDigest = "";
            refresh();
        });
    }

    private void renderFormState() {
        boolean connected = session != null && !session.isClosed() && session.isConnected();
        boolean hasInfo = session != null && session.hasHostInfo();
        boolean supported = session != null && session.supportsPortForward();
        boolean allowed = session != null && session.isPortForwardAllowed();
        boolean lanAllowed = session != null && session.isPortForwardLanAllowed();
        boolean available = tunnelAvailable();

        if (promoteButton != null) {
            promoteButton.setEnabled(connected);
            promoteButton.setAlpha(connected ? 1f : 0.45f);
        }

        // Update notice banner.
        String notice = "";
        boolean isError = false;
        if (!connected) {
            notice = L10n.tr("连接已断开，请重新连接以继续端口转发。");
            isError = true;
        } else if (!hasInfo) {
            notice = L10n.tr("正在获取远端端口转发策略…");
        } else if (!supported) {
            notice = L10n.tr("当前远端版本不支持端口转发。");
            isError = true;
        } else if (!allowed) {
            notice = L10n.tr("被控端已关闭端口转发功能。");
            isError = true;
        }
        if (notice.isEmpty()) {
            bannerBox.setVisibility(GONE);
        } else {
            bannerBox.setVisibility(VISIBLE);
            bannerText.setText(notice);
            bannerText.setTextColor(isError ? ui.red : ui.blue);
            bannerBox.setBackground(ui.background(isError ? ui.errorSurface : ui.accentSurface, 12));
        }

        for (View preset : presetButtons) {
            preset.setEnabled(available);
            preset.setAlpha(available ? 1f : 0.45f);
        }
        localPortInput.setEnabled(available);
        remotePortInput.setEnabled(available);
        labelInput.setEnabled(available);
        sshUserInput.setEnabled(available);
        autoStartSwitch.setEnabled(available);
        remoteHostInput.setEnabled(available && lanAllowed);
        if (!lanAllowed && !PortForwardRuleStore.BIND_HOST.equals(remoteHostInput.getText().toString())) {
            remoteHostInput.setText(PortForwardRuleStore.BIND_HOST);
        }
        addButton.setEnabled(available && !submitting);
        addButton.setAlpha(available && !submitting ? 1f : 0.45f);

        if (!formError.isEmpty()) {
            formHintText.setText(formError);
            formHintText.setTextColor(ui.red);
        } else {
            String hint = L10n.tr("本地监听仅绑定 127.0.0.1。");
            if (!lanAllowed) hint = hint + " " + L10n.tr("远端当前仅允许转发至本机 127.0.0.1。");
            formHintText.setText(hint);
            formHintText.setTextColor(ui.secondary);
        }
    }

    void refresh() {
        renderFormState();

        List<PortForwardRuleStore.Rule> saved = store.list(serverKey, deviceId);
        Map<String, JSONObject> liveMap = new HashMap<>();
        JSONObject snapshot = session == null ? null : session.portForwardSnapshot();
        JSONArray liveRules = snapshot == null ? null : snapshot.optJSONArray("rules");
        if (liveRules != null) {
            for (int i = 0; i < liveRules.length(); i++) {
                JSONObject item = liveRules.optJSONObject(i);
                if (item != null && !item.optString("id").isEmpty()) {
                    liveMap.put(item.optString("id"), item);
                }
            }
        }

        boolean available = tunnelAvailable();
        StringBuilder digest = new StringBuilder();
        digest.append(available ? '1' : '0').append('|').append(saved.size());
        for (PortForwardRuleStore.Rule rule : saved) {
            JSONObject live = liveMap.get(rule.id);
            digest.append('|').append(rule.id).append(':').append(rule.label)
                    .append(':').append(rule.localPort).append(':').append(rule.remoteHost)
                    .append(':').append(rule.remotePort).append(':').append(rule.sshUser)
                    .append(':').append(rule.autoStart ? '1' : '0');
            if (live != null) {
                digest.append('#').append(live.optInt("state", 0))
                        .append(':').append(live.optInt("bound_local_port", 0))
                        .append(':').append(live.optInt("active_connections", 0))
                        .append(':').append(live.optLong("bytes_sent", 0))
                        .append(':').append(live.optLong("bytes_received", 0))
                        .append(':').append(live.optString("error", ""));
            }
        }
        String currentDigest = digest.toString();
        if (currentDigest.equals(lastRulesDigest)) return;
        lastRulesDigest = currentDigest;

        rulesCountBadge.setText(String.valueOf(saved.size()));
        rulesContainer.removeAllViews();

        if (saved.isEmpty()) {
            LinearLayout empty = ui.column();
            empty.setGravity(Gravity.CENTER);
            empty.setPadding(ui.dp(12), ui.dp(24), ui.dp(12), ui.dp(20));
            empty.addView(ui.icon("tunnel", ui.mutedIcon), ui.size(30, 30));
            ui.gap(empty, 10);
            TextView emptyTitle = ui.text(L10n.tr("暂无端口转发规则"), 15, true);
            emptyTitle.setGravity(Gravity.CENTER);
            empty.addView(emptyTitle);
            ui.gap(empty, 6);
            TextView emptyHint = ui.text(L10n.tr("点击上方预设或填写本地与远端端口即可开始转发。"), 12, false);
            emptyHint.setTextColor(ui.secondary);
            emptyHint.setGravity(Gravity.CENTER);
            empty.addView(emptyHint);
            rulesContainer.addView(empty, ui.size(-1, -2));
            return;
        }

        for (int i = 0; i < saved.size(); i++) {
            PortForwardRuleStore.Rule rule = saved.get(i);
            View rowCard = buildRuleCard(rule, liveMap.get(rule.id), available);
            LayoutParams lp = ui.size(-1, -2);
            if (i > 0) lp.topMargin = ui.dp(10);
            rulesContainer.addView(rowCard, lp);
        }
    }

    private View buildRuleCard(PortForwardRuleStore.Rule rule, JSONObject live, boolean available) {
        int state = live == null ? 0 : live.optInt("state", 0);
        int boundPort = live == null ? 0 : live.optInt("bound_local_port", 0);
        int effectivePort = boundPort > 0 ? boundPort : rule.localPort;
        int activeConnections = live == null ? 0 : live.optInt("active_connections", 0);
        long bytesSent = live == null ? 0L : live.optLong("bytes_sent", 0L);
        long bytesReceived = live == null ? 0L : live.optLong("bytes_received", 0L);
        String errorCode = live == null ? "" : live.optString("error", "");
        boolean listening = state == 1;

        LinearLayout card = ui.column();
        card.setPadding(ui.dp(12), ui.dp(12), ui.dp(12), ui.dp(12));
        GradientDrawable bg = ui.background(ui.input, 12);
        bg.setStroke(ui.dp(state == 2 ? 1f : 0.5f), state == 2 ? ui.red : ui.line);
        card.setBackground(bg);

        String mapping = PortForwardRuleStore.BIND_HOST + ":"
                + (effectivePort > 0 ? String.valueOf(effectivePort) : L10n.tr("自动 (0)"))
                + " → " + rule.remoteHost + ":" + rule.remotePort;

        // Top row: status dot + title + status badge + Start/Stop + Delete.
        LinearLayout top = ui.row();
        View dot = new View(ui.context);
        int dotColor = state == 1 ? ui.green : state == 2 ? ui.red : ui.mutedIcon;
        dot.setBackground(ui.background(dotColor, 5));
        LayoutParams dotParams = ui.size(9, 9);
        dotParams.setMarginEnd(ui.dp(8));
        top.addView(dot, dotParams);

        TextView name = ui.text(rule.label.isEmpty() ? mapping : rule.label, 15, true);
        name.setSingleLine();
        name.setEllipsize(TextUtils.TruncateAt.END);
        top.addView(name, new LayoutParams(0, -2, 1));

        String statusLabel = state == 1 ? L10n.tr("监听中")
                : state == 2 ? L10n.tr("异常") : L10n.tr("已停止");
        TextView pill = ui.text(statusLabel, 11, true);
        pill.setTextColor(state == 1 ? ui.green : state == 2 ? ui.red : ui.secondary);
        pill.setPadding(ui.dp(8), ui.dp(3), ui.dp(8), ui.dp(3));
        pill.setBackground(ui.background(
                state == 1 ? ui.successSurface : state == 2 ? ui.errorSurface : ui.control, 10));
        LayoutParams pillParams = ui.size(-2, -2);
        pillParams.setMarginStart(ui.dp(8));
        top.addView(pill, pillParams);
        card.addView(top);
        ui.gap(card, 6);

        // Mapping & metadata line.
        StringBuilder details = new StringBuilder(mapping);
        if (!rule.sshUser.isEmpty()) details.append(" · ").append(rule.sshUser);
        if (rule.autoStart) details.append(" · ").append(L10n.tr("连接时自动启动"));
        TextView mappingView = ui.text(details.toString(), 12, false);
        mappingView.setTypeface(Typeface.MONOSPACE);
        mappingView.setTextColor(ui.secondary);
        mappingView.setTextIsSelectable(true);
        card.addView(mappingView);

        // Active connection + byte transfer stats.
        if (state != 2 && (activeConnections > 0 || bytesSent > 0 || bytesReceived > 0)) {
            ui.gap(card, 4);
            String metrics = activeConnections + " " + L10n.tr("活跃连接")
                    + " · ↑ " + formatBytes(bytesSent) + "  ↓ " + formatBytes(bytesReceived);
            TextView metricsView = ui.text(metrics, 12, false);
            metricsView.setTextColor(ui.secondary);
            metricsView.setFontFeatureSettings("tnum");
            card.addView(metricsView);
        }

        // Error line if any.
        if (!errorCode.isEmpty()) {
            ui.gap(card, 4);
            TextView errView = ui.text(localizeError(errorCode), 12, false);
            errView.setTextColor(ui.red);
            card.addView(errView);
        }

        ui.gap(card, 10);

        // Action row (horizontal scroll prevents cramped buttons on narrow screens or verbose locales).
        HorizontalScrollView actionScroll = new HorizontalScrollView(ui.context);
        actionScroll.setHorizontalScrollBarEnabled(false);
        LinearLayout actions = ui.row();

        boolean isSsh = PortForwardRuleStore.isSshRule(rule.remotePort, rule.sshUser);
        String browserScheme = PortForwardRuleStore.browserScheme(rule.remotePort);

        if (isSsh) {
            actions.addView(actionChip(L10n.tr("打开终端"), Color.WHITE, ui.primaryFill,
                    listening && boundPort > 0, () -> openSshTerminal(boundPort, rule.sshUser)));
            actions.addView(actionChip(L10n.tr("复制 SSH"), ui.blue, ui.accentSurface,
                    effectivePort > 0, () -> copySshCommand(effectivePort, rule.sshUser)), chipGap());
        } else {
            actions.addView(actionChip(L10n.tr("复制地址"), ui.blue, ui.accentSurface,
                    effectivePort > 0, () -> copyAddress(effectivePort)));
        }
        if (!browserScheme.isEmpty()) {
            actions.addView(actionChip(L10n.tr("在浏览器打开"), ui.blue, ui.accentSurface,
                    listening && boundPort > 0, () -> openBrowser(browserScheme, boundPort)), chipGap());
        }

        actions.addView(actionChip(
                listening ? L10n.tr("停止") : L10n.tr("启动"),
                listening ? ui.warning : ui.green,
                listening ? ui.warningSurface : ui.successSurface,
                listening || available,
                () -> toggleRule(rule, !listening)), chipGap());

        actions.addView(actionChip(L10n.tr("删除"), ui.red, ui.errorSurface,
                true, () -> deleteRule(rule)), chipGap());

        actionScroll.addView(actions);
        card.addView(actionScroll, ui.size(-1, -2));
        return card;
    }

    private LayoutParams chipGap() {
        LayoutParams p = ui.size(-2, -2);
        p.setMarginStart(ui.dp(8));
        return p;
    }

    private TextView actionChip(String label, int textColor, int fillColor,
                                boolean enabled, Runnable click) {
        TextView chip = ui.text(label, 12, true);
        chip.setTextColor(textColor);
        chip.setGravity(Gravity.CENTER);
        chip.setPadding(ui.dp(12), ui.dp(7), ui.dp(12), ui.dp(7));
        chip.setMinHeight(ui.dp(34));
        chip.setBackground(ui.background(fillColor, 10));
        chip.setEnabled(enabled);
        chip.setAlpha(enabled ? 1f : 0.4f);
        chip.setClickable(enabled);
        chip.setFocusable(enabled);
        if (enabled) chip.setOnClickListener(v -> click.run());
        return chip;
    }

    private void toggleRule(PortForwardRuleStore.Rule rule, boolean start) {
        if (session == null || session.isClosed()) return;
        if (!start) {
            session.stopPortForwardRule(rule.id, ok -> {
                lastRulesDigest = "";
                refresh();
            });
            return;
        }
        if (!tunnelAvailable()) return;
        session.startPortForwardRule(rule, response -> {
            if (response != null && !response.optBoolean("ok")) {
                callbacks.onToast(localizeError(response.optString("error", "")));
            }
            lastRulesDigest = "";
            refresh();
        });
    }

    private void deleteRule(PortForwardRuleStore.Rule rule) {
        store.remove(serverKey, deviceId, rule.id);
        if (session != null && !session.isClosed()) {
            session.removePortForwardRule(rule.id, ok -> {
                lastRulesDigest = "";
                refresh();
            });
        } else {
            lastRulesDigest = "";
            refresh();
        }
    }

    private void copySshCommand(int port, String sshUser) {
        String command = PortForwardRuleStore.buildSshCommand(port, sshUser);
        if (command.isEmpty()) {
            callbacks.onToast(L10n.tr("无效的 SSH 用户名"));
            return;
        }
        callbacks.onCopyLocalOnly(command);
        callbacks.onToast(L10n.tr("已复制到剪贴板"));
    }

    private void copyAddress(int port) {
        String address = PortForwardRuleStore.buildAddress(port);
        if (address.isEmpty()) return;
        callbacks.onCopyLocalOnly(address);
        callbacks.onToast(L10n.tr("已复制到剪贴板"));
    }

    private void openSshTerminal(int boundPort, String sshUser) {
        String uriText = PortForwardRuleStore.buildSshUri(boundPort, sshUser);
        String command = PortForwardRuleStore.buildSshCommand(boundPort, sshUser);
        if (uriText.isEmpty() || command.isEmpty()) {
            callbacks.onToast(L10n.tr("无效的 SSH 用户名"));
            return;
        }
        try {
            Intent intent = new Intent(Intent.ACTION_VIEW, Uri.parse(uriText));
            intent.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
            ui.context.startActivity(intent);
        } catch (ActivityNotFoundException | SecurityException error) {
            callbacks.onCopyLocalOnly(command);
            callbacks.onToast(L10n.tr("未检测到可用终端，已复制 SSH 命令"));
        }
    }

    private void openBrowser(String scheme, int boundPort) {
        if (scheme.isEmpty() || !PortForwardRuleStore.isValidRemotePort(boundPort)) return;
        String url = scheme + "://" + PortForwardRuleStore.BIND_HOST + ":" + boundPort;
        try {
            Intent intent = new Intent(Intent.ACTION_VIEW, Uri.parse(url));
            intent.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
            ui.context.startActivity(intent);
        } catch (ActivityNotFoundException | SecurityException error) {
            callbacks.onCopyLocalOnly(url);
            callbacks.onToast(L10n.tr("未检测到可用浏览器，已复制地址"));
        }
    }

    private static String formatBytes(long bytes) {
        String[] units = {"B", "KB", "MB", "GB", "TB"};
        double value = Math.max(0L, bytes);
        int unit = 0;
        while (value >= 1024.0 && unit < units.length - 1) {
            value /= 1024.0;
            unit++;
        }
        return unit == 0
                ? String.format(Locale.US, "%.0f %s", value, units[unit])
                : String.format(Locale.US, "%.1f %s", value, units[unit]);
    }

    private static String localizeError(String code) {
        if (code == null || code.isEmpty()) return L10n.tr("连接失败");
        return switch (code) {
            case "port_in_use" -> L10n.tr("本地端口已被占用");
            case "policy_denied" -> L10n.tr("被控端已关闭端口转发功能。");
            case "unsupported" -> L10n.tr("当前远端版本不支持端口转发。");
            case "target_forbidden" -> L10n.tr("远端拒绝访问该目标地址");
            case "limit_exceeded" -> L10n.tr("已达到单设备规则数量上限");
            case "save_failed", "invalid_device", "not_found" -> L10n.tr("保存失败，请重试");
            case "invalid_rule" -> L10n.tr("无效的远端主机地址");
            case "connect_refused", "connect_timeout" -> L10n.tr("无法连接目标端口");
            default -> L10n.tr("连接失败");
        };
    }
}
