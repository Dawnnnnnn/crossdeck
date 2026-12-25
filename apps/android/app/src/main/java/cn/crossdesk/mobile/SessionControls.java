package cn.crossdesk.mobile;

import android.content.Context;
import android.content.SharedPreferences;
import android.graphics.Color;
import android.graphics.drawable.GradientDrawable;
import android.view.*;
import android.widget.*;
import java.io.File;
import java.util.function.IntConsumer;
import cn.crossdesk.mobile.VirtualMousePreference.Mode;
import static cn.crossdesk.mobile.MobileUi.DANGER_FILL;

/** Safe-area overlay: a draggable 54 dp orb, an adaptive menu and a docked keyboard. */
@android.annotation.SuppressLint("ViewConstructor")
final class SessionControls extends FrameLayout {
    interface Actions {
        default void keyboardMapping() {}
        void disconnect(); void display(); void clipboard(); void key(int code);
        void chord(int code,int[] modifiers); void shortcut(int code); void text(String value); void mute(); void mouse();
        /** Toggles the virtual mouse bar and saves the choice for later sessions. */
        void virtualMouse();
        boolean autoRotate();
        void setAutoRotate(boolean enabled);
        default boolean layoutTextEnabled() { return false; }
        default boolean textEdit(int deletions,String value){return false;}
        void videoSettings(int field,int value);
        void retryVideoSettings();
        default void displayResolution(RemoteDisplayResolutions.Mode mode) { }
        void sendFile(); void saveFile(File file); void secureAttention();
        default void releasePhysicalKeys() { }
        default boolean preImeKey(KeyEvent event) { return false; }
        default void toggleMicrophone() { }
        default void toggleHostAudio() { }
        default void togglePrivacy() { }
        default void portForward() { }
        default void lockWorkstation() { }
        default void switchNetworkRoute(int preference) { }
        default void restartP2pPunch() { }
        default void toggleGamepadPassthrough(boolean enabled) { }
        default void toggleGamepadRumble(boolean enabled) { }
        default boolean isGamepadPassthroughEnabled() { return true; }
        default boolean isGamepadRumbleEnabled() { return true; }
        default int connectedGamepadCount() { return 0; }
        default void displayDpi(int dpiPercent) { }
        default void triggerRemoteUpdate() { }
        default void cancelRemoteUpdateReconnect() { }
        default void dismissRemoteUpdateBanner() { }
        default void toggleAutoMatchResolution(boolean enabled) { }
    }
    private final MobileUi ui;
    private final Actions actions;
    private final FrameLayout orb, orbFace;
    private final LinearLayout waiting;
    private View shield;
    private LinearLayout menu;
    private final RemoteKeyboard keyboard;
    private final IntConsumer keyboardInsetChanged;
    private VirtualMouseBar mouseBar;
    private boolean regularMouseVisible, gameMouseVisible, pictureInPicture;
    private ScrollView menuScroll;
    private int menuColumns=3;
    private final ViewTreeObserver.OnGlobalLayoutListener legacyKeyboardLayout=this::legacyKeyboardLayout;
    private void legacyKeyboardLayout(){
        if(android.os.Build.VERSION.SDK_INT>=30)return;
        android.graphics.Rect visible=new android.graphics.Rect();getWindowVisibleDisplayFrame(visible);
        int height=Math.max(0,getRootView().getHeight()-visible.bottom);
        keyboardInsets(height,height>ui.dp(80),0);
    }
    private TextView videoFeedback,resolutionButton,resolutionFeedback;
    private RemoteDisplayResolutions resolutions=new RemoteDisplayResolutions();
    private int resolutionDisplay;
    private android.app.AlertDialog resolutionDialog, dpiDialog;
    private RemoteDisplayDpi displayDpi = new RemoteDisplayDpi();
    private LinearLayout dpiSection;
    private TextView dpiButton, dpiFeedback;
    private RemoteAutoMatchResolution autoMatch = new RemoteAutoMatchResolution();
    private Switch autoMatchSwitch;
    private TextView autoMatchFeedback;
    private boolean updatingAutoMatchSwitch;
    private RemoteHostUpdater hostUpdater = new RemoteHostUpdater();
    private String remoteUpdateFallbackVersion = "";
    private boolean remoteUpdateVersionOutdated;
    private LinearLayout remoteUpdateSection;
    private TextView remoteUpdateButton, remoteUpdateStatus;
    private ProgressBar remoteUpdateProgress;
    private RemotePrivacyScreen privacy=new RemotePrivacyScreen();
    private final LinearLayout privacyNotice;
    private final TextView privacyNoticeText;
    private final LinearLayout lockBanner;
    private final TextView lockBannerText, lockSasButton, lockKeyboardButton;
    private final LinearLayout updateBanner;
    private final TextView updateBannerText, updateBannerCancel;
    private final ImageButton updateBannerDismiss;
    private final ProgressBar updateBannerProgress;
    private boolean remoteLocked, unlockDialogShowing, lockBannerDismissed;
    private TextView viewOnlyNotice;
    private int videoBottom;
    private View privacyButton;
    private MobileUi.Icon privacyIcon;
    private View pointerShackle;
    private TextView privacyFeedback,privacyCaption;
    private TextView gamepadCountView, gamepadStatusView;
    private Switch gamepadPassthroughSwitch, gamepadRumbleSwitch;
    private boolean updatingGamepadSwitches;
    private TextView sendLabel, receiveLabel, transferButton;
    private SessionFileList fileList;
    private RemoteFileList remoteList;

    void closeFileBrowser() {
        if (remoteList != null) closeMenu();
    }

    void onHostInfo() {
        if (remoteList != null) remoteList.onHostInfo();
    }

    void fileBrowserChanged(org.json.JSONObject event) {
        if (remoteList != null) remoteList.receive(event);
    }
    private String menuPage="controls";
    private String browserReturnPage="files";
    private RemoteNetworkStatistics.Snapshot network=new RemoteNetworkStatistics().snapshot(0);
    private RemoteVideoSettings settings=new RemoteVideoSettings(1);
    private final java.util.List<SettingRow> settingRows=new java.util.ArrayList<>();
    private TextView[] qualityButtons;
    private TextView qualityHostNotice;
    private TextView[][] trafficCells;
    private LinearLayout[] trafficRows;
    private static final int TARGET_FPS = 1, CONNECTION_MODE = 5, LOCAL_ENDPOINT = 6, REMOTE_ENDPOINT = 7, ENCRYPTION = 8;
    private TextView[] networkDetails;
    private LinearLayout p2pDiagSection, natRow, punchRow, portMapRow, degradeRow, routeSection;
    private TextView natValue, punchValue, firewallBadge, portMapValue, degradeValue;
    private TextView[] routeButtons;
    private boolean endpointsExpanded;
    private View encryptionLock,encryptionOpen;
    private boolean muted,relative=true;
    private boolean orbDockedLeft, orbDragging, orbPressed, orbHovered, orbIdle;
    private float orbDragX, orbY;
    private final Runnable hideIdleOrb = () -> setOrbIdle(true);

    // Android dispatches mouse button events separately from the DOWN/UP handled by local controls.
    private static final OnGenericMotionListener CONSUME_MOUSE_BUTTONS = (v, event) -> {
        int action = event.getActionMasked();
        return (action == MotionEvent.ACTION_BUTTON_PRESS || action == MotionEvent.ACTION_BUTTON_RELEASE)
                && RemoteVideoView.isMouse(event);
    };

    SessionControls(Context context,MobileUi ui,IntConsumer keyboardInsetChanged,Actions actions){
        super(context);this.ui=ui;this.actions=actions;
        this.keyboardInsetChanged = keyboardInsetChanged;
        keyboard=new RemoteKeyboard(context,ui,actions,()->{requestLayout();positionMouse();});
        addView(keyboard,new LayoutParams(-1,ui.dp(44),Gravity.BOTTOM));
        // This container must remain transparent to remote touch outside its controls.
        waiting=ui.column();waiting.setMinimumWidth(ui.dp(200));waiting.setGravity(Gravity.CENTER);waiting.setPadding(ui.dp(20),ui.dp(20),ui.dp(20),ui.dp(20));waiting.setBackground(sessionStatusBackground());
        ProgressBar progress=new ProgressBar(context);progress.setIndeterminateTintList(android.content.res.ColorStateList.valueOf(Color.WHITE));waiting.addView(progress,ui.size(28,28));ui.gap(waiting,12);TextView message=ui.text(L10n.tr("等待远端画面…"),14,false);message.setTextColor(Color.WHITE);message.setGravity(Gravity.CENTER);waiting.addView(message);addView(waiting,new LayoutParams(-2,-2,Gravity.CENTER));
        privacyNotice = ui.row();
        android.graphics.drawable.GradientDrawable noticeBackground = ui.background(0xF224262B, 14);
        noticeBackground.setStroke(ui.dp(1), 0xFF46494F);
        privacyNotice.setBackground(noticeBackground);
        privacyNotice.setPadding(ui.dp(14), 0, 0, 0);
        // Taps on the warning must not reach the remote desktop behind it.
        privacyNotice.setClickable(true);
        privacyNotice.setImportantForAccessibility(IMPORTANT_FOR_ACCESSIBILITY_NO);
        privacyNoticeText = ui.text("", 14, false);
        privacyNotice.addView(ui.icon("eye", 0xFFFFC56D), ui.size(20, 20));
        privacyNoticeText.setTextColor(Color.WHITE);
        privacyNoticeText.setPadding(ui.dp(10), ui.dp(9), 0, ui.dp(9));
        privacyNoticeText.setMaxWidth(ui.dp(420));
        privacyNoticeText.setAccessibilityLiveRegion(ACCESSIBILITY_LIVE_REGION_POLITE);
        privacyNotice.addView(privacyNoticeText, new LinearLayout.LayoutParams(0, -2, 1));
        ImageButton dismissNotice = new ImageButton(context, null, android.R.attr.borderlessButtonStyle);
        dismissNotice.setImageResource(android.R.drawable.ic_menu_close_clear_cancel);
        dismissNotice.setColorFilter(0xFFD4D6DA);
        dismissNotice.setScaleType(ImageView.ScaleType.FIT_CENTER);
        dismissNotice.setPadding(ui.dp(16), ui.dp(16), ui.dp(16), ui.dp(16));
        dismissNotice.setContentDescription(L10n.tr("知道了"));
        dismissNotice.setOnClickListener(v -> privacyNotice.setVisibility(GONE));
        privacyNotice.addView(dismissNotice, ui.size(48, 48));
        LayoutParams noticeLayout = new LayoutParams(-2, -2, Gravity.TOP | Gravity.CENTER_HORIZONTAL);
        noticeLayout.setMargins(ui.dp(12), 0, ui.dp(12), 0);
        privacyNotice.setVisibility(GONE);
        addView(privacyNotice, noticeLayout);

        updateBanner = ui.column();
        GradientDrawable updateBg = ui.background(0xF224262B, 14);
        updateBg.setStroke(ui.dp(1), 0xFF46494F);
        updateBanner.setBackground(updateBg);
        updateBanner.setPadding(ui.dp(12), ui.dp(8), ui.dp(6), ui.dp(8));
        updateBanner.setClickable(true);
        updateBanner.setOnGenericMotionListener(CONSUME_MOUSE_BUTTONS);
        LinearLayout updateTopRow = ui.row();
        updateBannerText = ui.text("", 13, false);
        updateBannerText.setTextColor(Color.WHITE);
        updateBannerText.setMaxWidth(ui.dp(320));
        updateBannerText.setAccessibilityLiveRegion(ACCESSIBILITY_LIVE_REGION_POLITE);
        updateTopRow.addView(updateBannerText, new LinearLayout.LayoutParams(-2, -2, 1));
        updateBannerCancel = ui.action(L10n.tr("取消重连"), 0xFF82ADFF, actions::cancelRemoteUpdateReconnect);
        updateBannerCancel.setTextSize(12);
        updateBannerCancel.setMinHeight(ui.dp(32));
        updateBannerCancel.setPadding(ui.dp(10), 0, ui.dp(10), 0);
        updateBannerCancel.setVisibility(GONE);
        updateTopRow.addView(updateBannerCancel, ui.size(-2, 32));
        updateBannerDismiss = new ImageButton(context, null, android.R.attr.borderlessButtonStyle);
        updateBannerDismiss.setImageResource(android.R.drawable.ic_menu_close_clear_cancel);
        updateBannerDismiss.setColorFilter(0xFFD4D6DA);
        updateBannerDismiss.setScaleType(ImageView.ScaleType.FIT_CENTER);
        updateBannerDismiss.setPadding(ui.dp(10), ui.dp(10), ui.dp(10), ui.dp(10));
        updateBannerDismiss.setContentDescription(L10n.tr("知道了"));
        updateBannerDismiss.setOnClickListener(v -> actions.dismissRemoteUpdateBanner());
        updateTopRow.addView(updateBannerDismiss, ui.size(36, 36));
        updateBanner.addView(updateTopRow);
        updateBannerProgress = new ProgressBar(context, null, android.R.attr.progressBarStyleHorizontal);
        updateBannerProgress.setMax(100);
        updateBannerProgress.setVisibility(GONE);
        LinearLayout.LayoutParams progressParams = new LinearLayout.LayoutParams(-1, ui.dp(6));
        progressParams.topMargin = ui.dp(6);
        progressParams.rightMargin = ui.dp(6);
        updateBanner.addView(updateBannerProgress, progressParams);
        LayoutParams updateLayout = new LayoutParams(-2, -2, Gravity.TOP | Gravity.CENTER_HORIZONTAL);
        updateLayout.setMargins(ui.dp(12), ui.dp(10), ui.dp(12), 0);
        updateBanner.setVisibility(GONE);
        addView(updateBanner, updateLayout);

        lockBanner = ui.row();
        GradientDrawable lockBg = ui.background(0xF224262B, 14);
        lockBg.setStroke(ui.dp(1), 0xFF46494F);
        lockBanner.setBackground(lockBg);
        lockBanner.setPadding(ui.dp(12), ui.dp(4), ui.dp(4), ui.dp(4));
        lockBanner.setClickable(true);
        lockBanner.setOnGenericMotionListener(CONSUME_MOUSE_BUTTONS);
        lockBanner.addView(ui.icon("lock", 0xFFFFC56D), ui.size(18, 18));
        lockBannerText = ui.text(L10n.tr("远端已锁屏"), 13, true);
        lockBannerText.setTextColor(Color.WHITE);
        lockBannerText.setPadding(ui.dp(8), 0, ui.dp(8), 0);
        lockBannerText.setAccessibilityLiveRegion(ACCESSIBILITY_LIVE_REGION_POLITE);
        lockBanner.addView(lockBannerText);
        lockSasButton = ui.action("Ctrl+Alt+Del", Color.WHITE, actions::secureAttention);
        lockSasButton.setContentDescription(L10n.tr("发送 Ctrl+Alt+Del"));
        lockSasButton.setTextSize(12);
        lockSasButton.setMinHeight(ui.dp(32));
        lockSasButton.setPadding(ui.dp(10), 0, ui.dp(10), 0);
        lockSasButton.setBackground(ui.background(0xFF3A4E73, 8));
        LinearLayout.LayoutParams sasParams = ui.size(-2, 32);
        sasParams.rightMargin = ui.dp(6);
        lockBanner.addView(lockSasButton, sasParams);
        lockKeyboardButton = ui.action(L10n.tr("键盘"), Color.WHITE, () -> {
            if (!keyboard.isOpen()) toggleKeyboard();
        });
        lockKeyboardButton.setTextSize(12);
        lockKeyboardButton.setMinHeight(ui.dp(32));
        lockKeyboardButton.setPadding(ui.dp(10), 0, ui.dp(10), 0);
        lockKeyboardButton.setBackground(ui.background(0xFF3B3E46, 8));
        LinearLayout.LayoutParams kbParams = ui.size(-2, 32);
        kbParams.rightMargin = ui.dp(2);
        lockBanner.addView(lockKeyboardButton, kbParams);
        ImageButton dismissLock = new ImageButton(context, null, android.R.attr.borderlessButtonStyle);
        dismissLock.setImageResource(android.R.drawable.ic_menu_close_clear_cancel);
        dismissLock.setColorFilter(0xFFD4D6DA);
        dismissLock.setScaleType(ImageView.ScaleType.FIT_CENTER);
        dismissLock.setPadding(ui.dp(10), ui.dp(10), ui.dp(10), ui.dp(10));
        dismissLock.setContentDescription(L10n.tr("知道了"));
        dismissLock.setOnClickListener(v -> { lockBannerDismissed = true; renderLockBanner(); });
        lockBanner.addView(dismissLock, ui.size(36, 36));
        LayoutParams lockLayout = new LayoutParams(-2, -2, Gravity.TOP | Gravity.CENTER_HORIZONTAL);
        lockLayout.setMargins(ui.dp(12), ui.dp(10), ui.dp(12), 0);
        lockBanner.setVisibility(GONE);
        addView(lockBanner, lockLayout);
        orb = new FrameLayout(context);
        orb.setContentDescription(L10n.tr("展开远程控制菜单"));
        orb.setFocusable(true);
        orb.setClipChildren(false);
        orb.setElevation(ui.dp(7));
        addView(orb, new LayoutParams(ui.dp(54), ui.dp(54)));
        // The face retracts at idle while the full button stays available for input.
        orbFace = new FrameLayout(context);
        orbFace.setImportantForAccessibility(IMPORTANT_FOR_ACCESSIBILITY_NO_HIDE_DESCENDANTS);
        orbFace.setBackground(ui.background(ui.dark?ui.surface:0xFFF5F5F7,27));
        orbFace.setElevation(ui.dp(7));
        orb.addView(orbFace, new LayoutParams(-1, -1));
        ImageView brand=new ImageView(context);brand.setImageResource(R.drawable.mobile_brand);brand.setScaleType(ImageView.ScaleType.CENTER_CROP);brand.setBackground(ui.background(Color.WHITE,23));brand.setClipToOutline(true);brand.setImportantForAccessibility(IMPORTANT_FOR_ACCESSIBILITY_NO);
        orbFace.addView(brand, new LayoutParams(ui.dp(46), ui.dp(46), Gravity.CENTER));
        drag(orb,orb,()->{if(menu==null)openMenu("controls");else closeMenu();});
        orb.setOnGenericMotionListener(CONSUME_MOUSE_BUTTONS);
        orbY = ui.dp(17);
        orb.setOnHoverListener((v, event) -> {
            if (event.getActionMasked() == MotionEvent.ACTION_HOVER_ENTER ||
                    event.getActionMasked() == MotionEvent.ACTION_HOVER_EXIT) {
                orbHovered = event.getActionMasked() == MotionEvent.ACTION_HOVER_ENTER;
                updateOrbIdleTimer();
            }
            return false;
        });
    }
    void setRelative(boolean value){relative=value;if(menu!=null&&menuPage.equals("controls"))openMenu("controls");}
    void setHostPlatform(String platform){
        hostPlatform = platform == null ? "" : platform;
        keyboard.setPlatform(hostPlatform);
        macHost = "macos".equals(hostPlatform);
        knownHost = !hostPlatform.isEmpty() && !"unknown".equals(hostPlatform);
        renderLockBanner();
        refreshGamepadStatus();
    }
    private String hostPlatform = "";
    private boolean macHost, knownHost;
    static final String SWAP_MAC_CTRL_CMD_KEY = "swapMacCtrlCmd";
    boolean swapMacCtrlCmd() {
        return macHost && !gameActive && inputDefaults != null && inputDefaults.getBoolean(SWAP_MAC_CTRL_CMD_KEY, false);
    }
    @Override public boolean dispatchKeyEventPreIme(KeyEvent event) {
        // A local IME may consume a hardware key before Activity.dispatchKeyEvent.
        return (keyboard.editor.isFocused() && actions.preImeKey(event)) || super.dispatchKeyEventPreIme(event);
    }
    private NativeSession gameSession;
    private RemoteVideoView gameVideo;
    private GamePadView gamePad;
    private boolean gameActive;
    private static final int EDIT_GAME_CONTROLS = 14;
    private static final int PIN_POINTER = 16;
    private static final int INVERT_WHEEL = 17;
    private static final int FOLLOW_POINTER = 18;
    private static final int KEYBOARD_MAPPING = 19;
    private static final int PORT_FORWARD = 20;
    private static final int REMOTE_FILES = 21;
    private static final int HOST_AUDIO = 22;
    private static final int LOCK_WORKSTATION = 23;
    boolean gameModeActive() { return gameActive; }
    boolean isEditingGameControls() { return gamePad != null && gamePad.isEditing(); }
    boolean toggleGameMouse() {
        return gameActive && gamePad.toggleGameMouse();
    }
    private boolean acceptsGameInput() {
        return gameActive && !pictureInPicture && !orbPressed && !keyboard.isOpen()
                && menu == null && waiting.getVisibility() == GONE;
    }
    private SharedPreferences inputDefaults;

    void attachGamePad(NativeSession session, RemoteVideoView video, SharedPreferences defaults) {
        gameSession = session;
        gameVideo = video;
        inputDefaults = defaults;
        gameMouseVisible = defaults.getBoolean(VirtualMousePreference.GAME_KEY, false);
        if (!session.isViewOnly() && defaults.getBoolean("gameMode", false)) setGameActive(true);
        refreshTouchCapability();
        video.setStreamFrameRate(settings.applied.frameRate);
    }
    private void toggleNativeTouch() {
        inputDefaults.edit().putBoolean("nativeTouch", !gameVideo.nativeTouchEnabled()).apply();
        refreshTouchCapability();
    }
    void refreshTouchCapability() {
        if (gameVideo == null) return;
        gameVideo.setNativeTouch(!gameSession.isViewOnly() && inputDefaults.getBoolean("nativeTouch", false));
        positionMouse();
        if (menu != null && menuPage.equals("controls")) openMenu("controls");
    }
    private GradientDrawable sessionStatusBackground() {
        return ui.background(0xB0202024, 14);
    }
    void showViewOnlyNotice() {
        TextView notice = ui.text(L10n.tr("当前处于仅观看模式"), 20, false);
        notice.setGravity(Gravity.CENTER);
        notice.setTextColor(Color.WHITE);
        notice.setBackground(sessionStatusBackground());
        notice.setPadding(ui.dp(20), ui.dp(12), ui.dp(20), ui.dp(12));
        LayoutParams layout = new LayoutParams(-2, -2, Gravity.TOP | Gravity.CENTER_HORIZONTAL);
        layout.setMargins(ui.dp(16), ui.dp(64), ui.dp(16), 0);
        addView(notice, layout);
        viewOnlyNotice = notice;
        notice.postDelayed(this::hideViewOnlyNotice, 3000);
    }
    private void hideViewOnlyNotice() {
        if (viewOnlyNotice == null) return;
        removeView(viewOnlyNotice);
        viewOnlyNotice = null;
    }
    private void toggleViewOnly() {
        if (gameSession == null) return;
        boolean enable = !gameSession.isViewOnly();
        actions.releasePhysicalKeys();
        if (enable) closeMenu();
        closeKeyboard();
        cancelMouseInput();
        gameSession.setViewOnly(enable);
        if (!enable) hideViewOnlyNotice();
        gameVideo.updateGestureExclusion();
        setGameActive(!enable && inputDefaults.getBoolean("gameMode", false));
        refreshTouchCapability();
        renderLockBanner();
        refreshGamepadStatus();
        renderAutoMatch();
        renderDpi();
        renderRemoteUpdate();
    }
    private void toggleGame() {
        closeMenu(); closeKeyboard(); cancelMouseInput();
        setGameActive(!gameActive);
        inputDefaults.edit().putBoolean("gameMode", gameActive).apply();
        refreshTouchCapability();
    }
    private void setGameActive(boolean active) {
        if (active != gameActive) actions.releasePhysicalKeys();
        gameActive = active;
        gameVideo.setGameMode(gameActive);
        gameVideo.setMouseBarMode(active ? Mode.FOLLOW : new VirtualMousePreference(inputDefaults).mode());
        if (gamePad == null) {
            gamePad = new GamePadView(getContext(), gameSession, gameVideo, this::acceptsGameInput, this::positionMouse);
            // Sibling layers let Android split simultaneous touches between the bar and the pad.
            FrameLayout safeArea = (FrameLayout) gameVideo.getParent();
            safeArea.addView(gamePad, safeArea.indexOfChild(gameVideo) + 1, new LayoutParams(-1, -1));
        }
        if (!active) gamePad.setEditing(false);
        updateGamePadVisibility();
    }
    private void updateGamePadVisibility() {
        if (gamePad != null)
            gamePad.setVisibility(gameActive && !pictureInPicture && waiting.getVisibility() == GONE ? VISIBLE : GONE);
    }
    void attachMouseBar(FrameLayout safeArea, int controlsIndex, VirtualMouseBar bar) {
        mouseBar=bar;
        // Keep the bar above the video for split touch, and below the orb and menu.
        safeArea.addView(bar,controlsIndex,new FrameLayout.LayoutParams(ui.dp(VirtualMouseBar.WIDTH_DP),ui.dp(VirtualMouseBar.HEIGHT_DP),Gravity.TOP|Gravity.LEFT));
        drag(bar.dragHandle,bar,null);
        bar.setVisibility(GONE);
    }
    void cancelMouseInput(){if(gameVideo!=null)gameVideo.releaseMouse();if(mouseBar!=null)mouseBar.cancelInput(); if(gameActive)gamePad.release();}
    void setPictureInPicture(boolean value){
        pictureInPicture=value;
        if(value){cancelMouseInput();closeMenu();closeKeyboard();}
        setVisibility(value?GONE:VISIBLE);updateGamePadVisibility();positionMouse();updateOrbIdleTimer();
        renderLockBanner();
    }
    void setRemoteLocked(boolean locked) {
        if (locked && !remoteLocked) lockBannerDismissed = false;
        remoteLocked = locked;
        renderLockBanner();
    }
    void setUnlockDialogShowing(boolean showing) {
        unlockDialogShowing = showing;
        renderLockBanner();
    }
    private void renderLockBanner() {
        boolean show = remoteLocked && !unlockDialogShowing && !lockBannerDismissed && !pictureInPicture;
        lockBanner.setVisibility(show ? VISIBLE : GONE);
        if (!show) return;
        boolean canControl = gameSession != null && !gameSession.isViewOnly();
        lockSasButton.setVisibility(canControl && "windows".equals(hostPlatform) ? VISIBLE : GONE);
        lockKeyboardButton.setVisibility(canControl ? VISIBLE : GONE);
        positionTopBanners();
    }
    void updateRemoteUpdateBanner(String text, int progress, boolean reconnecting, boolean dismissible) {
        boolean show = !pictureInPicture && text != null && !text.isEmpty();
        updateBanner.setVisibility(show ? VISIBLE : GONE);
        if (show) {
            if (!android.text.TextUtils.equals(updateBannerText.getText(), text)) {
                updateBannerText.setText(text);
            }
            updateBannerCancel.setVisibility(reconnecting ? VISIBLE : GONE);
            updateBannerDismiss.setVisibility(!reconnecting && dismissible ? VISIBLE : GONE);
            boolean showBar = progress >= 0 && progress <= 100;
            updateBannerProgress.setVisibility(showBar ? VISIBLE : GONE);
            if (showBar) updateBannerProgress.setProgress(progress);
        }
        positionTopBanners();
    }
    private void positionTopBanners() {
        int topMargin = ui.dp(10);
        if (updateBanner.getVisibility() == VISIBLE && lockBanner.getVisibility() == VISIBLE) {
            int offset = updateBanner.getHeight() > 0 ? updateBanner.getHeight() + ui.dp(8) : ui.dp(56);
            lockBanner.setTranslationY(offset);
        } else {
            lockBanner.setTranslationY(0);
        }
        if (updateBanner.getLayoutParams() instanceof LayoutParams p && p.topMargin != topMargin) {
            p.topMargin = topMargin;
            updateBanner.setLayoutParams(p);
        }
    }
    private boolean mouseVisible() { return gameActive ? gameMouseVisible : regularMouseVisible; }
    private void toggleMouse() {
        cancelMouseInput();
        if (gameActive) {
            gameMouseVisible = !gameMouseVisible;
            inputDefaults.edit().putBoolean(VirtualMousePreference.GAME_KEY, gameMouseVisible).apply();
        } else {
            actions.virtualMouse();
        }
        closeMenu();
    }
    /** Outside games the activity shares this preference with the settings page. */
    void setVirtualMouseVisible(boolean value) {
        if (regularMouseVisible == value) return;
        regularMouseVisible = value;
        positionMouse();
    }
    private void positionMouse(){
        if(mouseBar==null)return;
        boolean visible = gameSession != null && !gameSession.isViewOnly() &&
                VirtualMousePreference.shown(mouseVisible(), gameActive && gamePad.isEditing(),
                        pictureInPicture, waiting.getVisibility() != GONE);
        if (!visible) {
            if (mouseBar.getVisibility() == VISIBLE) cancelMouseInput();
            mouseBar.setVisibility(GONE);
            gameVideo.positionMouseBar(null, 0, 0);
            return;
        }
        float height = ui.dp(gameVideo.mouseBarHeightDp());
        float maxY = getHeight() - height - ui.dp(8);
        gameVideo.positionMouseBar(mouseBar, getWidth() - ui.dp(VirtualMouseBar.WIDTH_DP + 8), maxY);
        // Keep the pointer and viewport geometry while the panel temporarily hides the bar.
        mouseBar.setVisibility(menu == null ? VISIBLE : INVISIBLE);
    }
    void refreshSessionControls() { if (menu != null && menuPage.equals("controls")) openMenu("controls"); }
    void setMuted(boolean value){muted=value;if(menu!=null&&menuPage.equals("controls"))openMenu("controls");}
    boolean acceptsTouchpadScroll() { return menu == null && waiting.getVisibility() == GONE; }
    boolean acceptsRemappedMouseButton() {
        return acceptsTouchpadScroll() && !keyboard.isOpen() && (!gameActive || gameVideo.gameMouseCaptured());
    }
    boolean menuOpen() { return menu != null; }
    void dismissPanelOnBack() {
        if (remoteList != null) openMenu(browserReturnPage);
        else if (menuOpen()) closeMenu();
        else if (gameActive && gameVideo.gameMouseCaptured()) gameVideo.releaseMouse();
        else closeKeyboard();
    }
    void videoSize(int width,int height){waiting.setVisibility(GONE);updateGamePadVisibility();positionMouse();}
    void resetVideoStatistics(){statistics(new RemoteNetworkStatistics.Snapshot(network.report,0,0,0,Double.NaN,network.rtt,network.remoteEncoder,network.localDecoder,network.host,network.captureMethod));}
    void statistics(RemoteNetworkStatistics.Snapshot value){network=value;renderNetwork();}
    void videoSettings(RemoteVideoSettings value){
        settings=value;
        if(gameVideo!=null)gameVideo.setStreamFrameRate(value.applied.frameRate);
        renderVideoSettings();
    }
    void displayResolutions(RemoteDisplayResolutions value,int display){resolutions=value;resolutionDisplay=display;renderResolutions();}
    void displayDpi(RemoteDisplayDpi value, int display) { displayDpi = value; resolutionDisplay = display; renderDpi(); }
    void autoMatchResolution(RemoteAutoMatchResolution value) { autoMatch = value; renderAutoMatch(); }
    void remoteHostUpdater(RemoteHostUpdater value, String fallbackLatestVersion, boolean versionCheckOutdated) {
        hostUpdater = value;
        remoteUpdateFallbackVersion = fallbackLatestVersion == null ? "" : fallbackLatestVersion;
        remoteUpdateVersionOutdated = versionCheckOutdated;
        renderRemoteUpdate();
    }
    void refreshGamepadStatus() {
        if (gamepadCountView == null) return;
        boolean passthrough = actions.isGamepadPassthroughEnabled();
        boolean rumble = actions.isGamepadRumbleEnabled();
        updatingGamepadSwitches = true;
        if (gamepadPassthroughSwitch != null && gamepadPassthroughSwitch.isChecked() != passthrough) {
            gamepadPassthroughSwitch.setChecked(passthrough);
        }
        if (gamepadRumbleSwitch != null) {
            if (gamepadRumbleSwitch.isChecked() != rumble) gamepadRumbleSwitch.setChecked(rumble);
            gamepadRumbleSwitch.setEnabled(passthrough);
            gamepadRumbleSwitch.setAlpha(passthrough ? 1f : 0.45f);
        }
        updatingGamepadSwitches = false;
        int count = actions.connectedGamepadCount();
        String countText = count > 0 ? L10n.format("已连接 {0} 个手柄", count)
                : passthrough ? L10n.tr("未检测到本地手柄") : "";
        gamepadCountView.setText(countText);
        gamepadCountView.setVisibility(countText.isEmpty() ? GONE : VISIBLE);
        if (gamepadStatusView == null) return;
        String hint = "";
        boolean warning = false;
        if (passthrough && gameSession != null && gameSession.isConnected()) {
            String driver = gameSession.gamepadDriverStatus();
            if (gameSession.isViewOnly()) {
                hint = L10n.tr("当前为仅观看模式，游戏手柄输入已暂停。");
            } else if ("missing".equals(driver)) {
                hint = L10n.tr("被控端未安装 ViGEmBus 虚拟手柄驱动，请在被控端安装开源 ViGEmBus 驱动后重试。");
                warning = true;
            } else if ("permission_denied".equals(driver)) {
                hint = L10n.tr("被控端缺少 /dev/uinput 写权限，请在被控端配置 uinput 权限后重试。");
                warning = true;
            } else if ("unsupported".equals(driver)) {
                hint = L10n.tr("当前被控端系统暂不支持虚拟游戏手柄注入。");
            } else if (gameSession.hasHostInfo() && !gameSession.supportsGamepad()) {
                hint = L10n.tr("macos".equals(hostPlatform)
                        ? "当前被控端系统暂不支持虚拟游戏手柄注入。"
                        : "当前被控端版本暂不支持游戏手柄透传。");
            }
        }
        gamepadStatusView.setText(hint);
        gamepadStatusView.setVisibility(hint.isEmpty() ? GONE : VISIBLE);
        if (warning) {
            gamepadStatusView.setTextColor(ui.warning);
            gamepadStatusView.setBackground(ui.background(ui.warningSurface, 8));
            gamepadStatusView.setPadding(ui.dp(8), ui.dp(6), ui.dp(8), ui.dp(6));
        } else {
            gamepadStatusView.setTextColor(ui.secondary);
            gamepadStatusView.setBackground(null);
            gamepadStatusView.setPadding(0, ui.dp(4), 0, 0);
        }
    }
    void privacyScreen(RemotePrivacyScreen value){privacy=value;renderPrivacy();}
    void videoBottomChanged(int bottom) {
        if (bottom == videoBottom) return;
        videoBottom = bottom;
        positionPrivacyNotice();
    }

    private void positionPrivacyNotice() {
        if (privacyNotice.getVisibility() != VISIBLE || privacyNotice.getHeight() == 0) return;
        int gap = ui.dp(12);
        int limit = keyboard.isOpen() ? keyboard.getTop() : getHeight();
        int lowestTop = limit - privacyNotice.getHeight() - gap;
        // Use the letterbox below the video when available, or overlay its lower edge.
        float y = videoBottom > 0 ? Math.min(videoBottom + gap, lowestTop) : lowestTop;
        y = aboveOverlappingControl(y, mouseBar, gap);
        y = aboveOverlappingControl(y, orb, gap);
        privacyNotice.setY(Math.max(0, y));
    }

    private float aboveOverlappingControl(float y, View control, int gap) {
        if (control != null && control.getVisibility() == VISIBLE &&
                privacyNotice.getRight() > control.getX() && privacyNotice.getLeft() < control.getX() + control.getWidth() &&
                y + privacyNotice.getHeight() > control.getY() && y < control.getY() + control.getHeight()) {
            return control.getY() - privacyNotice.getHeight() - gap;
        }
        return y;
    }
    void filesChanged() {
        if (gameSession == null) return;
        if (fileList != null) fileList.notifyDataSetChanged();
        if (transferButton == null) return;
        SessionFiles files = gameSession.files;
        transferLabel(sendLabel, files.sendStatus());
        transferLabel(receiveLabel, files.receiveStatus());
        SessionFiles.Transfer only = files.size() == 1 ? files.get(0) : null;
        String title = files.size() == 0 ? "" : L10n.tr("文件传输") + " (" + files.size() + ")";
        if (only != null && only.canSave())
            title = L10n.tr(only.state == SessionFiles.State.SAVE_FAILED ? "重试" : "保存收到的文件");
        transferLabel(transferButton, title);
    }

    private void showTransfers() {
        SessionFiles files = gameSession.files;
        if (files.size() == 1 && files.get(0).canSave()) actions.saveFile(files.get(0).file);
        else if (files.size() > 0) openMenu("files");
    }

    private void transferLabel(TextView label, String status) {
        if (!status.contentEquals(label.getText())) label.setText(status);
        label.setVisibility(status.isEmpty() ? GONE : VISIBLE);
    }

    void dismissDialogs() {
        if (resolutionDialog != null) { resolutionDialog.dismiss(); resolutionDialog = null; }
        if (dpiDialog != null) { dpiDialog.dismiss(); dpiDialog = null; }
    }

    private void closeMenu(){closeMenu(true);}
    private void closeMenu(boolean restoreMouse){
        if (remoteList != null) { remoteList.close(); remoteList = null; }
        dismissDialogs();
        resolutionButton = resolutionFeedback = null;
        dpiSection = null;
        dpiButton = dpiFeedback = null;
        autoMatchSwitch = null;
        autoMatchFeedback = null;
        remoteUpdateSection = null;
        remoteUpdateButton = remoteUpdateStatus = null;
        remoteUpdateProgress = null;
        if (menu != null) { removeView(menu); menu = null; menuScroll = null; }
        if (shield != null) { removeView(shield); shield = null; }
        videoFeedback = sendLabel = receiveLabel = transferButton = null;
        fileList = null;
        privacyFeedback = privacyCaption = null;
        privacyButton = null;
        privacyIcon = null;
        pointerShackle = null;
        gamepadCountView = gamepadStatusView = null;
        gamepadPassthroughSwitch = gamepadRumbleSwitch = null;
        trafficCells = null;
        trafficRows = null;
        networkDetails = null;
        p2pDiagSection = natRow = punchRow = portMapRow = degradeRow = routeSection = null;
        natValue = punchValue = firewallBadge = portMapValue = degradeValue = null;
        routeButtons = null;
        encryptionLock = encryptionOpen = null;
        settingRows.clear();
        qualityButtons = null;
        qualityHostNotice = null;
        orb.setContentDescription(L10n.tr("展开远程控制菜单"));
        if (restoreMouse) positionMouse();
        updateOrbIdleTimer();
    }
    private void openMenu(String page){
        actions.releasePhysicalKeys();
        cancelMouseInput();
        closeMenu(false);menuPage=page;
        shield=new View(getContext());
        shield.setOnGenericMotionListener(CONSUME_MOUSE_BUTTONS);
        shield.setOnClickListener(v->closeMenu());addView(shield,new LayoutParams(-1,-1));
        menu=ui.column();menu.setPadding(ui.dp(12),ui.dp(12),ui.dp(12),ui.dp(12));ui.card(menu,18);menu.setElevation(ui.dp(12));
        menu.setClickable(true);
        menu.setOnGenericMotionListener(CONSUME_MOUSE_BUTTONS);
        menu.setImportantForAccessibility(IMPORTANT_FOR_ACCESSIBILITY_NO);
        LinearLayout header=ui.row();
        if (!page.equals("controls")) {
            boolean browser = page.equals("browser");
            String backTarget = browser ? browserReturnPage : "controls";
            header.addView(ui.iconButton("back", L10n.tr("files".equals(backTarget) ? "文件传输" : "返回控制栏"),
                    () -> openMenu(backTarget)), ui.size(28, 32));
        }
        String label = switch (page) {
            case "controls" -> "●  已连接";
            case "video" -> "画面设置";
            case "browser" -> "远端文件";
            case "files" -> "文件传输";
            default -> "网络状态";
        };
        boolean filePage = page.equals("files") || page.equals("browser");
        TextView title = ui.text(L10n.tr(label), filePage ? 17 : 14, true);
        header.addView(title,new LinearLayout.LayoutParams(0,-2,1));header.addView(ui.iconButton("close",L10n.tr("关闭控制栏"),this::closeMenu),ui.size(30,32));menu.addView(header);ui.gap(menu,9);
        if(page.equals("video")){videoFeedback=ui.text("",12,false);videoFeedback.setOnClickListener(v -> actions.retryVideoSettings());videoFeedback.setPadding(0,0,0,ui.dp(9));menu.addView(videoFeedback);}
        LinearLayout body = ui.column();
        if (page.equals("browser")) {
            remoteList = new RemoteFileList(ui, menu, gameSession, () -> openMenu("files"));
        } else if (page.equals("files")) {
            if (!gameSession.isViewOnly()) {
                LinearLayout buttons = ui.row();
                int teal = FileUi.teal(ui);
                buttons.addView(FileUi.button(ui, "display", L10n.tr("远端文件"), teal,
                        FileUi.tint(teal), () -> { browserReturnPage = "files"; openMenu("browser"); }),
                        new LinearLayout.LayoutParams(0, ui.dp(50), 1));
                buttons.addView(new View(getContext()), ui.size(10, 1));
                buttons.addView(FileUi.button(ui, "upload", L10n.tr("发送文件"), ui.blue,
                        FileUi.tint(ui.blue), actions::sendFile), new LinearLayout.LayoutParams(0, ui.dp(50), 1));
                menu.addView(buttons);
                ui.gap(menu, 8);
            }
            fileList = new SessionFileList(ui, gameSession.files, actions::saveFile,
                    gameSession.isViewOnly() ? null : gameSession::retryFile);
            fileList.attach(menu);
        } else {
            menuScroll = new ScrollView(getContext());
            menu.addView(menuScroll, new LinearLayout.LayoutParams(-1, 0, 1));
            menuScroll.addView(body);
            if (page.equals("network")) {
                // Reserve the scrollbar's width plus a gap before right-aligned statistics.
                menuScroll.setScrollBarStyle(View.SCROLLBARS_OUTSIDE_INSET);
                body.setPadding(0, 0, ui.dp(6), 0);
            }
        }
        if(page.equals("controls")){
            VirtualMousePreference mouse = new VirtualMousePreference(inputDefaults);
            Mode mode = inputDefaults == null ? Mode.MANUAL : mouse.mode();
            boolean pinned = mode == Mode.PINNED;
            boolean follows = mode == Mode.FOLLOW;
            boolean inverted = inputDefaults != null && inputDefaults.getBoolean(VirtualMousePreference.INVERT_WHEEL_KEY, false);
            boolean hostAudioSupported = gameSession != null && gameSession.supportsRemoteHostAudioMute();
            boolean hostAudioMuted = hostAudioSupported && gameSession.isHostLocalAudioMuted();
            boolean hostAudioAvailable = hostAudioSupported && !gameSession.isViewOnly();
            String[] labels={L10n.tr("键盘"),mouseVisible()?L10n.tr("收起鼠标"):L10n.tr("虚拟鼠标"),relative?L10n.tr("相对鼠标"):L10n.tr("绝对鼠标"),L10n.tr("显示器"),L10n.tr("画面设置"),muted?L10n.tr("静音"):L10n.tr("声音"),L10n.tr("文件传输"),L10n.tr("网络状态"),L10n.tr("剪贴板"),L10n.tr("隐私屏"),L10n.tr(gameActive?"退出游戏模式":"游戏模式"),L10n.tr("原生触控"),L10n.tr("仅观看"),L10n.tr("自动旋转屏幕"),L10n.tr("编辑游戏按键"),
                    L10n.tr(gameSession != null && gameSession.microphoneSharing ? "停止共享麦克风" :
                            gameSession != null && gameSession.microphonePending() ? "连接中…" : "共享麦克风"), L10n.tr("固定指针"), L10n.tr("翻转滚轮方向"), L10n.tr("跟随指针"), L10n.tr("按键映射"), L10n.tr("端口转发"), L10n.tr("远端文件"),
                    L10n.tr(hostAudioMuted ? "被控端静音" : "被控端外放"), L10n.tr("锁定远端")};
            String[] icons={"keyboard","mouse","mouse","display","sliders","audio","folder","chart","clipboard","eye","gamepad","mouse","monitor_eye","rotate","settings","microphone","cursor_lock","invert_wheel","cursor_follow","keyboard","tunnel","download",
                    hostAudioMuted ? "audio_off" : "audio", "lock"};
            Runnable[] clicks={()->{closeMenu();toggleKeyboard();},this::toggleMouse,actions::mouse,actions::display,()->openMenu("video"),actions::mute,()->openMenu("files"),()->openMenu("network"),actions::clipboard,actions::togglePrivacy,this::toggleGame,this::toggleNativeTouch,this::toggleViewOnly,
                    () -> { actions.setAutoRotate(!actions.autoRotate()); openMenu("controls"); },
                    () -> { closeMenu(); gamePad.setEditing(true); }, actions::toggleMicrophone,
                    () -> {
                        float startAngle = pointerShackle.getRotationY();
                        gameVideo.setFixedMousePointer(!pinned);
                        mouse.setMode(pinned ? Mode.MANUAL : Mode.PINNED);
                        openMenu("controls");
                        if (pointerShackle != null) {
                            pointerShackle.setRotationY(startAngle);
                            pointerShackle.animate().rotationY(pinned ? 180 : 0).setDuration(200).start();
                        }
                    },
                    () -> {
                        gameVideo.setInvertWheel(!inverted);
                        inputDefaults.edit().putBoolean(VirtualMousePreference.INVERT_WHEEL_KEY, !inverted).apply();
                        openMenu("controls");
                    },
                    () -> {
                        Mode next = follows ? Mode.MANUAL : Mode.FOLLOW;
                        gameVideo.setMouseBarMode(next);
                        mouse.setMode(next);
                        openMenu("controls");
                    },
                    () -> { closeMenu(); actions.releasePhysicalKeys(); actions.keyboardMapping(); },
                    () -> { closeMenu(); actions.releasePhysicalKeys(); actions.portForward(); },
                    () -> { browserReturnPage = "controls"; openMenu("browser"); },
                    actions::toggleHostAudio,
                    () -> { closeMenu(); actions.lockWorkstation(); }};
            menuColumns=controlColumns();
            java.util.List<Integer> visibleControls=new java.util.ArrayList<>();
            int[] controlOrder = {12, 0, 1, PIN_POINTER, FOLLOW_POINTER, INVERT_WHEEL, KEYBOARD_MAPPING, 2, 11, 10, EDIT_GAME_CONTROLS, 3, 4, 13, 5, HOST_AUDIO, 15, 8, REMOTE_FILES, 6, PORT_FORWARD, 7, 9, LOCK_WORKSTATION};
            for (int index : controlOrder) {
                if (index == EDIT_GAME_CONTROLS && !gameActive) continue;
                if ((index == PIN_POINTER || index == FOLLOW_POINTER) && (gameActive || gameVideo == null)) continue;
                if (index == INVERT_WHEEL && gameVideo == null) continue;
                if (index == KEYBOARD_MAPPING && (!knownHost || gameActive)) continue;
                if (index == PORT_FORWARD && gameSession == null) continue;
                if (index == REMOTE_FILES && (gameSession == null || gameSession.isViewOnly())) continue;
                if (index == HOST_AUDIO && gameSession == null) continue;
                if (index == LOCK_WORKSTATION && (gameSession == null || gameSession.isViewOnly() || !"windows".equals(hostPlatform))) continue;

                if (index == 12 && gameSession == null) continue;
                if (gameSession != null && gameSession.isViewOnly() &&
                        index != 3 && index != 4 && index != 5 && index != HOST_AUDIO && index != 7 && index != 12 && index != 13) continue;
                if (index == 15 && (gameSession == null || !gameSession.supportsMicrophone)) continue;
                if (index == 11 && (gameSession == null || !gameSession.supportsNativeTouch())) continue;
                if (index == 2 && gameVideo != null && (gameVideo.nativeTouchEnabled() || gameVideo.pointerPinned())) continue;
                if (gameActive && (index == 0 || index == 2 || index == INVERT_WHEEL)) continue;
                if (index == 9 && !privacy.desktopAvailable()) continue;
                // Fill the last column with the wheel so the pointer modes share a row.
                if (index == INVERT_WHEEL && visibleControls.indexOf(PIN_POINTER) == menuColumns - 1)
                    visibleControls.add(menuColumns - 1, index);
                else visibleControls.add(index);
            }
            int controlCount=visibleControls.size();
            for(int row=0;row<(controlCount+menuColumns-1)/menuColumns;row++){LinearLayout line=ui.row();for(int col=0;col<menuColumns;col++){int position=row*menuColumns+col;if(position>=controlCount){View spacer=new View(getContext());LinearLayout.LayoutParams p=new LinearLayout.LayoutParams(0,ui.dp(52),1);if(col>0)p.leftMargin=ui.dp(7);line.addView(spacer,p);continue;}int index=visibleControls.get(position);LinearLayout control=ui.column();control.setGravity(Gravity.CENTER);control.setBackground(ui.background(ui.dark?ui.control:0xFFF0F0F2,10));MobileUi.Icon icon=ui.icon(icons[index],ui.ink);
                    control.addView(index == PIN_POINTER ? pointerLockIcon(icon, pinned) : icon, ui.size(19,19));
                    ui.gap(control,3);TextView caption=ui.text(labels[index],10,false);caption.setPadding(ui.dp(3),0,ui.dp(3),0);caption.setMaxLines(2);caption.setAutoSizeTextTypeUniformWithConfiguration(8,10,1,android.util.TypedValue.COMPLEX_UNIT_SP);caption.setGravity(Gravity.CENTER);control.addView(caption,new LinearLayout.LayoutParams(-1,ui.dp(24)));control.setContentDescription(labels[index]);control.setClickable(true);control.setFocusable(true);control.setOnClickListener(v->clicks[index].run());
                    if ((index == 1 && gameActive && gameMouseVisible)
                            || (index == 11 && gameVideo.nativeTouchEnabled()) || (index == 12 && gameSession.isViewOnly())
                            || (index == 8 && gameSession != null && gameSession.clipboardSync.enabled())
                            || (index == 15 && gameSession.microphoneSharing) || (index == 13 && actions.autoRotate())
                            || (index == PIN_POINTER && pinned) || (index == FOLLOW_POINTER && follows)
                            || (index == INVERT_WHEEL && inverted)
                            || (index == PORT_FORWARD && gameSession != null && gameSession.activePortForwardCount() > 0)
                            || (index == HOST_AUDIO && hostAudioMuted)) {
                        control.setSelected(true);
                        control.setBackground(ui.background(ui.accentSurface,10));
                    }
                    if (index == HOST_AUDIO && !hostAudioAvailable) {
                        control.setAlpha(0.45f);
                        control.setContentDescription(labels[index] + "，" + L10n.tr(
                                gameSession != null && gameSession.isViewOnly()
                                        ? "当前处于仅观看模式"
                                        : "被控端当前不支持控制外放声音"));
                    }
                    if(index==9){privacyButton=control;privacyIcon=icon;privacyCaption=caption;}
                    LinearLayout.LayoutParams p=new LinearLayout.LayoutParams(0,ui.dp(52),1);if(col>0)p.leftMargin=ui.dp(7);line.addView(control,p);
                }body.addView(line);if((row+1)*menuColumns<controlCount)ui.gap(body,7);}
            privacyFeedback=ui.text("",11,false);privacyFeedback.setTextColor(ui.secondary);privacyFeedback.setPadding(0,ui.dp(7),0,0);privacyFeedback.setAccessibilityLiveRegion(ACCESSIBILITY_LIVE_REGION_POLITE);body.addView(privacyFeedback);renderPrivacy();
            if (gameSession != null) {
                ui.gap(body, 8);
                LinearLayout gpCard = ui.column();
                gpCard.setBackground(ui.background(ui.dark ? ui.control : 0xFFF0F0F2, 10));
                gpCard.setPadding(ui.dp(10), ui.dp(8), ui.dp(10), ui.dp(8));
                LinearLayout gpHeader = ui.row();
                gpHeader.addView(ui.icon("gamepad", ui.ink), ui.size(16, 16));
                TextView gpTitle = ui.text(L10n.tr("游戏手柄"), 12, true);
                gpTitle.setPadding(ui.dp(6), 0, ui.dp(6), 0);
                gpHeader.addView(gpTitle, new LinearLayout.LayoutParams(0, -2, 1));
                gamepadCountView = ui.text("", 11, false);
                gamepadCountView.setTextColor(ui.secondary);
                gpHeader.addView(gamepadCountView);
                gpCard.addView(gpHeader);
                ui.gap(gpCard, 4);
                gamepadPassthroughSwitch = new Switch(getContext());
                gamepadPassthroughSwitch.setText(L10n.tr("游戏手柄透传"));
                gamepadPassthroughSwitch.setTextSize(12);
                gamepadPassthroughSwitch.setTextColor(ui.ink);
                gamepadPassthroughSwitch.setOnCheckedChangeListener((btn, checked) -> {
                    if (updatingGamepadSwitches) return;
                    actions.toggleGamepadPassthrough(checked);
                    refreshGamepadStatus();
                });
                gpCard.addView(gamepadPassthroughSwitch, ui.size(-1, 34));
                gamepadRumbleSwitch = new Switch(getContext());
                gamepadRumbleSwitch.setText(L10n.tr("手柄震动反馈"));
                gamepadRumbleSwitch.setTextSize(12);
                gamepadRumbleSwitch.setTextColor(ui.ink);
                gamepadRumbleSwitch.setOnCheckedChangeListener((btn, checked) -> {
                    if (updatingGamepadSwitches) return;
                    actions.toggleGamepadRumble(checked);
                    refreshGamepadStatus();
                });
                gpCard.addView(gamepadRumbleSwitch, ui.size(-1, 34));
                gamepadStatusView = ui.text("", 11, false);
                gamepadStatusView.setAccessibilityLiveRegion(ACCESSIBILITY_LIVE_REGION_POLITE);
                LinearLayout.LayoutParams statusLp = new LinearLayout.LayoutParams(-1, -2);
                statusLp.topMargin = ui.dp(4);
                gpCard.addView(gamepadStatusView, statusLp);
                body.addView(gpCard);
                refreshGamepadStatus();
            }
            ui.gap(body,7);
            sendLabel=ui.text("",11,false);sendLabel.setTextColor(ui.secondary);sendLabel.setAccessibilityLiveRegion(ACCESSIBILITY_LIVE_REGION_POLITE);body.addView(sendLabel);
            receiveLabel=ui.text("",11,false);receiveLabel.setTextColor(ui.secondary);receiveLabel.setAccessibilityLiveRegion(ACCESSIBILITY_LIVE_REGION_POLITE);body.addView(receiveLabel);
            transferButton = ui.action("", ui.blue, this::showTransfers);
            transferButton.setTextSize(13);
            body.addView(transferButton);
            filesChanged();
        }else if(page.equals("network")){
            networkPage(body);
        }else if(page.equals("video")){
            TextView resolutionTitle=ui.text(L10n.tr("被控端分辨率"),12,false);resolutionTitle.setTextColor(ui.secondary);body.addView(resolutionTitle);ui.gap(body,5);
            resolutionButton=ui.action("",ui.ink,this::chooseResolution);resolutionButton.setTextSize(13);resolutionButton.setBackground(ui.background(ui.dark?ui.control:0xFFF0F0F2,7));body.addView(resolutionButton,ui.size(-1,34));
            resolutionFeedback=ui.text("",12,false);resolutionFeedback.setTextColor(ui.secondary);resolutionFeedback.setAccessibilityLiveRegion(ACCESSIBILITY_LIVE_REGION_POLITE);body.addView(resolutionFeedback);ui.gap(body,10);renderResolutions();

            autoMatchSwitch = new Switch(getContext());
            autoMatchSwitch.setText(L10n.tr("自动匹配本机分辨率"));
            autoMatchSwitch.setTextSize(13);
            autoMatchSwitch.setTextColor(ui.ink);
            autoMatchSwitch.setOnCheckedChangeListener((btn, checked) -> {
                if (updatingAutoMatchSwitch) return;
                actions.toggleAutoMatchResolution(checked);
            });
            body.addView(autoMatchSwitch, ui.size(-1, 36));
            autoMatchFeedback = ui.text("", 11, false);
            autoMatchFeedback.setTextColor(ui.secondary);
            autoMatchFeedback.setAccessibilityLiveRegion(ACCESSIBILITY_LIVE_REGION_POLITE);
            body.addView(autoMatchFeedback);
            ui.gap(body, 12);
            renderAutoMatch();

            dpiSection = ui.column();
            TextView dpiTitle = ui.text(L10n.tr("缩放比例 (DPI)"), 12, false);
            dpiTitle.setTextColor(ui.secondary);
            dpiSection.addView(dpiTitle);
            ui.gap(dpiSection, 5);
            dpiButton = ui.action("", ui.ink, this::chooseDpi);
            dpiButton.setTextSize(13);
            dpiButton.setBackground(ui.background(ui.dark ? ui.control : 0xFFF0F0F2, 7));
            dpiSection.addView(dpiButton, ui.size(-1, 34));
            dpiFeedback = ui.text("", 12, false);
            dpiFeedback.setTextColor(ui.secondary);
            dpiFeedback.setAccessibilityLiveRegion(ACCESSIBILITY_LIVE_REGION_POLITE);
            dpiSection.addView(dpiFeedback);
            ui.gap(dpiSection, 12);
            body.addView(dpiSection);
            renderDpi();

            buildQualityPicker(body);
            ui.gap(body, 12);
            settingRows.add(new SettingRow(body,1,L10n.tr("画面采集帧率"),new String[]{"30 fps","60 fps","120 fps","144 fps"},new int[]{30,60,120,144}));ui.gap(body,12);
            settingRows.add(new SettingRow(body,2,L10n.tr("画面偏好"),RemoteVideoSettings.preferences(),new int[]{0,1,2}));renderVideoSettings();

            remoteUpdateSection = ui.column();
            ui.gap(remoteUpdateSection, 12);
            ui.divider(remoteUpdateSection);
            ui.gap(remoteUpdateSection, 10);
            TextView ruTitle = ui.text(L10n.tr("远程升级被控端"), 12, false);
            ruTitle.setTextColor(ui.secondary);
            remoteUpdateSection.addView(ruTitle);
            ui.gap(remoteUpdateSection, 6);
            remoteUpdateButton = ui.action("", ui.blue, actions::triggerRemoteUpdate);
            remoteUpdateButton.setTextSize(13);
            remoteUpdateButton.setMinHeight(ui.dp(34));
            remoteUpdateButton.setBackground(ui.background(ui.dark ? ui.control : 0xFFF0F0F2, 7));
            remoteUpdateSection.addView(remoteUpdateButton, ui.size(-1, 34));
            remoteUpdateProgress = new ProgressBar(getContext(), null, android.R.attr.progressBarStyleHorizontal);
            remoteUpdateProgress.setMax(100);
            remoteUpdateProgress.setVisibility(GONE);
            LinearLayout.LayoutParams ruProgParams = new LinearLayout.LayoutParams(-1, ui.dp(6));
            ruProgParams.topMargin = ui.dp(6);
            remoteUpdateSection.addView(remoteUpdateProgress, ruProgParams);
            remoteUpdateStatus = ui.text("", 11, false);
            remoteUpdateStatus.setTextColor(ui.secondary);
            remoteUpdateStatus.setPadding(0, ui.dp(4), 0, 0);
            remoteUpdateStatus.setAccessibilityLiveRegion(ACCESSIBILITY_LIVE_REGION_POLITE);
            remoteUpdateSection.addView(remoteUpdateStatus);
            body.addView(remoteUpdateSection);
            renderRemoteUpdate();
        }
        if (!filePage) {
            ui.gap(menu, 9);
            TextView disconnect = ui.action(L10n.tr("断开连接"), Color.WHITE, () -> {
                closeMenu(); closeKeyboard(); actions.disconnect();
            });
            disconnect.setMinHeight(ui.dp(34));
            disconnect.setTextSize(14);
            disconnect.setBackground(ui.background(DANGER_FILL, 8));
            menu.addView(disconnect, ui.size(-1, 34));
        }
        addView(menu,new LayoutParams(panelWidth(getWidth()),panelHeight(getHeight())));orb.bringToFront();orb.setContentDescription(L10n.tr("收起远程控制菜单"));
        positionMouse();
        updateOrbIdleTimer();
    }
    private void renderPrivacy(){
        boolean showPrivacy = privacy.desktopAvailable() && (gameSession == null || !gameSession.isViewOnly());
        if (menu != null && menuPage.equals("controls") && (privacyButton != null) != showPrivacy) {
            openMenu("controls");return;
        }
        long now=android.os.SystemClock.elapsedRealtime();privacy.tick(now);
        String warning = privacy.sessionWarning(now);
        // Acknowledging a warning hides it until the privacy state changes.
        if (!android.text.TextUtils.equals(privacyNoticeText.getText(), warning)) {
            privacyNotice.setVisibility(warning.isEmpty() ? GONE : VISIBLE);
            privacyNoticeText.setText(warning);
        }
        if (privacyFeedback != null) {
            String feedback = privacy.feedback(now);
            if (!android.text.TextUtils.equals(privacyFeedback.getText(), feedback)) privacyFeedback.setText(feedback);
            privacyFeedback.setVisibility(feedback.isEmpty() ? GONE : VISIBLE);
        }
        if(privacyButton==null)return;
        boolean enabled=privacy.enabled(now);String action=privacy.active()?L10n.tr("关闭隐私屏"):L10n.tr("开启隐私屏");
        privacyIcon.setName(enabled?"eye_off":"eye");
        privacyCaption.setText(privacy.buttonTitle(now));
        privacyButton.setSelected(enabled);
        privacyButton.setContentDescription(action+"，"+privacy.status(now));
        privacyButton.setEnabled(privacy.canToggle(now));privacyButton.setAlpha(privacyButton.isEnabled()?1f:.45f);
    }
    private final class SettingRow {
        final int field;final int[] values;final SegmentedControl group;
        SettingRow(LinearLayout body,int field,String title,String[] labels,int[] values){
            this.field=field;this.values=values;
            TextView label=ui.text(title,12,false);label.setTextColor(ui.secondary);body.addView(label);ui.gap(body,5);
            group=new SegmentedControl(ui,labels,selectionIndex(),settings.supported,index->actions.videoSettings(field,values[index]));
            group.setPadding(ui.dp(2),ui.dp(2),ui.dp(2),ui.dp(2));body.addView(group);
            for(int i=0;i<labels.length;i++){
                TextView button=(TextView)group.getChildAt(i);button.setTextSize(12);button.setMinHeight(ui.dp(28));button.setSingleLine();button.setAutoSizeTextTypeUniformWithConfiguration(9,12,1,android.util.TypedValue.COMPLEX_UNIT_SP);button.setContentDescription(title+"，"+labels[i]);
                button.setLayoutParams(new LinearLayout.LayoutParams(0,ui.dp(28),1));
            }
        }
        int selectionIndex(){
            if (!settings.pending && settings.appliedRequestId < 0) return -1;
            int selected=field==0?settings.selection.quality:field==1?settings.selection.frameRate:settings.selection.preference;
            for(int i=0;i<values.length;i++)if(values[i]==selected)return i;return 0;
        }
        void render(){
            group.setSelection(selectionIndex());group.setOptionsEnabled(settings.supported);
            if(field==1) for(int i=0;i<values.length;i++)
                group.getChildAt(i).setVisibility(values[i]<=60||settings.highFrameRate?VISIBLE:GONE);
        }
    }
    private void renderResolutions(){
        if(resolutionButton==null)return;
        RemoteDisplayResolutions.Display display=resolutions.display(resolutionDisplay);
        boolean enabled=(gameSession == null || !gameSession.isViewOnly()) && display!=null&&!display.modes.isEmpty()&&!resolutions.pending;
        resolutionButton.setText(display==null?L10n.tr("设备不支持"):display.current.label()+" ▾");
        resolutionButton.setEnabled(enabled);resolutionButton.setAlpha(enabled?1f:.45f);
        String feedback=resolutions.feedback();resolutionFeedback.setText(feedback);resolutionFeedback.setVisibility(feedback.isEmpty()?GONE:VISIBLE);
    }
    private void chooseResolution(){
        RemoteDisplayResolutions.Display display=resolutions.display(resolutionDisplay);
        if(display==null||resolutions.pending||display.modes.isEmpty())return;
        String[] labels=new String[display.modes.size()];int selected=-1;
        for(int i=0;i<labels.length;i++){labels[i]=display.modes.get(i).label();if(display.current.same(display.modes.get(i)))selected=i;}
        if (resolutionDialog != null) { resolutionDialog.dismiss(); resolutionDialog = null; }
        android.app.AlertDialog dialog = new android.app.AlertDialog.Builder(getContext()).setTitle(L10n.tr("被控端分辨率"))
            .setSingleChoiceItems(labels,selected,(d,index)->{
                d.dismiss();
                RemoteDisplayResolutions.Display current=resolutions.display(resolutionDisplay);
                if(current!=null&&current.id==display.id&&current.key.equals(display.key))actions.displayResolution(display.modes.get(index));
            }).setNegativeButton(L10n.tr("取消"),null).create();
        resolutionDialog = dialog;
        dialog.setOnDismissListener(d -> { if (resolutionDialog == dialog) resolutionDialog = null; });
        dialog.show();
    }
    private void renderAutoMatch() {
        if (autoMatchSwitch == null || autoMatchFeedback == null) return;
        boolean available = (gameSession == null || !gameSession.isViewOnly())
                && autoMatch.supported && !autoMatch.pending;
        updatingAutoMatchSwitch = true;
        autoMatchSwitch.setChecked(autoMatch.enabled);
        autoMatchSwitch.setEnabled(available);
        autoMatchSwitch.setAlpha(available ? 1f : 0.45f);
        updatingAutoMatchSwitch = false;
        String feedback = autoMatch.feedback();
        autoMatchFeedback.setText(feedback);
        autoMatchFeedback.setVisibility(feedback.isEmpty() ? GONE : VISIBLE);
    }
    private void renderDpi() {
        if (dpiSection == null || dpiButton == null || dpiFeedback == null) return;
        RemoteDisplayDpi.Entry entry = displayDpi.entry(resolutionDisplay);
        boolean visible = displayDpi.isHostSupported() && entry != null && entry.hasChoices();
        dpiSection.setVisibility(visible ? VISIBLE : GONE);
        if (!visible) return;
        boolean enabled = (gameSession == null || !gameSession.isViewOnly()) && !entry.isPending();
        dpiButton.setText(displayDpi.currentLabel(resolutionDisplay) + " ▾");
        dpiButton.setEnabled(enabled);
        dpiButton.setAlpha(enabled ? 1f : 0.45f);
        String feedback = displayDpi.feedback(resolutionDisplay);
        dpiFeedback.setText(feedback);
        dpiFeedback.setVisibility(feedback.isEmpty() ? GONE : VISIBLE);
    }
    private void chooseDpi() {
        RemoteDisplayDpi.Entry entry = displayDpi.entry(resolutionDisplay);
        if (entry == null || !entry.hasChoices() || entry.isPending()) return;
        java.util.List<Integer> scales = entry.supportedScales;
        String[] labels = new String[scales.size()];
        int selected = -1;
        for (int i = 0; i < scales.size(); i++) {
            int scale = scales.get(i);
            labels[i] = RemoteDisplayDpi.scaleLabel(scale, entry.recommendedDpiPercent);
            if (scale == entry.currentDpiPercent) selected = i;
        }
        if (dpiDialog != null) { dpiDialog.dismiss(); dpiDialog = null; }
        android.app.AlertDialog dialog = new android.app.AlertDialog.Builder(getContext())
                .setTitle(L10n.tr("缩放比例 (DPI)"))
                .setSingleChoiceItems(labels, selected, (d, index) -> {
                    d.dismiss();
                    actions.displayDpi(scales.get(index));
                })
                .setNegativeButton(L10n.tr("取消"), null)
                .create();
        dpiDialog = dialog;
        dialog.setOnDismissListener(d -> { if (dpiDialog == dialog) dpiDialog = null; });
        dialog.show();
    }
    private void renderRemoteUpdate() {
        if (remoteUpdateSection == null || remoteUpdateButton == null) return;
        boolean visible = hostUpdater != null && hostUpdater.isSupported()
                && (gameSession == null || !gameSession.isViewOnly());
        remoteUpdateSection.setVisibility(visible ? VISIBLE : GONE);
        if (!visible) return;
        boolean enabled = !hostUpdater.isBusy();
        remoteUpdateButton.setText(hostUpdater.buttonText(remoteUpdateFallbackVersion, remoteUpdateVersionOutdated));
        remoteUpdateButton.setEnabled(enabled);
        remoteUpdateButton.setAlpha(enabled ? 1f : 0.45f);
        int progress = hostUpdater.progressBarPercent();
        boolean showBar = progress >= 0 && progress <= 100;
        remoteUpdateProgress.setVisibility(showBar ? VISIBLE : GONE);
        if (showBar) remoteUpdateProgress.setProgress(progress);
        String status = hostUpdater.statusText(remoteUpdateFallbackVersion);
        remoteUpdateStatus.setText(status);
        remoteUpdateStatus.setVisibility(status.isEmpty() ? GONE : VISIBLE);
        remoteUpdateStatus.setTextColor(hostUpdater.stage() == RemoteHostUpdater.Stage.FAILED ? ui.red
                : hostUpdater.stage() == RemoteHostUpdater.Stage.UP_TO_DATE ? ui.green : ui.secondary);
    }
    private void buildQualityPicker(LinearLayout body) {
        String title = L10n.tr("画面质量");
        TextView label = ui.text(title, 12, false);
        label.setTextColor(ui.secondary);
        body.addView(label);
        ui.gap(body, 5);
        String[] labels = RemoteVideoSettings.qualityLabels();
        qualityButtons = new TextView[labels.length];
        LinearLayout row1 = ui.row();
        LinearLayout row2 = ui.row();
        for (int i = 0; i < labels.length; i++) {
            final int tier = i;
            TextView pill = ui.action(labels[i], ui.ink, () -> actions.videoSettings(0, tier));
            pill.setTextSize(12);
            pill.setSingleLine();
            pill.setAutoSizeTextTypeUniformWithConfiguration(9, 12, 1, android.util.TypedValue.COMPLEX_UNIT_SP);
            pill.setMinHeight(ui.dp(30));
            pill.setPadding(ui.dp(6), 0, ui.dp(6), 0);
            pill.setContentDescription(title + "，" + labels[i]);
            LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(0, ui.dp(30), 1);
            if (i < 3) {
                if (i > 0) lp.leftMargin = ui.dp(6);
                row1.addView(pill, lp);
            } else {
                if (i > 3) lp.leftMargin = ui.dp(6);
                row2.addView(pill, lp);
            }
            qualityButtons[i] = pill;
        }
        body.addView(row1);
        ui.gap(body, 6);
        body.addView(row2);
        qualityHostNotice = ui.text(RemoteVideoSettings.legacyQualityNotice(), 11, false);
        qualityHostNotice.setTextColor(ui.secondary);
        qualityHostNotice.setPadding(0, ui.dp(5), 0, 0);
        qualityHostNotice.setAccessibilityLiveRegion(ACCESSIBILITY_LIVE_REGION_POLITE);
        qualityHostNotice.setVisibility(GONE);
        body.addView(qualityHostNotice);
    }
    private void renderQualityPicker() {
        if (qualityButtons == null) return;
        int selected = (!settings.pending && settings.appliedRequestId < 0) ? -1 : settings.selection.quality;
        boolean enabled = settings.supported;
        boolean legacy = settings.isLegacyQualityHost();
        for (int i = 0; i < qualityButtons.length; i++) {
            TextView pill = qualityButtons[i];
            boolean isSelected = i == selected;
            boolean extendedTier = i > RemoteVideoSettings.LEGACY_MAX_QUALITY;
            pill.setSelected(isSelected);
            pill.setEnabled(enabled);
            pill.setAlpha(!enabled ? 0.45f : (legacy && extendedTier ? 0.65f : 1f));
            pill.setBackground(ui.background(
                    isSelected ? ui.primaryFill : (ui.dark ? ui.control : 0xFFF0F0F2), 8));
            pill.setTextColor(isSelected ? Color.WHITE : ui.ink);
        }
        if (qualityHostNotice != null) {
            qualityHostNotice.setVisibility(legacy ? VISIBLE : GONE);
        }
    }
    private void renderVideoSettings(){
        if (videoFeedback != null) {
            String feedback = settings.feedback();
            videoFeedback.setText(feedback);
            videoFeedback.setEnabled(settings.failed);
            videoFeedback.setTextColor(settings.failed ? ui.blue : ui.secondary);
            videoFeedback.setVisibility(feedback.isEmpty() ? GONE : VISIBLE);
        }
        renderQualityPicker();
        for(SettingRow row:settingRows)row.render();
    }
    private void networkPage(LinearLayout body){
        endpointsExpanded = false;
        trafficCells=new TextView[4][3];trafficRows=new LinearLayout[4];String[] names={L10n.tr("视频"),L10n.tr("音频"),L10n.tr("数据"),L10n.tr("合计")};
        LinearLayout heading=trafficRow(body,"",new TextView[3],false);((TextView)heading.getChildAt(1)).setText(L10n.tr("接收"));((TextView)heading.getChildAt(2)).setText(L10n.tr("发送"));((TextView)heading.getChildAt(3)).setText(L10n.tr("丢包率"));
        for(int i=0;i<heading.getChildCount();i++)((TextView)heading.getChildAt(i)).setTextColor(ui.secondary);
        for(int i=0;i<4;i++)trafficRows[i]=trafficRow(body,names[i],trafficCells[i],i==3);
        ui.gap(body,10);ui.divider(body);ui.gap(body,10);
        String[] titles={L10n.tr("帧率"),L10n.tr("目标帧率"),L10n.tr("分辨率"),L10n.tr("画面延时"),L10n.tr("连接延时（RTT）"),L10n.tr("连接方式"),L10n.tr("本端地址"),L10n.tr("对端地址"),L10n.tr("媒体加密"),L10n.tr("控制端"),L10n.tr("被控端"),L10n.tr("采集方式"),L10n.tr("被控端编码器"),L10n.tr("控制端解码器")};networkDetails=new TextView[titles.length];
        for(int i=0;i<titles.length;i++){LinearLayout row=ui.row();
            boolean longValue=i>=LOCAL_ENDPOINT && i!=ENCRYPTION;
            TextView title=ui.text(titles[i],12,false);title.setTextColor(ui.secondary);row.addView(title,longValue?new LinearLayout.LayoutParams(-2,-2):new LinearLayout.LayoutParams(0,-2,1));
            if(i==ENCRYPTION){encryptionLock=ui.icon("lock",ui.green);encryptionOpen=ui.icon("unlock",ui.secondary);for(View icon:new View[]{encryptionLock,encryptionOpen}){LinearLayout.LayoutParams p=ui.size(14,14);p.rightMargin=ui.dp(4);row.addView(icon,p);}}
            TextView value=ui.text("—",12,false);value.setFontFeatureSettings("tnum");
            if(longValue){value.setGravity(Gravity.END);value.setSingleLine();value.setEllipsize(android.text.TextUtils.TruncateAt.MARQUEE);value.setMarqueeRepeatLimit(-1);value.setSelected(true);LinearLayout.LayoutParams p=new LinearLayout.LayoutParams(0,-2,1);p.leftMargin=ui.dp(8);row.addView(value,p);}else row.addView(value);
            if(i==CONNECTION_MODE) {
                row.setOnClickListener(v -> { endpointsExpanded=!endpointsExpanded; renderNetwork(); });
            }
            networkDetails[i]=value;
            LinearLayout.LayoutParams layout=new LinearLayout.LayoutParams(-1,-2);
            if(i>0)layout.topMargin=ui.dp(7);
            body.addView(row,layout);
        }

        p2pDiagSection = ui.column();
        ui.gap(p2pDiagSection, 10);
        ui.divider(p2pDiagSection);
        ui.gap(p2pDiagSection, 8);
        LinearLayout diagCard = ui.column();
        diagCard.setBackground(ui.background(ui.dark ? ui.control : 0xFFF4F5F8, 8));
        diagCard.setPadding(ui.dp(8), ui.dp(6), ui.dp(8), ui.dp(6));
        natValue = ui.text("", 11, false);
        natRow = diagRow(diagCard, "NAT", natValue, false);
        punchValue = ui.text("", 11, false);
        punchRow = diagRow(diagCard, L10n.tr("打洞"), punchValue, true);
        firewallBadge = ui.text(L10n.tr("防火墙拦截"), 10, true);
        firewallBadge.setTextColor(Color.WHITE);
        firewallBadge.setBackground(ui.background(DANGER_FILL, 6));
        firewallBadge.setPadding(ui.dp(6), ui.dp(2), ui.dp(6), ui.dp(2));
        firewallBadge.setVisibility(GONE);
        LinearLayout.LayoutParams fwLp = ui.size(-2, -2);
        fwLp.leftMargin = ui.dp(6);
        punchRow.addView(firewallBadge, fwLp);
        portMapValue = ui.text("", 11, false);
        portMapRow = diagRow(diagCard, L10n.tr("端口映射"), portMapValue, true);
        degradeValue = ui.text("", 11, false);
        degradeValue.setTextColor(ui.warning);
        degradeRow = diagRow(diagCard, L10n.tr("自动降级"), degradeValue, true);
        p2pDiagSection.addView(diagCard);
        p2pDiagSection.setVisibility(GONE);
        body.addView(p2pDiagSection);

        routeSection = ui.column();
        ui.gap(routeSection, 10);
        ui.divider(routeSection);
        ui.gap(routeSection, 8);
        TextView routeTitle = ui.text(L10n.tr("网络路由"), 12, false);
        routeTitle.setTextColor(ui.secondary);
        routeSection.addView(routeTitle);
        ui.gap(routeSection, 6);
        LinearLayout routeRow = ui.row();
        String[] routeLabels = {L10n.tr("自动"), L10n.tr("UDP 中继"), L10n.tr("TCP 中继"), L10n.tr("重打洞")};
        Runnable[] routeActions = {
                () -> actions.switchNetworkRoute(NativeSession.ROUTE_AUTO),
                () -> actions.switchNetworkRoute(NativeSession.ROUTE_FORCE_RELAY_UDP),
                () -> actions.switchNetworkRoute(NativeSession.ROUTE_FORCE_RELAY_TCP_TLS),
                actions::restartP2pPunch
        };
        routeButtons = new TextView[4];
        for (int i = 0; i < 4; i++) {
            TextView btn = ui.action(routeLabels[i], ui.ink, routeActions[i]);
            btn.setTextSize(11);
            btn.setSingleLine();
            btn.setAutoSizeTextTypeUniformWithConfiguration(8, 11, 1, android.util.TypedValue.COMPLEX_UNIT_SP);
            btn.setMinHeight(ui.dp(32));
            btn.setPadding(ui.dp(4), 0, ui.dp(4), 0);
            btn.setBackground(ui.background(ui.dark ? ui.control : 0xFFF0F0F2, 7));
            LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(0, ui.dp(32), 1);
            if (i > 0) lp.leftMargin = ui.dp(5);
            routeRow.addView(btn, lp);
            routeButtons[i] = btn;
        }
        routeSection.addView(routeRow);
        routeSection.setVisibility(gameSession != null && !gameSession.isDirectSession() ? VISIBLE : GONE);
        body.addView(routeSection);
        renderNetwork();
    }
    private LinearLayout diagRow(LinearLayout parent, String labelText, TextView valueView, boolean topGap) {
        LinearLayout row = ui.row();
        TextView label = ui.text(labelText, 11, false);
        label.setTextColor(ui.secondary);
        row.addView(label, new LinearLayout.LayoutParams(-2, -2));
        valueView.setFontFeatureSettings("tnum");
        valueView.setGravity(Gravity.END);
        valueView.setMaxLines(2);
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(0, -2, 1);
        lp.leftMargin = ui.dp(8);
        row.addView(valueView, lp);
        LinearLayout.LayoutParams rowLp = new LinearLayout.LayoutParams(-1, -2);
        if (topGap) rowLp.topMargin = ui.dp(4);
        parent.addView(row, rowLp);
        return row;
    }
    private LinearLayout trafficRow(LinearLayout body,String title,TextView[] cells,boolean total){
        LinearLayout row=ui.row();row.setPadding(ui.dp(4),ui.dp(5),ui.dp(4),ui.dp(5));body.addView(row);if(total)row.setBackground(ui.background(ui.dark?ui.control:0x122E7ADB,5));
        TextView label=ui.text(title,11,total);row.addView(label,ui.size(28,-2));
        for(int i=0;i<3;i++){TextView cell=ui.text("—",11,total);cell.setGravity(Gravity.END);cell.setSingleLine();cell.setFontFeatureSettings("tnum");cell.setAutoSizeTextTypeUniformWithConfiguration(8,11,1,android.util.TypedValue.COMPLEX_UNIT_SP);
            LinearLayout.LayoutParams p=i==2?ui.size(46,16):new LinearLayout.LayoutParams(0,ui.dp(16),1);p.leftMargin=ui.dp(4);row.addView(cell,p);cells[i]=cell;}
        return row;
    }
    private void renderNetwork(){
        if(trafficCells==null)return;
        String[] names={L10n.tr("视频"),L10n.tr("音频"),L10n.tr("数据"),L10n.tr("合计")};
        for(int i=0;i<4;i++){
            RemoteNetworkStatistics.Traffic traffic=network.report==null?null:network.report.traffic[i];
            String in=RemoteNetworkStatistics.bitrate(traffic==null?-1:traffic.inbound),out=RemoteNetworkStatistics.bitrate(traffic==null?-1:traffic.outbound),loss=RemoteNetworkStatistics.loss(traffic==null?Double.NaN:traffic.loss);
            trafficCells[i][0].setText(in);trafficCells[i][1].setText(out);trafficCells[i][2].setText(loss);trafficRows[i].setContentDescription(L10n.format("{0}，接收 {1}，发送 {2}，丢包率 {3}",names[i],in,out,loss));
        }
        boolean direct = network.isDirect() && network.report != null
                && !network.report.localEndpoint.isEmpty() && !network.report.remoteEndpoint.isEmpty();
        if(!direct) endpointsExpanded=false;
        View modeRow=(View)networkDetails[CONNECTION_MODE].getParent();
        modeRow.setClickable(direct);
        modeRow.setFocusable(direct);
        String mode=network.mode();
        if(direct) mode+=endpointsExpanded?"  ▾":"  ▸";
        String targetFps = settings != null && settings.appliedRequestId >= 0 && settings.applied.frameRate > 0
                ? settings.applied.frameRate + " FPS" : "—";
        String[] values={network.fps+" FPS",targetFps,network.resolution(),RemoteNetworkStatistics.latency(network.latency),
                RemoteNetworkStatistics.latency(network.rtt),mode,direct?network.report.localEndpoint:"",
                direct?network.report.remoteEndpoint:"",network.report==null?"—":network.report.srtp?L10n.tr("SRTP 已启用"):L10n.tr("未启用"),
                "Android / "+BuildConfig.VERSION_NAME,network.host,network.captureMethod.isEmpty()?"—":network.captureMethod,
                network.remoteEncoder.isEmpty()?"—":network.remoteEncoder,network.localDecoder.isEmpty()?"—":network.localDecoder};
        for(int i=LOCAL_ENDPOINT;i<=REMOTE_ENDPOINT;i++)
            ((View)networkDetails[i].getParent()).setVisibility(endpointsExpanded?VISIBLE:GONE);
        // Reassigning identical text every statistics tick restarts the marquee.
        for(int i=0;i<values.length;i++)if(!android.text.TextUtils.equals(networkDetails[i].getText(),values[i]))networkDetails[i].setText(values[i]);
        networkDetails[CONNECTION_MODE].setTextColor(direct?ui.blue:ui.ink);
        networkDetails[ENCRYPTION].setTextColor(network.report!=null&&network.report.srtp?ui.green:ui.secondary);
        encryptionLock.setVisibility(network.report!=null&&network.report.srtp?VISIBLE:GONE);encryptionOpen.setVisibility(network.report!=null&&!network.report.srtp?VISIBLE:GONE);

        boolean isDirectIpSession = gameSession != null && gameSession.isDirectSession();
        if (p2pDiagSection != null) {
            RemoteNetworkStatistics.Report rep = network.report;
            boolean showDiag = !isDirectIpSession && rep != null && rep.hasP2pDiagnostics();
            p2pDiagSection.setVisibility(showDiag ? VISIBLE : GONE);
            if (showDiag) {
                String nat = rep.natSummary();
                natRow.setVisibility(nat.isEmpty() ? GONE : VISIBLE);
                if (!nat.isEmpty()) natValue.setText(nat);
                String punch = rep.punchSummary();
                boolean showPunch = !punch.isEmpty() || rep.punchFirewallBlocked;
                punchRow.setVisibility(showPunch ? VISIBLE : GONE);
                if (showPunch) {
                    punchValue.setText(punch);
                    firewallBadge.setVisibility(rep.punchFirewallBlocked ? VISIBLE : GONE);
                }
                String portMap = rep.portMappingSummary();
                portMapRow.setVisibility(portMap.isEmpty() ? GONE : VISIBLE);
                if (!portMap.isEmpty()) portMapValue.setText(portMap);
                String degrade = rep.degradeSummary();
                degradeRow.setVisibility(degrade.isEmpty() ? GONE : VISIBLE);
                if (!degrade.isEmpty()) degradeValue.setText(degrade);
                boolean firstVisible = true;
                for (LinearLayout diagItem : new LinearLayout[] { natRow, punchRow, portMapRow, degradeRow }) {
                    if (diagItem.getVisibility() != VISIBLE) continue;
                    LinearLayout.LayoutParams lp = (LinearLayout.LayoutParams) diagItem.getLayoutParams();
                    int margin = firstVisible ? 0 : ui.dp(4);
                    if (lp.topMargin != margin) {
                        lp.topMargin = margin;
                        diagItem.setLayoutParams(lp);
                    }
                    firstVisible = false;
                }
            }
        }
        if (routeSection != null && routeButtons != null) {
            routeSection.setVisibility(gameSession != null && !isDirectIpSession ? VISIBLE : GONE);
            int pref = network.report != null ? network.report.routePreference : NativeSession.ROUTE_AUTO;
            int activeIdx = pref == NativeSession.ROUTE_FORCE_RELAY_UDP ? 1
                    : pref == NativeSession.ROUTE_FORCE_RELAY_TCP_TLS ? 2 : 0;
            for (int i = 0; i < 3; i++) {
                boolean selected = i == activeIdx;
                routeButtons[i].setSelected(selected);
                routeButtons[i].setBackground(ui.background(
                        selected ? ui.accentSurface : (ui.dark ? ui.control : 0xFFF0F0F2), 7));
                routeButtons[i].setTextColor(selected ? ui.blue : ui.ink);
            }
        }
    }
    private View pointerLockIcon(MobileUi.Icon body, boolean pinned) {
        FrameLayout icon = new FrameLayout(getContext());
        icon.addView(body);
        pointerShackle = ui.icon("cursor_shackle", ui.ink);
        pointerShackle.setPivotX(ui.dp(19) * 18.5f / 24);
        pointerShackle.setRotationY(pinned ? 0 : 180);
        icon.addView(pointerShackle);
        return icon;
    }

    private int controlColumns(){return getMeasuredHeight()<ui.dp(400)&&getMeasuredWidth()>=ui.dp(400)?4:3;}
    private int panelWidth(int width){return Math.max(1,Math.min(width-ui.dp(16),controlColumns()==4?ui.dp(380):Math.max(ui.dp(280),Math.min(ui.dp(340),width-ui.dp(160)))));}
    private int panelHeight(int height){
        if (remoteList != null) return Math.min(ui.dp(566), Math.max(1, height - ui.dp(16)));
        if (fileList != null) {
            int rows = Math.max(2, Math.min(6, fileList.getCount()));
            return Math.min(ui.dp((gameSession.isViewOnly() ? 104 : 162) + 70 * rows), Math.max(1, height - ui.dp(16)));
        }
        // First measure every row at its natural height, then cap only to the
        // safe viewport. The weighted ScrollView takes any remaining space.
        LinearLayout.LayoutParams scrollParams=(LinearLayout.LayoutParams)menuScroll.getLayoutParams();
        scrollParams.height=LayoutParams.WRAP_CONTENT;scrollParams.weight=0;
        menu.measure(MeasureSpec.makeMeasureSpec(panelWidth(getMeasuredWidth()),MeasureSpec.EXACTLY),
                     MeasureSpec.makeMeasureSpec(0,MeasureSpec.UNSPECIFIED));
        int contentHeight=menu.getMeasuredHeight();
        scrollParams.height=0;scrollParams.weight=1;
        menu.forceLayout();menuScroll.forceLayout();
        return Math.min(contentHeight,Math.max(1,height-ui.dp(16)));
    }
    private void positionMenu(){if(menu==null)return;float x=orbDockedLeft?orb.getRight()+ui.dp(12):orb.getLeft()-ui.dp(12)-menu.getWidth();menu.setX(bound(x,ui.dp(8),getWidth()-menu.getWidth()-ui.dp(8)));menu.setY(bound(orb.getY(),ui.dp(8),getHeight()-menu.getHeight()-ui.dp(8)));}
    private void layoutOrb() {
        int width = orb.getMeasuredWidth(), height = orb.getMeasuredHeight();
        int maxX = Math.max(0, getWidth() - width);
        int left = orbDragging ? Math.round(bound(orbDragX, 0, maxX)) : (orbDockedLeft ? 0 : maxX);
        int top = Math.round(bound(orbY, ui.dp(8), getHeight() - height - ui.dp(8)));
        orb.layout(left, top, left + width, top + height);
    }
    private void setOrbIdle(boolean idle) {
        if (orbIdle == idle) return;
        orbIdle = idle;
        float halfWidth = orb.getWidth() / 2f;
        orbFace.animate().translationX(idle ? (orbDockedLeft ? -halfWidth : halfWidth) : 0)
                .alpha(idle ? 0.5f : 1f).setDuration(160)
                .setInterpolator(new android.view.animation.DecelerateInterpolator()).start();
    }
    private void updateOrbIdleTimer() {
        removeCallbacks(hideIdleOrb);
        if (isAttachedToWindow() && hasWindowFocus() && !pictureInPicture &&
                menu == null && !orbPressed && !orbHovered) {
            if (!orbIdle) postDelayed(hideIdleOrb, 3000);
        } else {
            setOrbIdle(false);
        }
    }
    private void finishOrbTouch() {
        if (orbDragging) {
            orbDockedLeft = orb.getLeft() + orb.getWidth() / 2f < getWidth() / 2f;
            orbDragging = false;
            layoutOrb();
            positionPrivacyNotice();
        }
        orbPressed = false;
        updateOrbIdleTimer();
    }
    boolean closeKeyboard(){return keyboard.close();}
    void resetKeyboardContext(){keyboard.resetContext();}
    void keyboardInsets(int height,boolean visible,int navigation){keyboard.updateInsets(height,visible,navigation);}
    private void toggleKeyboard(){keyboard.bringToFront();keyboard.toggle();}
    @android.annotation.SuppressLint("ClickableViewAccessibility") // Tap dispatches performClick; dragging is an additional action.
    private void drag(View handle,View target,Runnable tap){
        if (tap != null) handle.setOnClickListener(v -> tap.run());
        final int orbDragThreshold = Math.max(ui.dp(10), ViewConfiguration.get(getContext()).getScaledTouchSlop());
        handle.setOnTouchListener(new View.OnTouchListener() {
            float startX, startY, originX, originY;
            boolean moved;
            int pointer = -1;

            private void updateDrag(MotionEvent event, int index) {
                // Indexed raw coordinates require API 29. Both handles use translation only.
                float rawX = event.getRawX() + (event.getX(index) - event.getX());
                float rawY = event.getRawY() + (event.getY(index) - event.getY());
                float dx = rawX - startX, dy = rawY - startY;
                double distance = Math.hypot(dx, dy);
                if (target == orb) {
                    if (!orbPressed || (!moved && distance < orbDragThreshold)) return;
                    orbDragging = true;
                    orbDragX = originX + dx;
                    orbY = bound(originY + dy, ui.dp(8), getHeight() - orb.getHeight() - ui.dp(8));
                    if (menu != null) closeMenu();
                    layoutOrb();
                } else {
                    if (!moved && distance <= ui.dp(4)) return;
                    gameVideo.dragMouseGrip(dx, dy);
                    startX = rawX; startY = rawY;
                }
                moved = true;
                positionPrivacyNotice();
            }

            @Override public boolean onTouch(View v, MotionEvent event) {
                switch (event.getActionMasked()) {
                    case MotionEvent.ACTION_DOWN:
                        if (target == orb) {
                            cancelMouseInput();
                            orbPressed = true;
                            updateOrbIdleTimer();
                            originX = orb.getLeft(); originY = orb.getTop();
                        }
                        pointer = event.getPointerId(0);
                        startX = event.getRawX(); startY = event.getRawY();
                        moved = false;
                        break;
                    case MotionEvent.ACTION_MOVE:
                        int index = event.findPointerIndex(pointer);
                        if (index >= 0) updateDrag(event, index);
                        break;
                    case MotionEvent.ACTION_POINTER_UP:
                    case MotionEvent.ACTION_UP:
                        if (event.getPointerId(event.getActionIndex()) == pointer) {
                            updateDrag(event, event.getActionIndex());
                            if (!moved && tap != null && (target != orb || orbPressed)) v.performClick();
                            if (target == orb) finishOrbTouch();
                            pointer = -1;
                        }
                        break;
                    case MotionEvent.ACTION_CANCEL:
                        if (target == orb) finishOrbTouch();
                        pointer = -1;
                        break;
                }
                return true;
            }
        });
    }
    void constrainPanels(){
        cancelMouseInput();
        if(menu!=null&&menuPage.equals("controls")&&menuColumns!=controlColumns())openMenu("controls");
        layoutOrb();
        if(menu!=null||keyboard.isOpen())requestLayout();
        positionMouse();
    }
    @Override protected void onMeasure(int widthSpec,int heightSpec){
        super.onMeasure(widthSpec,heightSpec);
        boolean resized=false;
        if(menu!=null){
            // Use this traversal's viewport, including rotation/inset changes, before drawing.
            ViewGroup.LayoutParams p=menu.getLayoutParams();int width=panelWidth(getMeasuredWidth()),height=panelHeight(getMeasuredHeight());
            // panelHeight performed an unconstrained measurement; always
            // measure again with the final cap, even when it did not change.
            p.width=width;p.height=height;resized=true;
        }
        if(keyboard.isOpen()){
            LayoutParams p=(LayoutParams)keyboard.getLayoutParams();
            int height=keyboard.preferredHeight(),inset=keyboard.bottomInset();
            if(p.height!=height||p.bottomMargin!=inset){p.height=height;p.bottomMargin=inset;resized=true;}
        }
        if(resized)super.onMeasure(widthSpec,heightSpec);
    }
    @Override protected void onLayout(boolean changed,int left,int top,int right,int bottom){
        super.onLayout(changed,left,top,right,bottom);
        keyboardInsetChanged.accept(keyboard.isOpen() ? getHeight() - keyboard.getTop() : 0);
        layoutOrb();
        // New/rebuilt menus have real dimensions now; position them in the same frame.
        positionMenu();
        positionMouse();
        positionPrivacyNotice();
        positionTopBanners();
    }
    @Override public void onWindowFocusChanged(boolean focused) {
        super.onWindowFocusChanged(focused);
        if (!focused) { orbHovered = false; finishOrbTouch(); }
        else updateOrbIdleTimer();
    }
    @Override protected void onAttachedToWindow(){super.onAttachedToWindow();if(android.os.Build.VERSION.SDK_INT<30)getViewTreeObserver().addOnGlobalLayoutListener(legacyKeyboardLayout);updateOrbIdleTimer();}
    @Override protected void onDetachedFromWindow(){removeCallbacks(hideIdleOrb);getViewTreeObserver().removeOnGlobalLayoutListener(legacyKeyboardLayout);dismissDialogs();cancelMouseInput();super.onDetachedFromWindow();}
    @Override protected void onSizeChanged(int width,int height,int oldWidth,int oldHeight){super.onSizeChanged(width,height,oldWidth,oldHeight);post(this::constrainPanels);}
    private static float bound(float value,float min,float max){return Math.max(min,Math.min(value,Math.max(min,max)));}
}
