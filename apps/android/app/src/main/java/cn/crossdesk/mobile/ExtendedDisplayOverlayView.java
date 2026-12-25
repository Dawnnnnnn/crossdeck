package cn.crossdesk.mobile;

import android.app.AlertDialog;
import android.content.Context;
import android.content.res.ColorStateList;
import android.graphics.Color;
import android.graphics.Typeface;
import android.graphics.drawable.GradientDrawable;
import android.os.Handler;
import android.os.Looper;
import android.text.TextUtils;
import android.view.Gravity;
import android.view.View;
import android.widget.FrameLayout;
import android.widget.LinearLayout;
import android.widget.ProgressBar;
import android.widget.TextView;

/**
 * Minimal immersive overlay for Extended Display mode:
 * - Centered loading card while provisioning the virtual display.
 * - Top-center collapsible floating capsule to switch placement, toggle
 *   reverse touch/input, inspect resolution/refresh rate, and cleanly exit.
 */
@android.annotation.SuppressLint("ViewConstructor")
final class ExtendedDisplayOverlayView extends FrameLayout {
    interface Callbacks {
        void onChangePlacement(int placement);
        void onToggleAllowInput(boolean allowInput);
        void onDisconnect();
    }

    private static final long AUTO_COLLAPSE_MS = 3500L;

    private final MobileUi ui;
    private final Callbacks callbacks;
    private final Handler main = new Handler(Looper.getMainLooper());

    private final LinearLayout loadingCard;
    private final TextView loadingText;
    private final TextView collapsedPill;
    private final LinearLayout expandedBar;
    private final TextView infoLabel;
    private final TextView placementButton;
    private final TextView inputToggleButton;

    private int currentPlacement = RemoteExtendedDisplay.PLACEMENT_RIGHT;
    private int currentWidth;
    private int currentHeight;
    private int currentRefreshRate = 60;
    private int currentDpiPercent;
    private boolean currentAllowInput = true;
    private boolean active;
    private boolean expanded = true;
    private AlertDialog placementDialog;

    private final Runnable autoCollapse = () -> {
        if (active && expanded) {
            setExpanded(false);
        }
    };

    ExtendedDisplayOverlayView(Context context, MobileUi ui, RemoteExtendedDisplay.Config initial,
                               Callbacks callbacks) {
        super(context);
        this.ui = ui;
        this.callbacks = callbacks;
        if (initial != null) {
            currentPlacement = initial.placement;
            currentWidth = initial.width;
            currentHeight = initial.height;
            currentRefreshRate = initial.refreshRate;
            currentDpiPercent = initial.dpiPercent;
            currentAllowInput = initial.allowInput;
        }
        setClipChildren(false);
        setClipToPadding(false);

        // 1. Centered provisioning/status card (hidden once active).
        loadingCard = ui.column();
        loadingCard.setGravity(Gravity.CENTER_HORIZONTAL);
        loadingCard.setPadding(ui.dp(24), ui.dp(20), ui.dp(24), ui.dp(16));
        GradientDrawable cardBg = new GradientDrawable();
        cardBg.setColor(0xE61C1E22);
        cardBg.setCornerRadius(ui.dp(18));
        cardBg.setStroke(Math.max(1, ui.dp(0.75f)), 0x44FFFFFF);
        loadingCard.setBackground(cardBg);

        ProgressBar spinner = new ProgressBar(context);
        spinner.setIndeterminateTintList(ColorStateList.valueOf(0xFF6BA6FF));
        loadingCard.addView(spinner, ui.size(32, 32));
        ui.gap(loadingCard, 12);

        loadingText = ui.text(
                RemoteExtendedDisplay.bi("正在准备 Windows 虚拟拓展屏…", "Preparing Windows virtual extended display…"),
                14, false);
        loadingText.setTextColor(Color.WHITE);
        loadingText.setGravity(Gravity.CENTER);
        loadingCard.addView(loadingText);
        ui.gap(loadingCard, 12);

        TextView cancelBtn = pillButton(L10n.tr("取消"), 0x33FFFFFF, Color.WHITE, callbacks::onDisconnect);
        loadingCard.addView(cancelBtn);

        FrameLayout.LayoutParams loadingLp = new FrameLayout.LayoutParams(-2, -2, Gravity.CENTER);
        addView(loadingCard, loadingLp);

        // 2. Top-center collapsed translucent pill.
        collapsedPill = new TextView(context);
        collapsedPill.setTextColor(0xEBFFFFFF);
        collapsedPill.setTextSize(12);
        collapsedPill.setTypeface(null, Typeface.BOLD);
        collapsedPill.setGravity(Gravity.CENTER);
        collapsedPill.setSingleLine(true);
        collapsedPill.setPadding(ui.dp(12), ui.dp(5), ui.dp(12), ui.dp(5));
        GradientDrawable pillBg = new GradientDrawable();
        pillBg.setColor(0x8C181A1E);
        pillBg.setCornerRadius(ui.dp(14));
        pillBg.setStroke(Math.max(1, ui.dp(0.5f)), 0x40FFFFFF);
        collapsedPill.setBackground(pillBg);
        collapsedPill.setOnClickListener(v -> {
            setExpanded(true);
            scheduleAutoCollapse();
        });
        FrameLayout.LayoutParams collapsedLp = new FrameLayout.LayoutParams(-2, -2, Gravity.TOP | Gravity.CENTER_HORIZONTAL);
        collapsedLp.topMargin = ui.dp(8);
        addView(collapsedPill, collapsedLp);

        // 3. Top-center expanded translucent floating bar.
        expandedBar = ui.row();
        expandedBar.setPadding(ui.dp(10), ui.dp(6), ui.dp(8), ui.dp(6));
        GradientDrawable barBg = new GradientDrawable();
        barBg.setColor(0xD9181A1E);
        barBg.setCornerRadius(ui.dp(20));
        barBg.setStroke(Math.max(1, ui.dp(0.75f)), 0x3DFFFFFF);
        expandedBar.setBackground(barBg);

        infoLabel = ui.text("", 12, true);
        infoLabel.setTextColor(0xE0FFFFFF);
        infoLabel.setSingleLine(true);
        infoLabel.setEllipsize(TextUtils.TruncateAt.END);
        infoLabel.setPadding(ui.dp(4), 0, ui.dp(8), 0);
        expandedBar.addView(infoLabel);

        placementButton = pillButton("", 0x26FFFFFF, Color.WHITE, this::showPlacementPicker);
        expandedBar.addView(placementButton, marginStart(6));

        inputToggleButton = pillButton("", 0x26FFFFFF, Color.WHITE, () -> {
            boolean next = !currentAllowInput;
            currentAllowInput = next;
            refreshLabels();
            scheduleAutoCollapse();
            callbacks.onToggleAllowInput(next);
        });
        expandedBar.addView(inputToggleButton, marginStart(6));

        TextView exitButton = pillButton(
                RemoteExtendedDisplay.bi("退出拓展屏", "Exit"),
                0xFFD63026, Color.WHITE, callbacks::onDisconnect);
        expandedBar.addView(exitButton, marginStart(6));

        TextView collapseButton = pillButton("▴", 0x1FFFFFFF, 0xCCFFFFFF, () -> setExpanded(false));
        expandedBar.addView(collapseButton, marginStart(6));

        FrameLayout.LayoutParams barLp = new FrameLayout.LayoutParams(-2, -2, Gravity.TOP | Gravity.CENTER_HORIZONTAL);
        barLp.topMargin = ui.dp(8);
        barLp.leftMargin = ui.dp(10);
        barLp.rightMargin = ui.dp(10);
        addView(expandedBar, barLp);

        setExpanded(true);
        refreshLabels();
    }

    private LinearLayout.LayoutParams marginStart(int dpValue) {
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(-2, -2);
        lp.setMarginStart(ui.dp(dpValue));
        return lp;
    }

    private TextView pillButton(String label, int fillColor, int textColor, Runnable onClick) {
        TextView btn = new TextView(getContext());
        btn.setText(label);
        btn.setTextSize(12);
        btn.setTypeface(null, Typeface.BOLD);
        btn.setTextColor(textColor);
        btn.setGravity(Gravity.CENTER);
        btn.setSingleLine(true);
        btn.setMinHeight(ui.dp(30));
        btn.setPadding(ui.dp(10), ui.dp(4), ui.dp(10), ui.dp(4));
        GradientDrawable bg = new GradientDrawable();
        bg.setColor(fillColor);
        bg.setCornerRadius(ui.dp(14));
        btn.setBackground(bg);
        btn.setClickable(true);
        btn.setFocusable(true);
        btn.setOnClickListener(v -> onClick.run());
        return btn;
    }

    private void showPlacementPicker() {
        main.removeCallbacks(autoCollapse);
        dismissDialogs();
        String[] labels = RemoteExtendedDisplay.placementLabels();
        AlertDialog dialog = new AlertDialog.Builder(getContext())
                .setTitle(RemoteExtendedDisplay.bi("相对主机位置", "Position Relative to Host"))
                .setSingleChoiceItems(labels, currentPlacement, (d, which) -> {
                    d.dismiss();
                    if (which != currentPlacement) {
                        currentPlacement = which;
                        refreshLabels();
                        callbacks.onChangePlacement(which);
                    }
                })
                .setNegativeButton(L10n.tr("取消"), null)
                .create();
        placementDialog = dialog;
        dialog.setOnDismissListener(d -> {
            if (placementDialog == dialog) placementDialog = null;
            scheduleAutoCollapse();
        });
        dialog.show();
    }

    private void dismissDialogs() {
        if (placementDialog != null) {
            placementDialog.dismiss();
            placementDialog = null;
        }
    }

    private void setExpanded(boolean value) {
        expanded = value;
        main.removeCallbacks(autoCollapse);
        expandedBar.setVisibility(value ? VISIBLE : GONE);
        collapsedPill.setVisibility(value ? GONE : VISIBLE);
    }

    private void scheduleAutoCollapse() {
        main.removeCallbacks(autoCollapse);
        if (active && expanded) {
            main.postDelayed(autoCollapse, AUTO_COLLAPSE_MS);
        }
    }

    void setLoadingMessage(String text) {
        active = false;
        main.removeCallbacks(autoCollapse);
        loadingText.setText(text);
        loadingCard.setVisibility(VISIBLE);
        setExpanded(true);
    }

    void applyStatus(RemoteExtendedDisplay.Status status) {
        if (status == null) return;
        currentPlacement = status.placement;
        if (status.appliedWidth > 0 && status.appliedHeight > 0) {
            currentWidth = status.appliedWidth;
            currentHeight = status.appliedHeight;
        }
        if (status.refreshRate > 0) {
            currentRefreshRate = status.refreshRate;
        }
        if (status.dpiPercent > 0) {
            currentDpiPercent = status.dpiPercent;
        }
        if (status.state == RemoteExtendedDisplay.State.ACTIVE) {
            currentAllowInput = status.allowInput;
            active = true;
            loadingCard.setVisibility(GONE);
            refreshLabels();
            scheduleAutoCollapse();
        } else if (status.state == RemoteExtendedDisplay.State.PROVISIONING) {
            setLoadingMessage(RemoteExtendedDisplay.bi("正在创建 Windows 虚拟拓展屏…",
                    "Creating Windows virtual extended display…"));
        } else if (status.state == RemoteExtendedDisplay.State.STOPPING) {
            setLoadingMessage(RemoteExtendedDisplay.bi("正在退出拓展屏…", "Exiting extended display…"));
        }
        refreshLabels();
    }

    void onVideoSize(int width, int height) {
        if (width > 0 && height > 0) {
            currentWidth = width;
            currentHeight = height;
            if (active) loadingCard.setVisibility(GONE);
            refreshLabels();
        }
    }

    void release() {
        main.removeCallbacks(autoCollapse);
        dismissDialogs();
    }

    @Override protected void onDetachedFromWindow() {
        release();
        super.onDetachedFromWindow();
    }

    private void refreshLabels() {
        String placement = RemoteExtendedDisplay.placementLabel(currentPlacement);
        String sizeText = (currentWidth > 0 && currentHeight > 0)
                ? (currentWidth + "×" + currentHeight + " · " + currentRefreshRate + "Hz"
                   + (currentDpiPercent > 0 ? " · " + currentDpiPercent + "%" : ""))
                : RemoteExtendedDisplay.bi("拓展屏", "Extended Display");
        infoLabel.setText(sizeText);
        collapsedPill.setText(RemoteExtendedDisplay.bi("拓展屏", "Ext") + " · " + placement + " ▾");
        placementButton.setText(RemoteExtendedDisplay.bi("位置: ", "Pos: ") + placement);
        inputToggleButton.setText(currentAllowInput
                ? RemoteExtendedDisplay.bi("控制: 开", "Input: On")
                : RemoteExtendedDisplay.bi("控制: 关", "Input: Off"));
        GradientDrawable toggleBg = new GradientDrawable();
        toggleBg.setColor(currentAllowInput ? 0xFF276FD0 : 0x26FFFFFF);
        toggleBg.setCornerRadius(ui.dp(14));
        inputToggleButton.setBackground(toggleBg);
    }
}
