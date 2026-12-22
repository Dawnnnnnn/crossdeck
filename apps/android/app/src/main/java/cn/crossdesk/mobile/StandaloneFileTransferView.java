package cn.crossdesk.mobile;

import android.text.TextUtils;
import android.view.View;
import android.widget.FrameLayout;
import android.widget.LinearLayout;
import android.widget.TextView;
import java.io.File;
import org.json.JSONObject;

/** Standalone no-screen remote file browser and transfer view with desktop hot-switch. */
@android.annotation.SuppressLint("ViewConstructor")
final class StandaloneFileTransferView extends LinearLayout {
    interface Callbacks {
        void onBack();
        void onPromoteToDesktop();
        void onSendFile();
        void onSaveFile(File file);
    }

    private final NativeSession session;
    private final String deviceId;
    private final TextView peerTitle;
    private final TextView peerSubtitle;
    private final View promoteButton;
    private final SegmentedControl tabs;
    private final LinearLayout browserPane;
    private final LinearLayout transfersPane;
    private final RemoteFileList remoteFileList;
    private final SessionFileList fileList;

    StandaloneFileTransferView(MobileUi ui, NativeSession session, String deviceId,
                               String deviceTitle, Callbacks callbacks) {
        super(ui.context);
        this.session = session;
        this.deviceId = deviceId;
        setOrientation(VERTICAL);

        // Top bar: Back/Disconnect + peer identity + one-tap desktop hot-switch.
        LinearLayout topBar = ui.row();
        topBar.setPadding(ui.dp(12), ui.dp(6), ui.dp(12), ui.dp(6));
        topBar.addView(ui.iconButton("back", L10n.tr("返回"), callbacks::onBack), ui.size(44, 44));

        LinearLayout titleCol = ui.column();
        peerTitle = ui.text("", 16, true);
        peerTitle.setSingleLine();
        peerTitle.setEllipsize(TextUtils.TruncateAt.END);
        titleCol.addView(peerTitle);
        peerSubtitle = ui.text("", 11, false);
        peerSubtitle.setTextColor(ui.secondary);
        peerSubtitle.setSingleLine();
        peerSubtitle.setEllipsize(TextUtils.TruncateAt.END);
        titleCol.addView(peerSubtitle);
        LayoutParams titleParams = new LayoutParams(0, -2, 1);
        titleParams.setMarginStart(ui.dp(8));
        topBar.addView(titleCol, titleParams);

        promoteButton = FileUi.button(ui, "display", L10n.tr("打开远程桌面"),
                ui.blue, FileUi.tint(ui.blue), callbacks::onPromoteToDesktop);
        promoteButton.setPaddingRelative(ui.dp(10), 0, ui.dp(10), 0);
        LayoutParams promoteParams = ui.size(-2, 38);
        promoteParams.setMarginStart(ui.dp(8));
        topBar.addView(promoteButton, promoteParams);
        addView(topBar, ui.size(-1, -2));

        updateDeviceTitle(deviceTitle);

        // Two-tab switcher: default directly to remote file browser; one tap to transfer history / send.
        tabs = new SegmentedControl(ui, new String[]{L10n.tr("远端文件"), transfersTabLabel()},
                0, true, this::showTab);
        tabs.enableSliding();
        LayoutParams tabsParams = ui.size(-1, -2);
        tabsParams.setMargins(ui.dp(16), ui.dp(4), ui.dp(16), ui.dp(10));
        addView(tabs, tabsParams);

        // Content card hosting ListViews directly (never nested inside a ScrollView).
        FrameLayout contentCard = new FrameLayout(ui.context);
        ui.card(contentCard, 18);
        contentCard.setPadding(ui.dp(12), ui.dp(12), ui.dp(12), ui.dp(12));
        LayoutParams cardParams = new LayoutParams(-1, 0, 1);
        cardParams.setMargins(ui.dp(16), 0, ui.dp(16), ui.dp(12));
        addView(contentCard, cardParams);

        browserPane = ui.column();
        remoteFileList = new RemoteFileList(ui, browserPane, session, () -> showTab(1));
        contentCard.addView(browserPane, new FrameLayout.LayoutParams(-1, -1));

        transfersPane = ui.column();
        View sendButton = FileUi.button(ui, "upload", L10n.tr("发送文件"),
                ui.blue, FileUi.tint(ui.blue), callbacks::onSendFile);
        transfersPane.addView(sendButton, ui.size(-1, 46));
        ui.gap(transfersPane, 10);
        fileList = new SessionFileList(ui, session.files, callbacks::onSaveFile, session::retryFile);
        fileList.attach(transfersPane);
        transfersPane.setVisibility(GONE);
        contentCard.addView(transfersPane, new FrameLayout.LayoutParams(-1, -1));

        showTab(0);
        refreshHeaderState();
    }

    private String transfersTabLabel() {
        int count = session.files.size();
        return count == 0 ? L10n.tr("传输记录") : L10n.tr("传输记录") + " (" + count + ")";
    }

    private void refreshHeaderState() {
        boolean connected = !session.isClosed() && session.isConnected();
        promoteButton.setEnabled(connected);
        promoteButton.setAlpha(connected ? 1f : 0.45f);
    }

    void updateDeviceTitle(String deviceTitle) {
        String title = deviceTitle == null ? "" : deviceTitle.trim();
        if (title.isEmpty() || title.equals(deviceId)) {
            peerTitle.setText(L10n.tr("文件传输"));
            peerSubtitle.setText(deviceId.contains(":") ? deviceId : "ID " + deviceId);
        } else {
            peerTitle.setText(title);
            peerSubtitle.setText(deviceId.contains(":") ? deviceId : "ID " + deviceId);
        }
    }

    void showTab(int index) {
        int selected = index == 1 ? 1 : 0;
        tabs.setSelection(selected);
        browserPane.setVisibility(selected == 0 ? VISIBLE : GONE);
        transfersPane.setVisibility(selected == 1 ? VISIBLE : GONE);
        if (selected == 1) fileList.notifyDataSetChanged();
    }

    void onHostInfo() {
        refreshHeaderState();
        remoteFileList.onHostInfo();
    }

    void fileBrowserChanged(JSONObject event) {
        remoteFileList.receive(event);
    }

    void filesChanged() {
        refreshHeaderState();
        fileList.notifyDataSetChanged();
        TextView transferTab = (TextView) tabs.getChildAt(1);
        String label = transfersTabLabel();
        if (!label.contentEquals(transferTab.getText())) transferTab.setText(label);
    }

    void close() {
        remoteFileList.close();
    }
}
