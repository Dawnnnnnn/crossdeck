package cn.crossdesk.mobile;

import android.content.Context;
import android.content.res.Configuration;
import android.graphics.Color;
import android.graphics.drawable.StateListDrawable;
import android.os.Build;
import android.os.CancellationSignal;
import android.os.SystemClock;
import android.util.SparseIntArray;
import android.view.*;
import android.view.inputmethod.InputMethodManager;
import android.widget.*;
import java.util.HashMap;
import java.util.LinkedHashSet;
import java.util.Map;
import java.util.Set;

/**
 * Docked native IME accessory, two-page desktop keyboard, and standalone
 * 38 dp floating sticky-modifier shortcut bar share one controller.
 */
@android.annotation.SuppressLint("ViewConstructor")
final class RemoteKeyboard extends LinearLayout {
    private static final long DOUBLE_TAP_LOCK_MS = 360L;
    private final MobileUi ui;
    private final SessionControls.Actions actions;
    final RemoteKeyboardInput editor;
    private final Runnable changed;
    private final FrameLayout header;
    private final LinearLayout toolbar, keys;
    private final TextView switchButton, lettersButton, functionsButton, moreButton;
    private final LinearLayout quickKeys;
    private final HorizontalScrollView quickScroll;
    private final TextView panelTitle;
    private final RemoteShortcutPanel shortcutPanel;
    private String hostPlatform = "unknown";
    private boolean shortcuts;
    private final Set<Integer> modifiers = new LinkedHashSet<>();
    private final Set<Integer> lockedModifiers = new LinkedHashSet<>();
    private final Map<Integer, Long> lastModifierTapMs = new HashMap<>();
    private final Map<Integer, TextView> barModifierViews = new HashMap<>();
    private final SparseIntArray heights = new SparseIntArray();
    private boolean opened, barOnly, computer, functions, imeVisible, measuring, switching, targetComputer;
    private boolean imeDismissed;
    private int imeHeight, navigationBottom, layoutWidth, layoutHeight, revision, lastInsetsHeight = -1, lastInsetsKey;
    private CancellationSignal transition;
    private final Map<String, TextView> keyViews = new HashMap<>();
    private static final int REPEAT_DELAY_MS = 400, REPEAT_INTERVAL_MS = 60;
    private TextView repeatView;
    private int repeatPointer;
    private int repeatCode;
    private int[] repeatModifiers = new int[0];
    private final Runnable repeatAction = this::repeatKey;

    RemoteKeyboard(Context context, MobileUi ui, SessionControls.Actions actions, Runnable changed) {
        super(context);
        this.ui = ui;
        this.actions = actions;
        this.changed = changed;
        setOrientation(VERTICAL);
        setVisibility(GONE);
        setClickable(true);
        editor = new RemoteKeyboardInput(context, new RemoteKeyboardInput.Sender() {
            public boolean edit(int count, String text) { return actions.textEdit(count, text); }
            public void key(int code) { actions.key(code); }
        });
        shortcutPanel = new RemoteShortcutPanel(context, ui, this::sendShortcut, () -> { render(); changed.run(); });
        header = new FrameLayout(context);
        addView(header, new LayoutParams(-1, ui.dp(44)));
        header.addView(editor, new FrameLayout.LayoutParams(1, 1, Gravity.BOTTOM));
        toolbar = ui.row();
        toolbar.setGravity(Gravity.CENTER_VERTICAL);
        toolbar.setPadding(ui.dp(6), 0, ui.dp(6), 0);
        header.addView(toolbar, new FrameLayout.LayoutParams(-1, -1));
        switchButton = button(L10n.tr("电脑键盘"), () -> {
            if (barOnly) {
                expandFromBarOnly();
                return;
            }
            shortcuts = false;
            switchKeyboard();
        });
        switchButton.setPadding(ui.dp(8), 0, ui.dp(8), 0);
        toolbar.addView(switchButton, new LayoutParams(-2, -1));
        LinearLayout pages = ui.row();
        pages.setGravity(Gravity.CENTER);
        toolbar.addView(pages, new LayoutParams(0, -1, 1));
        quickScroll = new HorizontalScrollView(context);
        quickScroll.setHorizontalScrollBarEnabled(false);
        quickKeys = ui.row();
        quickKeys.setGravity(Gravity.CENTER_VERTICAL);
        quickScroll.addView(quickKeys);
        pages.addView(quickScroll, new LayoutParams(-1, -1));
        panelTitle = ui.text(L10n.tr("快捷键"), 13, false);
        panelTitle.setGravity(Gravity.CENTER);
        pages.addView(panelTitle, new LayoutParams(-1, -1));
        lettersButton = button(L10n.tr("字母数字"), () -> page(false));
        functionsButton = button(L10n.tr("符号功能"), () -> page(true));
        pages.addView(lettersButton, new LayoutParams(-2, ui.dp(32)));
        pages.addView(functionsButton, new LayoutParams(-2, ui.dp(32)));
        moreButton = button("⋯", this::showShortcuts);
        moreButton.setContentDescription(L10n.tr("更多快捷键"));
        toolbar.addView(moreButton, new LayoutParams(ui.dp(40), -1));
        FrameLayout hide = new FrameLayout(context);
        hide.setContentDescription(L10n.tr("收起键盘"));
        hide.setClickable(true);
        hide.setFocusable(true);
        hide.addView(ui.icon("keyboard_hide", foreground()), new FrameLayout.LayoutParams(ui.dp(22), ui.dp(22), Gravity.CENTER));
        hide.setOnClickListener(v -> { feedback(v); close(); });
        toolbar.addView(hide, new LayoutParams(ui.dp(40), -1));
        keys = ui.column();
        keys.setPadding(ui.dp(3), ui.dp(4), ui.dp(3), ui.dp(4));
        addView(keys, new LayoutParams(-1, 0, 1));
        render();
    }

    private boolean dark() { return ui.dark; }
    private int foreground() { return dark() ? Color.WHITE : 0xFF202124; }
    private TextView button(String label, Runnable action) {
        TextView view = ui.action(label, foreground(), action);
        view.setTypeface(android.graphics.Typeface.DEFAULT);
        view.setTextSize(13);
        view.setMinHeight(0);
        view.setPadding(ui.dp(8), 0, ui.dp(8), 0);
        view.setOnClickListener(v -> { feedback(v); action.run(); });
        return view;
    }
    private void feedback(View view) { view.performHapticFeedback(HapticFeedbackConstants.KEYBOARD_TAP); }

    boolean isOpen() { return opened; }
    boolean isBarOnly() { return opened && barOnly; }
    boolean isComputer() { return computer; }

    void setPlatform(String value) {
        String platform = RemoteShortcuts.platform(value);
        if (hostPlatform.equals(platform)) return;
        hostPlatform = platform;
        shortcutPanel.platform(platform);
        if (opened) render();
    }

    int bottomInset() { return opened && !computer && !barOnly ? imeHeight : 0; }
    private int headerHeightPx() { return ui.dp(barOnly ? 38 : 44); }

    private int sizeKey() {
        Configuration c = getResources().getConfiguration();
        return c.screenWidthDp * 10000 + c.screenHeightDp;
    }

    private int keyAreaHeight() {
        int height = heights.get(sizeKey(), 0);
        if (height == 0) {
            Configuration c = getResources().getConfiguration();
            height = ui.dp(c.screenWidthDp > c.screenHeightDp ? 200 : 280);
        }
        int available = getParent() instanceof View ? ((View) getParent()).getMeasuredHeight() - headerHeightPx() : height;
        return available > 0 ? Math.min(height, available) : height;
    }

    int preferredHeight() { return headerHeightPx() + (computer ? keyAreaHeight() : 0); }

    void toggle() {
        if (opened && !barOnly) close();
        else open();
    }

    void toggleBarOnly() {
        if (opened && barOnly) close();
        else openBarOnly();
    }

    void openBarOnly() {
        stopRepeat();
        shortcutPanel.close();
        cancelTransition();
        editor.stop();
        getContext().getSystemService(InputMethodManager.class).hideSoftInputFromWindow(getWindowToken(), 0);
        opened = true;
        barOnly = true;
        computer = shortcuts = measuring = switching = false;
        imeVisible = imeDismissed = false;
        imeHeight = 0;
        lastInsetsHeight = -1;
        setVisibility(VISIBLE);
        render();
        changed.run();
    }

    void open() {
        opened = true;
        barOnly = false;
        computer = shortcuts = false;
        clearAllModifiers();
        setVisibility(VISIBLE);
        render();
        changed.run();
        int token = revision;
        post(() -> { if (opened && !computer && !barOnly && token == revision) changeIme(true, false, false); });
    }

    private void expandFromBarOnly() {
        barOnly = false;
        computer = shortcuts = false;
        render();
        changed.run();
        int token = revision;
        post(() -> { if (opened && !computer && !barOnly && token == revision) changeIme(true, false, false); });
    }

    boolean close() {
        stopRepeat();
        shortcutPanel.close();
        if (!opened) return false;
        opened = false;
        barOnly = false;
        measuring = switching = false;
        // A late hide belongs to this opening until the next editor sees a visible IME.
        imeVisible = imeDismissed = false;
        imeHeight = 0;
        lastInsetsHeight = -1;
        cancelTransition();
        clearAllModifiers();
        editor.stop();
        getContext().getSystemService(InputMethodManager.class).hideSoftInputFromWindow(getWindowToken(), 0);
        setVisibility(GONE);
        changed.run();
        return true;
    }

    void resetContext() { editor.finishInputContext(); }
    private void page(boolean next) { functions = next; render(); }

    private void switchKeyboard() {
        if (!opened || switching) return;
        if (!computer && !barOnly && !prepareShortcut()) return;
        stopRepeat();
        barOnly = false;
        targetComputer = !computer;
        switching = true;
        imeDismissed = false;
        clearAllModifiers();
        if (targetComputer) {
            editor.pause();
            computer = true;
            render();
            changed.run();
        } else {
            editor.start();
        }
        // Lay out computer keys behind the still-visible IME before onReady,
        // which runs after layout. Keep them until the native IME is ready too.
        if (targetComputer && Build.VERSION.SDK_INT >= 30 && isHardwareAccelerated()) {
            int token = revision;
            getViewTreeObserver().registerFrameCommitCallback(() -> post(() -> {
                if (opened && switching && targetComputer && token == revision) changeIme(false, true, false);
            }));
            invalidate();
        } else {
            changeIme(!targetComputer, true, false);
        }
    }

    private boolean prepareShortcut() {
        if (computer || barOnly) return true;
        if (editor.hasPendingComposition()) {
            Toast.makeText(getContext(), L10n.tr("请先选词或取消组词"), Toast.LENGTH_SHORT).show();
            return false;
        }
        return editor.prepareShortcut();
    }

    private void showShortcuts() {
        if (!opened || switching) return;
        if (barOnly) {
            barOnly = false;
            computer = true;
            shortcuts = true;
            render();
            changed.run();
            return;
        }
        if (computer) {
            if (shortcuts) switchKeyboard();
            else { shortcuts = true; clearAllModifiers(); render(); changed.run(); }
        } else {
            shortcuts = true;
            switchKeyboard();
        }
    }

    private int[] mergeActiveModifiers(int[] baseModifiers) {
        Set<Integer> merged = new LinkedHashSet<>();
        if (baseModifiers != null) {
            for (int m : baseModifiers) merged.add(m);
        }
        merged.addAll(modifiers);
        int[] raw = merged.stream().mapToInt(Integer::intValue).toArray();
        return RemoteShortcuts.normalize(raw);
    }

    private void sendShortcut(RemoteShortcuts.Item item) {
        if (!opened || switching || !item.platform.equals(hostPlatform) || !prepareShortcut()) return;
        if (item.service) {
            clearOneShotModifiers();
            if ("lock".equals(item.id)) actions.lockWorkstation();
            else actions.secureAttention();
        } else {
            int[] combined = mergeActiveModifiers(item.modifiers);
            actions.chord(item.key, combined);
            clearOneShotModifiers();
        }
    }

    private void sendQuickChord(int code, int... baseMods) {
        if (!opened || switching || !prepareShortcut()) return;
        actions.chord(code, mergeActiveModifiers(baseMods));
        clearOneShotModifiers();
    }

    private void finishSwitch() {
        if (!switching) return;
        switching = false;
        if (computer != targetComputer) { computer = targetComputer; render(); }
        changed.run();
    }

    void updateInsets(int height, boolean visible, int navigation) {
        if (!opened) { navigationBottom = navigation; return; }
        if (barOnly) { navigationBottom = navigation; return; }
        int key = sizeKey();
        if (lastInsetsHeight == height && lastInsetsKey == key && imeVisible == visible && navigationBottom == navigation) return;
        lastInsetsHeight = height;
        lastInsetsKey = key;
        navigationBottom = navigation;
        imeHeight = Build.VERSION.SDK_INT >= 30 && visible ? Math.max(0, height) : 0;
        boolean wasVisible = imeVisible;
        imeVisible = visible;
        if (visible && height > ui.dp(80)) {
            heights.put(sizeKey(), height);
            if (measuring) {
                measuring = false;
                post(() -> { if (opened && computer) changeIme(false, true, false); });
            }
        }
        // A floating IME can be visible without occupying a bottom inset.
        if (switching && visible != targetComputer) finishSwitch();
        if (visible) imeDismissed = false;
        else if (wasVisible && !computer && !switching) imeDismissed = true;
        if (finishSystemImeDismissal()) return;
        renderKeysIfNeeded(getMeasuredWidth());
        changed.run();
    }

    private boolean finishSystemImeDismissal() {
        return imeDismissed && transition == null && close();
    }

    private boolean finishImeTransition(int token) {
        if (token != revision) return false;
        transition = null;
        return !finishSystemImeDismissal() && opened;
    }

    private void cancelTransition() {
        revision++;
        if (transition != null) {
            CancellationSignal old = transition;
            transition = null;
            old.cancel();
        }
    }

    private void changeIme(boolean show, boolean immediate, boolean measureOnly) {
        cancelTransition();
        if (!opened || barOnly) return;
        measuring = measureOnly;
        if (Build.VERSION.SDK_INT >= 30 && immediate && getWindowInsetsController() != null) {
            if (show) editor.start(); else if (measureOnly) editor.requestFocus();
            int token = revision;
            transition = new CancellationSignal();
            getWindowInsetsController().controlWindowInsetsAnimation(WindowInsets.Type.ime(), 0, null, transition, new WindowInsetsAnimationControlListener() {
                public void onReady(WindowInsetsAnimationController controller, int types) {
                    if (token != revision || !opened || barOnly || imeDismissed) { controller.finish(false); return; }
                    int height = controller.getShownStateInsets().bottom - navigationBottom;
                    if (height > ui.dp(80)) {
                        heights.put(sizeKey(), height);
                        measuring = false;
                        if (!measureOnly) { imeHeight = show ? height : 0; finishSwitch(); }
                        controller.finish(show && !measureOnly);
                    } else if (measureOnly) {
                        controller.finish(true);
                    } else {
                        controller.finish(show);
                    }
                    renderKeysIfNeeded(getMeasuredWidth());
                    changed.run();
                }
                public void onFinished(WindowInsetsAnimationController controller) { finishImeTransition(token); }
                public void onCancelled(WindowInsetsAnimationController controller) {
                    if (finishImeTransition(token)) normalIme(show || measureOnly);
                }
            });
        } else {
            normalIme(show || measureOnly);
        }
    }

    private void normalIme(boolean show) {
        InputMethodManager manager = getContext().getSystemService(InputMethodManager.class);
        if (show) {
            if (computer) editor.requestFocus(); else editor.start();
            manager.showSoftInput(editor, InputMethodManager.SHOW_IMPLICIT);
        } else {
            manager.hideSoftInputFromWindow(editor.getWindowToken(), 0);
        }
    }

    private void render() {
        LayoutParams headerLp = (LayoutParams) header.getLayoutParams();
        int desiredH = headerHeightPx();
        if (headerLp != null && headerLp.height != desiredH) {
            headerLp.height = desiredH;
            header.setLayoutParams(headerLp);
        }
        if (barOnly) {
            setBackgroundColor(dark() ? 0xD91E2025 : 0xEBF2F4F8);
        } else {
            setBackgroundColor(dark() ? 0xFF202124 : 0xFFE8EAED);
        }
        switchButton.setText(barOnly ? L10n.tr("键盘") : computer ? L10n.tr("系统键盘") : L10n.tr("电脑键盘"));
        switchButton.setTextColor(foreground());
        lettersButton.setVisibility(computer && !shortcuts ? VISIBLE : GONE);
        functionsButton.setVisibility(computer && !shortcuts ? VISIBLE : GONE);
        quickScroll.setVisibility(computer ? GONE : VISIBLE);
        panelTitle.setVisibility(computer && shortcuts ? VISIBLE : GONE);
        panelTitle.setTextColor(foreground());
        moreButton.setVisibility(VISIBLE);
        populateQuickBar();
        for (TextView view : new TextView[]{lettersButton, functionsButton}) {
            boolean selected = (view == functionsButton) == functions;
            view.setSelected(selected);
            view.setTextColor(selected ? (dark() ? 0xFFA8C7FA : 0xFF185ABC) : foreground());
            view.setBackground(ui.background(selected ? (dark() ? 0xFF394457 : 0xFFD2E3FC) : Color.TRANSPARENT, 6));
        }
        keys.setVisibility(computer ? VISIBLE : GONE);
        layoutWidth = layoutHeight = 0;
        renderKeysIfNeeded(getMeasuredWidth());
    }

    private void populateQuickBar() {
        quickKeys.removeAllViews();
        barModifierViews.clear();
        int chipH = ui.dp(barOnly ? 28 : 34);
        if (barOnly) {
            addBarChip("Esc", () -> sendQuickChord(27), chipH);
            addBarChip("Tab", () -> sendQuickChord(9), chipH);
            addBarModifierChip(17, "Ctrl", chipH);
            addBarModifierChip(18, RemoteShortcuts.modifierName(18, hostPlatform), chipH);
            addBarModifierChip(91, RemoteShortcuts.modifierName(91, hostPlatform), chipH);
            addBarModifierChip(16, "Shift", chipH);
            int primaryMod = "macos".equals(hostPlatform) ? 91 : 17;
            String modPrefix = "macos".equals(hostPlatform) ? "Cmd+" : "Ctrl+";
            addBarChip(modPrefix + "C", () -> sendQuickChord(67, primaryMod), chipH);
            addBarChip(modPrefix + "V", () -> sendQuickChord(86, primaryMod), chipH);
            addBarChip(modPrefix + "Z", () -> sendQuickChord(90, primaryMod), chipH);
            if ("macos".equals(hostPlatform)) {
                addBarChip("Cmd+Tab", () -> sendQuickChord(9, 91), chipH);
            } else {
                addBarChip("Alt+Tab", () -> sendQuickChord(9, 18), chipH);
                addBarChip("Win+D", () -> sendQuickChord(68, 91), chipH);
            }
            addBarChip("←", () -> sendQuickChord(37), chipH);
            addBarChip("↑", () -> sendQuickChord(38), chipH);
            addBarChip("↓", () -> sendQuickChord(40), chipH);
            addBarChip("→", () -> sendQuickChord(39), chipH);
            for (RemoteShortcuts.Item item : shortcutPanel.store.pinned(hostPlatform)) {
                if (item.custom) {
                    addBarChip(item.title(), () -> sendShortcut(item), chipH);
                }
            }
            refreshBarModifierFaces();
            return;
        }
        for (RemoteShortcuts.Item item : shortcutPanel.store.pinned(hostPlatform)) {
            TextView key = button(item.title(), () -> sendShortcut(item));
            key.setContentDescription(item.title() + ", " + item.chord());
            quickKeys.addView(key, new LayoutParams(-2, ui.dp(44)));
        }
    }

    private void addBarChip(String label, Runnable action, int heightPx) {
        TextView chip = ui.action(label, foreground(), action);
        chip.setTypeface(android.graphics.Typeface.DEFAULT);
        chip.setTextSize(12);
        chip.setMinHeight(0);
        chip.setMinWidth(ui.dp(34));
        chip.setPadding(ui.dp(8), 0, ui.dp(8), 0);
        chip.setBackground(ui.background(dark() ? 0xFF33363D : Color.WHITE, 7));
        chip.setOnClickListener(v -> { feedback(v); action.run(); });
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(-2, heightPx);
        lp.setMargins(ui.dp(2.5f), 0, ui.dp(2.5f), 0);
        quickKeys.addView(chip, lp);
    }

    private void addBarModifierChip(int modCode, String baseLabel, int heightPx) {
        TextView chip = ui.action(baseLabel, foreground(), () -> toggleModifier(modCode, false));
        chip.setTag(baseLabel);
        chip.setTypeface(android.graphics.Typeface.DEFAULT_BOLD);
        chip.setTextSize(12);
        chip.setMinHeight(0);
        chip.setMinWidth(ui.dp(40));
        chip.setPadding(ui.dp(8), 0, ui.dp(8), 0);
        chip.setOnClickListener(v -> {
            feedback(v);
            toggleModifier(modCode, false);
        });
        chip.setOnLongClickListener(v -> {
            v.performHapticFeedback(HapticFeedbackConstants.LONG_PRESS);
            toggleModifier(modCode, true);
            return true;
        });
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(-2, heightPx);
        lp.setMargins(ui.dp(2.5f), 0, ui.dp(2.5f), 0);
        quickKeys.addView(chip, lp);
        barModifierViews.put(modCode, chip);
    }

    private void refreshBarModifierFaces() {
        for (Map.Entry<Integer, TextView> entry : barModifierViews.entrySet()) {
            int code = entry.getKey();
            TextView chip = entry.getValue();
            String base = String.valueOf(chip.getTag());
            boolean locked = lockedModifiers.contains(code);
            boolean active = modifiers.contains(code);
            chip.setText(locked ? base + " 🔒" : base);
            chip.setSelected(active);
            if (locked) {
                chip.setBackground(ui.background(ui.primaryFill, 7));
                chip.setTextColor(Color.WHITE);
            } else if (active) {
                chip.setBackground(ui.background(dark() ? 0xFF3A4E73 : 0xFFC5DCFA, 7));
                chip.setTextColor(dark() ? 0xFFA8C7FA : 0xFF185ABC);
            } else {
                chip.setBackground(ui.background(dark() ? 0xFF33363D : Color.WHITE, 7));
                chip.setTextColor(foreground());
            }
        }
    }

    private void toggleModifier(int code, boolean forceLock) {
        long now = SystemClock.uptimeMillis();
        if (forceLock) {
            if (lockedModifiers.contains(code)) {
                lockedModifiers.remove(code);
                modifiers.remove(code);
            } else {
                modifiers.add(code);
                lockedModifiers.add(code);
            }
            lastModifierTapMs.remove(code);
        } else if (lockedModifiers.contains(code)) {
            lockedModifiers.remove(code);
            modifiers.remove(code);
            lastModifierTapMs.remove(code);
        } else if (modifiers.contains(code)) {
            Long prev = lastModifierTapMs.get(code);
            if (prev != null && now - prev <= DOUBLE_TAP_LOCK_MS) {
                lockedModifiers.add(code);
                performHapticFeedback(HapticFeedbackConstants.LONG_PRESS);
                lastModifierTapMs.remove(code);
            } else {
                modifiers.remove(code);
                lastModifierTapMs.remove(code);
            }
        } else {
            modifiers.add(code);
            lastModifierTapMs.put(code, now);
        }
        keyViews.forEach(this::updateKeyFace);
        refreshBarModifierFaces();
    }

    private void renderKeysIfNeeded(int width) {
        if (!computer) return;
        int height = keyAreaHeight();
        if (layoutWidth == width && layoutHeight == height) return;
        layoutWidth = width;
        layoutHeight = height;
        stopRepeat();
        keyViews.clear();
        keys.removeAllViews();
        if (shortcuts) {
            keys.addView(shortcutPanel.create(), new LayoutParams(-1, -1));
            return;
        }
        boolean landscape = getResources().getConfiguration().screenWidthDp > getResources().getConfiguration().screenHeightDp;
        String[][] upper;
        if (!functions) {
            upper = new String[][]{
                    {"1", "2", "3", "4", "5", "6", "7", "8", "9", "0"},
                    {"q", "w", "e", "r", "t", "y", "u", "i", "o", "p"},
                    {"a", "s", "d", "f", "g", "h", "j", "k", "l"}};
        } else if (landscape) {
            upper = new String[][]{
                    {"`", "-", "=", "[", "]", "\\", ";", "'", ",", ".", "/"},
                    {"F1", "F2", "F3", "F4", "F5", "F6", "F7", "F8", "F9", "F10", "F11", "F12"},
                    {"Esc", "Tab", "Caps", "Ins", "Del", "Home", "End"}};
        } else {
            upper = new String[][]{
                    {"`", "-", "=", "[", "]", "\\", ";", "'", ",", ".", "/"},
                    {"F1", "F2", "F3", "F4", "F5", "F6"},
                    {"F7", "F8", "F9", "F10", "F11", "F12"},
                    {"Esc", "Tab", "Caps", "Ins", "Del", "Home", "End"}};
        }
        LinearLayout upperKeys = ui.column();
        keys.addView(upperKeys, new LayoutParams(-1, 0, 1));
        for (String[] row : upper) upperKeys.addView(keyRow(row), new LayoutParams(-1, 0, 1));
        // The same bottom two rows keep their geometry on both pages.
        int rowHeight = Math.max(1, (height - ui.dp(8)) / 5);
        keys.addView(keyRow(functions
                ? new String[]{"⇧", "←", "↓", "↑", "→", "PgUp", "PgDn", "⌫"}
                : new String[]{"⇧", "z", "x", "c", "v", "b", "n", "m", "⌫"}), new LayoutParams(-1, rowHeight));
        keys.addView(keyRow(hostPlatform.equals("windows")
                ? new String[]{"Ctrl", "Start", "Win", "Alt", "空格", "Enter"}
                : new String[]{"Ctrl", "Win", "Alt", "空格", "Enter"}), new LayoutParams(-1, rowHeight));
    }

    private LinearLayout keyRow(String[] values) {
        LinearLayout line = ui.row();
        line.setGravity(Gravity.CENTER);
        for (String value : values) {
            TextView key = button("", () -> key(value));
            key.setPadding(0, 0, 0, 0);
            keyViews.put(value, key);
            key.setTextSize(value.length() > 1 ? 12 : 18);
            key.setSingleLine(true);
            int modCode = modifier(value);
            if (modCode != 0) {
                key.setOnLongClickListener(v -> {
                    v.performHapticFeedback(HapticFeedbackConstants.LONG_PRESS);
                    toggleModifier(modCode, true);
                    return true;
                });
            }
            updateKeyFace(value, key);
            if (value.equals("⇧")) key.setContentDescription("Shift");
            else if (value.equals("⌫")) key.setContentDescription(L10n.tr("退格"));
            if (value.equals("⌫") || value.equals("Del")) repeatable(key, keyCode(value));
            // Both penultimate rows allocate exactly 1/8 to Shift and Backspace.
            boolean penultimate = values[0].equals("⇧");
            float weight = value.equals("空格") ? 4 : 1;
            if (penultimate) weight = value.equals("⇧") || value.equals("⌫") ? 1 : (6f / (values.length - 2));
            boolean edge = penultimate && (value.equals("⇧") || value.equals("⌫"));
            int edgeWidth = Math.max(1, (layoutWidth - ui.dp(6)) / 8 - ui.dp(5));
            LayoutParams p = new LayoutParams(edge ? edgeWidth : 0, -1, edge ? 0 : weight);
            p.setMargins(ui.dp(2.5f), ui.dp(3), ui.dp(2.5f), ui.dp(3));
            line.addView(key, p);
        }
        return line;
    }

    private void updateKeyFace(String value, TextView key) {
        int modCode = modifier(value);
        boolean active = modCode != 0 && modifiers.contains(modCode);
        boolean locked = modCode != 0 && lockedModifiers.contains(modCode);
        String shown = modifiers.contains(16) && value.length() == 1 ? shifted(value) : value;
        if (value.equals("Start")) shown = "Win";
        else if (value.equals("Win")) shown = hostPlatform.equals("windows") ? "Win+" : RemoteShortcuts.modifierName(91, hostPlatform);
        else if (value.equals("Alt")) shown = RemoteShortcuts.modifierName(18, hostPlatform);
        String label = L10n.tr(shown);
        key.setText(locked ? label + " 🔒" : label);
        key.setSelected(active);
        boolean special = value.length() > 1 || value.equals("⇧") || value.equals("⌫");
        int baseColor = special ? (dark() ? 0xFF30343B : 0xFFD0D5DC) : (dark() ? 0xFF3C4043 : Color.WHITE);
        StateListDrawable background = new StateListDrawable();
        background.addState(new int[]{android.R.attr.state_pressed}, ui.background(dark() ? 0xFF68717D : 0xFFBDC9D8, 7));
        if (locked) {
            background.addState(new int[]{}, ui.background(ui.primaryFill, 7));
            key.setTextColor(Color.WHITE);
        } else if (active) {
            background.addState(new int[]{}, ui.background(dark() ? 0xFF596D8C : 0xFFA8C7FA, 7));
            key.setTextColor(foreground());
        } else {
            background.addState(new int[]{}, ui.background(baseColor, 7));
            key.setTextColor(foreground());
        }
        key.setBackground(background);
    }

    private void clearOneShotModifiers() {
        if (modifiers.isEmpty()) return;
        if (lockedModifiers.isEmpty()) {
            modifiers.clear();
        } else {
            modifiers.retainAll(lockedModifiers);
        }
        keyViews.forEach(this::updateKeyFace);
        refreshBarModifierFaces();
    }

    private void clearAllModifiers() {
        if (modifiers.isEmpty() && lockedModifiers.isEmpty()) return;
        modifiers.clear();
        lockedModifiers.clear();
        lastModifierTapMs.clear();
        keyViews.forEach(this::updateKeyFace);
        refreshBarModifierFaces();
    }

    private static int modifier(String value) {
        return switch (value) {
            case "⇧" -> 16;
            case "Ctrl" -> 17;
            case "Alt" -> 18;
            case "Win" -> 91;
            default -> 0;
        };
    }

    private static String shifted(String value) {
        String plain = "1234567890`-=[]\\;',./", shifted = "!@#$%^&*()~_+{}|:\"<>?";
        int index = plain.indexOf(value);
        return index >= 0 ? shifted.substring(index, index + 1) : value.toUpperCase(java.util.Locale.ROOT);
    }

    private void key(String value) {
        if (value.equals("Start")) { clearOneShotModifiers(); actions.key(91); return; }
        int modCode = modifier(value);
        if (modCode != 0) {
            toggleModifier(modCode, false);
            return;
        }
        int code = keyCode(value);
        boolean shift = modifiers.contains(16);
        if (value.length() == 1 && KeyMap.ascii(value.charAt(0)) != 0
                && (modifiers.isEmpty() || shift && modifiers.size() == 1)
                && actions.layoutTextEnabled()) {
            actions.text(shift ? shifted(value) : value);
        } else {
            actions.chord(code, modifiers.stream().mapToInt(Integer::intValue).toArray());
        }
        clearOneShotModifiers();
    }

    private static int keyCode(String value) {
        return switch (value) {
            case "空格" -> 32;
            case "Enter" -> 13;
            case "⌫" -> 8;
            case "Esc" -> 27;
            case "Tab" -> 9;
            case "Caps" -> 20;
            case "Ins" -> 45;
            case "Del" -> 46;
            case "Home" -> 36;
            case "End" -> 35;
            case "PgUp" -> 33;
            case "PgDn" -> 34;
            case "←" -> 37;
            case "↑" -> 38;
            case "→" -> 39;
            case "↓" -> 40;
            default -> value.startsWith("F") ? 111 + Integer.parseInt(value.substring(1)) : KeyMap.ascii(value.charAt(0)) & 255;
        };
    }

    @android.annotation.SuppressLint("ClickableViewAccessibility") // The click listener handles accessibility and keyboard activation.
    private void repeatable(TextView key, int code) {
        int slop = ViewConfiguration.get(key.getContext()).getScaledTouchSlop();
        key.setOnTouchListener((v, event) -> {
            switch (event.getActionMasked()) {
                case MotionEvent.ACTION_DOWN:
                    stopRepeat();
                    repeatView = key;
                    repeatPointer = event.getPointerId(0);
                    repeatCode = code;
                    repeatModifiers = modifiers.stream().mapToInt(Integer::intValue).toArray();
                    // Update one-shot modifiers in place so the pressed key keeps this touch stream.
                    clearOneShotModifiers();
                    key.setPressed(true);
                    feedback(key);
                    actions.chord(code, repeatModifiers);
                    key.postDelayed(repeatAction, REPEAT_DELAY_MS);
                    break;
                case MotionEvent.ACTION_MOVE:
                    if (repeatView != key) break;
                    int index = event.findPointerIndex(repeatPointer);
                    if (index < 0 || event.getX(index) < -slop || event.getX(index) >= key.getWidth() + slop
                            || event.getY(index) < -slop || event.getY(index) >= key.getHeight() + slop) stopRepeat();
                    break;
                case MotionEvent.ACTION_POINTER_UP:
                    if (event.getPointerId(event.getActionIndex()) != repeatPointer) break;
                    // Fall through when the finger that started the repeat lifts.
                case MotionEvent.ACTION_UP:
                case MotionEvent.ACTION_CANCEL:
                    if (repeatView == key) stopRepeat();
                    break;
            }
            return true;
        });
    }

    private void repeatKey() {
        if (repeatView == null) return;
        actions.chord(repeatCode, repeatModifiers);
        repeatView.postDelayed(repeatAction, REPEAT_INTERVAL_MS);
    }

    private void stopRepeat() {
        if (repeatView == null) return;
        repeatView.removeCallbacks(repeatAction);
        repeatView.setPressed(false);
        repeatView = null;
    }

    @Override protected void onMeasure(int widthSpec, int heightSpec) {
        renderKeysIfNeeded(MeasureSpec.getSize(widthSpec));
        super.onMeasure(widthSpec, heightSpec);
    }

    @Override protected void onSizeChanged(int width, int height, int oldWidth, int oldHeight) {
        super.onSizeChanged(width, height, oldWidth, oldHeight);
        if (opened && computer && (width != oldWidth || height != oldHeight) && heights.get(sizeKey(), 0) == 0) post(() -> {
            if (opened && computer && !switching && !measuring && transition == null && heights.get(sizeKey(), 0) == 0) changeIme(false, true, true);
        });
    }

    @Override public void onWindowFocusChanged(boolean hasWindowFocus) {
        super.onWindowFocusChanged(hasWindowFocus);
        if (!hasWindowFocus) stopRepeat();
    }

    @Override protected void onDetachedFromWindow() {
        close();
        super.onDetachedFromWindow();
    }
}
