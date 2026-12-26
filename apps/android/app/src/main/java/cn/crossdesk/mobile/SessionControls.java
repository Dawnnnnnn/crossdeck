package cn.crossdesk.mobile;

import android.app.AlertDialog;
import android.content.Context;
import android.content.SharedPreferences;
import android.graphics.Color;
import android.graphics.drawable.GradientDrawable;
import android.os.SystemClock;
import android.view.*;
import android.widget.*;
import java.io.File;
import java.util.ArrayList;
import java.util.Collections;
import java.util.List;
import java.util.Locale;
import java.util.function.IntConsumer;
import cn.crossdesk.mobile.VirtualMousePreference.Mode;
import static cn.crossdesk.mobile.MobileUi.DANGER_FILL;

/**
 * Safe-area overlay: draggable orb (with optional full-screen hide + edge-swipe wake),
 * 100% touch-passthrough mini network HUD, bottom/side 4-Tab in-place-refresh control center,
 * docked/floating sticky shortcut keyboard, reconnect overlay, stutter attribution & gesture guide.
 */
@android.annotation.SuppressLint("ViewConstructor")
final class SessionControls extends FrameLayout {
    static final String SWAP_MAC_CTRL_CMD_KEY = "swapMacCtrlCmd";
    static final String HIDE_ORB_FULLSCREEN_KEY = "hideOrbFullscreen";
    static final String MINI_HUD_KEY = "miniNetworkHud";
    static final String GESTURE_GUIDE_SHOWN_KEY = "gestureGuideShown";

    interface Actions {
        default void keyboardMapping() {}
        void disconnect();
        void display();
        void clipboard();
        void key(int code);
        void chord(int code, int[] modifiers);
        void shortcut(int code);
        void text(String value);
        void mute();
        void mouse();
        /** Toggles the virtual mouse bar and saves the choice for later sessions. */
        void virtualMouse();
        boolean autoRotate();
        void setAutoRotate(boolean enabled);
        default boolean layoutTextEnabled() { return false; }
        default boolean textEdit(int deletions, String value) { return false; }
        void videoSettings(int field, int value);
        void retryVideoSettings();
        default void displayResolution(RemoteDisplayResolutions.Mode mode) {}
        void sendFile();
        void saveFile(File file);
        void secureAttention();
        default void releasePhysicalKeys() {}
        default boolean preImeKey(KeyEvent event) { return false; }
        default void toggleMicrophone() {}
        default void toggleHostAudio() {}
        default void togglePrivacy() {}
        default void portForward() {}
        default void lockWorkstation() {}
        default void switchNetworkRoute(int preference) {}
        default void restartP2pPunch() {}
        default void toggleGamepadPassthrough(boolean enabled) {}
        default void toggleGamepadRumble(boolean enabled) {}
        default boolean isGamepadPassthroughEnabled() { return true; }
        default boolean isGamepadRumbleEnabled() { return true; }
        default int connectedGamepadCount() { return 0; }
        default List<String> connectedGamepadNames() { return Collections.emptyList(); }
        default void displayDpi(int dpiPercent) {}
        default void triggerRemoteUpdate() {}
        default void cancelRemoteUpdateReconnect() {}
        default void dismissRemoteUpdateBanner() {}
        default void toggleAutoMatchResolution(boolean enabled) {}

        // Wave 2 interactive control center extensions.
        default void selectDisplay(int displayIndex) { display(); }
        default List<String> displayNames() { return Collections.emptyList(); }
        default int selectedDisplayIndex() { return 0; }
        default void applyVideoPreset(RemoteVideoSettings.Preset preset) {}
        default RemoteOrientation.Mode orientationMode() {
            return autoRotate() ? RemoteOrientation.Mode.AUTO : RemoteOrientation.Mode.LANDSCAPE;
        }
        default void setOrientationMode(RemoteOrientation.Mode mode) {
            setAutoRotate(mode == RemoteOrientation.Mode.AUTO);
        }
        default boolean cutoutFullScreen() { return true; }
        default void setCutoutFullScreen(boolean enabled) {}
        default float pointerSensitivity() { return RemoteVideoView.DEFAULT_POINTER_SENSITIVITY; }
        default void setPointerSensitivity(float value) {}
        default boolean touchLoupeEnabled() { return false; }
        default void setTouchLoupeEnabled(boolean enabled) {}
        default boolean pointerFingerOffsetEnabled() { return false; }
        default void setPointerFingerOffsetEnabled(boolean enabled) {}
        default boolean clipboardAutoSync() { return false; }
        default void setClipboardAutoSync(boolean enabled) {}
        default int audioVolumePercent() { return 100; }
        default void setAudioVolumePercent(int percent) {}
        default void restartRemoteHost() {}
        default void reconnectNow(boolean forceRelay) {}
        default void exitAfterDisconnect() { disconnect(); }
        default void applyStutterRelief(boolean switchRelay) {}
    }

    private final MobileUi ui;
    private final Actions actions;
    private final FrameLayout orb, orbFace;
    private final View leftEdgeWake, rightEdgeWake;
    private final LinearLayout miniHud;
    private final View miniHudDot;
    private final TextView miniHudText;
    private final LinearLayout waiting;
    private final FrameLayout reconnectOverlay;
    private final ProgressBar reconnectSpinner;
    private final TextView reconnectTitle, reconnectDetail;
    private final TextView reconnectRetryBtn, reconnectRelayBtn, reconnectExitBtn;
    private final LinearLayout stutterBanner;
    private final TextView stutterText, stutterPrimaryBtn, stutterSecondaryBtn;
    private final LinearLayout autoMatchPromptBanner;
    private final LinearLayout gestureGuideBubble;
    private final Runnable hideGestureGuide = this::dismissGestureGuide;
    private View shield;
    private LinearLayout menu;
    private final RemoteKeyboard keyboard;
    private final IntConsumer keyboardInsetChanged;
    private VirtualMouseBar mouseBar;
    private boolean regularMouseVisible, gameMouseVisible, externalMouseActive, externalKeyboardActive, pictureInPicture;
    private boolean hideOrbFullscreen, miniHudEnabled;
    private ScrollView menuScroll;
    private int activeTab = 0; // 0=操控, 1=画面, 2=工具, 3=安全与音频
    private boolean advancedInputExpanded, customVideoExpanded, networkProExpanded = true;
    private boolean updatingUi;

    private final ViewTreeObserver.OnGlobalLayoutListener legacyKeyboardLayout = this::legacyKeyboardLayout;
    private void legacyKeyboardLayout() {
        if (android.os.Build.VERSION.SDK_INT >= 30) return;
        android.graphics.Rect visible = new android.graphics.Rect();
        getWindowVisibleDisplayFrame(visible);
        int height = Math.max(0, getRootView().getHeight() - visible.bottom);
        keyboardInsets(height, height > ui.dp(80), 0);
    }

    // Top status header inside control center.
    private View headerStatusDot;
    private TextView headerModeBadge, headerStatusText;
    private TextView[] tabButtons;
    private LinearLayout[] tabPanels;

    // Tab 0 (操控) persistent refs for in-place diff refresh.
    private LinearLayout workstationBanner;
    private TextView workstationBannerText;
    private LinearLayout touchModeCard, pointerModeCard;
    private MobileUi.Icon touchModeIcon, pointerModeIcon;
    private TextView touchModeTitle, pointerModeTitle;
    private LinearLayout tileKeyboard, tileShortcutBar, tileVirtualMouse, tileGameMode;
    private TextView tileVirtualMouseCaption, tileGameModeCaption, editGameBtn;
    private SeekBar sensitivitySeek;
    private TextView sensitivityValue;
    private LinearLayout advancedInputBody;
    private TextView advancedInputChevron, loupeHintView, offsetHintView;
    private Switch swTouchLoupe, swPointerOffset, swNativeTouch, swPinPointer, swFollowPointer, swInvertWheel, swFixedPicture;
    private View btnKeyMapping;
    private LinearLayout controlGamepadHost, advGamepadHost;

    // Tab 1 (画面) persistent refs.
    private TextView[] presetButtons;
    private TextView presetSubtitle;
    private LinearLayout displayPillsSection, displayPillsRow;
    private List<String> cachedDisplayNames = Collections.emptyList();
    private int cachedDisplayIndex = -1;
    private SegmentedControl orientationControl;
    private Switch cutoutSwitch;
    private LinearLayout customVideoBody;
    private TextView customVideoChevron;
    private TextView videoFeedback, resolutionButton, resolutionFeedback;
    private RemoteDisplayResolutions resolutions = new RemoteDisplayResolutions();
    private int resolutionDisplay;
    private AlertDialog resolutionDialog, dpiDialog;
    private RemoteDisplayDpi displayDpi = new RemoteDisplayDpi();
    private LinearLayout dpiSection;
    private TextView dpiButton, dpiFeedback;
    private RemoteAutoMatchResolution autoMatch = new RemoteAutoMatchResolution();
    private Switch autoMatchSwitch;
    private TextView autoMatchFeedback;
    private final List<SettingRow> settingRows = new ArrayList<>();
    private TextView[] qualityButtons;
    private TextView qualityHostNotice;

    // Tab 2 (工具) persistent refs.
    private TextView sendLabel, receiveLabel, transferButton;
    private View fileRemoteBtn, fileSendBtn;
    private Switch swClipboardSync, swHideOrb, swMiniHud;
    private View btnOpenClipboard;
    private LinearLayout tileViewOnly, tilePortForward;
    private TextView tilePortForwardCaption;
    private LinearLayout powerSection;
    private View btnPowerLock, btnPowerRestart;

    // Tab 3 (安全与音频) persistent refs.
    private LinearLayout privacyButton;
    private MobileUi.Icon privacyIcon;
    private TextView privacyFeedback, privacyCaption, encryptionBadge;
    private Switch swReceiveAudio, swHostAudioMute, swMicrophone;
    private SeekBar volumeSeek;
    private TextView volumeValueText;
    private RemoteHostUpdater hostUpdater = new RemoteHostUpdater();
    private String remoteUpdateFallbackVersion = "";
    private boolean remoteUpdateVersionOutdated;
    private LinearLayout remoteUpdateSection;
    private TextView remoteUpdateBadge, remoteUpdateButton, remoteUpdateStatus;
    private ProgressBar remoteUpdateProgress;
    private LinearLayout audioGamepadHost;
    private TextView gamepadCountView, gamepadNamesView, gamepadStatusView;
    private Switch gamepadPassthroughSwitch, gamepadRumbleSwitch;

    // Banners & notices.
    private RemotePrivacyScreen privacy = new RemotePrivacyScreen();
    private final LinearLayout privacyNotice;
    private final TextView privacyNoticeText;
    private final LinearLayout lockBanner;
    private final TextView lockBannerText, lockSasButton, lockKeyboardButton;
    private final LinearLayout updateBanner;
    private final TextView updateBannerText, updateBannerCancel;
    private final ImageButton updateBannerDismiss;
    private final ProgressBar updateBannerProgress;
    private boolean remoteLocked, unlockDialogShowing, lockBannerDismissed;
    private boolean autoMatchPromptDismissed;
    private TextView viewOnlyNotice;
    private int videoBottom;

    // Sub-pages.
    private SessionFileList fileList;
    private RemoteFileList remoteList;
    private String menuPage = "controls";
    private String browserReturnPage = "files";
    private RemoteNetworkStatistics.Snapshot network = new RemoteNetworkStatistics().snapshot(0);
    private final RemoteNetworkStatistics.StutterDetector stutterDetector = new RemoteNetworkStatistics.StutterDetector();
    private RemoteNetworkStatistics.StutterCause activeStutter = RemoteNetworkStatistics.StutterCause.NONE;
    private RemoteVideoSettings settings = new RemoteVideoSettings(1);
    private TextView[][] trafficCells;
    private LinearLayout[] trafficRows;
    private static final int CONNECTION_MODE = 5, LOCAL_ENDPOINT = 6, REMOTE_ENDPOINT = 7, ENCRYPTION = 8;
    private TextView[] networkDetails;
    private LinearLayout netModeCard;
    private TextView netModeBadge, netModeDetail;
    private TextView netSummaryMode, netSummaryRtt, netSummaryFps, netSummaryRes;
    private LinearLayout netProBody;
    private TextView netProChevron;
    private LinearLayout p2pDiagSection, natRow, punchRow, portMapRow, degradeRow, routeSection;
    private TextView natValue, punchValue, firewallBadge, portMapValue, degradeValue;
    private TextView[] routeButtons;
    private boolean endpointsExpanded;
    private View encryptionLock, encryptionOpen;

    private boolean muted, relative = true;
    private int audioVolumePercent = 100;
    private boolean cutoutFullScreen = true;
    private RemoteOrientation.Mode orientationMode = RemoteOrientation.Mode.AUTO;
    private boolean orbDockedLeft, orbDragging, orbPressed, orbHovered, orbIdle;
    private float orbDragX, orbY;
    private final Runnable hideIdleOrb = () -> setOrbIdle(true);

    private String hostPlatform = "";
    private boolean macHost, knownHost;
    private NativeSession gameSession;
    private RemoteVideoView gameVideo;
    private GamePadView gamePad;
    private boolean gameActive;
    private SharedPreferences inputDefaults;

    private static final OnGenericMotionListener CONSUME_MOUSE_BUTTONS = (v, event) -> {
        int action = event.getActionMasked();
        return (action == MotionEvent.ACTION_BUTTON_PRESS || action == MotionEvent.ACTION_BUTTON_RELEASE)
                && RemoteVideoView.isMouse(event);
    };

    SessionControls(Context context, MobileUi ui, IntConsumer keyboardInsetChanged, Actions actions) {
        super(context);
        this.ui = ui;
        this.actions = actions;
        this.keyboardInsetChanged = keyboardInsetChanged;

        keyboard = new RemoteKeyboard(context, ui, actions, () -> { requestLayout(); positionMouse(); });
        addView(keyboard, new LayoutParams(-1, ui.dp(44), Gravity.BOTTOM));

        // 100% touch-passthrough mini network status capsule (top-left, default hidden).
        miniHud = ui.row();
        miniHud.setClickable(false);
        miniHud.setFocusable(false);
        miniHud.setImportantForAccessibility(IMPORTANT_FOR_ACCESSIBILITY_NO_HIDE_DESCENDANTS);
        GradientDrawable hudBg = ui.background(0xA616181D, 14);
        hudBg.setStroke(ui.dp(0.5f), 0x44FFFFFF);
        miniHud.setBackground(hudBg);
        miniHud.setPadding(ui.dp(9), ui.dp(4), ui.dp(9), ui.dp(4));
        miniHudDot = new View(context);
        miniHudDot.setBackground(ui.background(0xFF34C759, 4));
        LinearLayout.LayoutParams dotLp = ui.size(7, 7);
        dotLp.rightMargin = ui.dp(6);
        miniHud.addView(miniHudDot, dotLp);
        miniHudText = ui.text("— ms · — fps", 11, true);
        miniHudText.setTextColor(Color.WHITE);
        miniHudText.setFontFeatureSettings("tnum");
        miniHud.addView(miniHudText);
        LayoutParams hudLp = new LayoutParams(-2, -2, Gravity.TOP | Gravity.START);
        hudLp.setMargins(ui.dp(10), ui.dp(10), ui.dp(10), 0);
        miniHud.setVisibility(GONE);
        addView(miniHud, hudLp);

        // Waiting indicator.
        waiting = ui.column();
        waiting.setMinimumWidth(ui.dp(200));
        waiting.setGravity(Gravity.CENTER);
        waiting.setPadding(ui.dp(20), ui.dp(20), ui.dp(20), ui.dp(20));
        waiting.setBackground(sessionStatusBackground());
        ProgressBar progress = new ProgressBar(context);
        progress.setIndeterminateTintList(android.content.res.ColorStateList.valueOf(Color.WHITE));
        waiting.addView(progress, ui.size(28, 28));
        ui.gap(waiting, 12);
        TextView message = ui.text(L10n.tr("等待远端画面…"), 14, false);
        message.setTextColor(Color.WHITE);
        message.setGravity(Gravity.CENTER);
        waiting.addView(message);
        addView(waiting, new LayoutParams(-2, -2, Gravity.CENTER));

        // Privacy warning banner.
        privacyNotice = ui.row();
        GradientDrawable noticeBackground = ui.background(0xF224262B, 14);
        noticeBackground.setStroke(ui.dp(1), 0xFF46494F);
        privacyNotice.setBackground(noticeBackground);
        privacyNotice.setPadding(ui.dp(14), 0, 0, 0);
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

        // Remote host update progress banner.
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

        // Lock screen quick banner.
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

        // Stutter attribution top banner (triggered after 5s sustained high RTT/loss or decode lag).
        stutterBanner = ui.row();
        GradientDrawable stutterBg = ui.background(0xF22B231D, 14);
        stutterBg.setStroke(ui.dp(1), 0xFF6B5138);
        stutterBanner.setBackground(stutterBg);
        stutterBanner.setPadding(ui.dp(12), ui.dp(6), ui.dp(4), ui.dp(6));
        stutterBanner.setClickable(true);
        stutterBanner.setOnGenericMotionListener(CONSUME_MOUSE_BUTTONS);
        stutterText = ui.text("", 12, false);
        stutterText.setTextColor(Color.WHITE);
        stutterText.setMaxWidth(ui.dp(200));
        stutterBanner.addView(stutterText, new LinearLayout.LayoutParams(-2, -2));
        stutterPrimaryBtn = pillButton("", 0xFF2E7ADB, Color.WHITE, () -> {
            stutterDetector.dismiss(SystemClock.elapsedRealtime(), false);
            stutterBanner.setVisibility(GONE);
            boolean switchRelay = activeStutter == RemoteNetworkStatistics.StutterCause.NETWORK;
            activeStutter = RemoteNetworkStatistics.StutterCause.NONE;
            actions.applyStutterRelief(switchRelay);
        });
        LinearLayout.LayoutParams spLp = ui.size(-2, 30);
        spLp.leftMargin = ui.dp(8);
        stutterBanner.addView(stutterPrimaryBtn, spLp);
        stutterSecondaryBtn = pillButton("", 0xFF3E424B, Color.WHITE, () -> {
            stutterDetector.dismiss(SystemClock.elapsedRealtime(), false);
            stutterBanner.setVisibility(GONE);
            activeStutter = RemoteNetworkStatistics.StutterCause.NONE;
            actions.applyStutterRelief(false);
        });
        LinearLayout.LayoutParams ssLp = ui.size(-2, 30);
        ssLp.leftMargin = ui.dp(6);
        stutterBanner.addView(stutterSecondaryBtn, ssLp);
        ImageButton dismissStutter = new ImageButton(context, null, android.R.attr.borderlessButtonStyle);
        dismissStutter.setImageResource(android.R.drawable.ic_menu_close_clear_cancel);
        dismissStutter.setColorFilter(0xFFD4D6DA);
        dismissStutter.setPadding(ui.dp(8), ui.dp(8), ui.dp(8), ui.dp(8));
        dismissStutter.setContentDescription(L10n.tr("关闭"));
        dismissStutter.setOnClickListener(v -> {
            stutterDetector.dismiss(SystemClock.elapsedRealtime(), true);
            activeStutter = RemoteNetworkStatistics.StutterCause.NONE;
            stutterBanner.setVisibility(GONE);
            positionTopBanners();
        });
        stutterBanner.addView(dismissStutter, ui.size(34, 34));
        LayoutParams stutterLp = new LayoutParams(-2, -2, Gravity.TOP | Gravity.CENTER_HORIZONTAL);
        stutterLp.setMargins(ui.dp(10), ui.dp(10), ui.dp(10), 0);
        stutterBanner.setVisibility(GONE);
        addView(stutterBanner, stutterLp);

        // Non-blocking first-time notched/aspect-mismatch auto-match prompt banner.
        autoMatchPromptBanner = ui.row();
        GradientDrawable amBg = ui.background(0xF21E2634, 14);
        amBg.setStroke(ui.dp(1), 0xFF3B5A8C);
        autoMatchPromptBanner.setBackground(amBg);
        autoMatchPromptBanner.setPadding(ui.dp(12), ui.dp(6), ui.dp(4), ui.dp(6));
        autoMatchPromptBanner.setClickable(true);
        autoMatchPromptBanner.setOnGenericMotionListener(CONSUME_MOUSE_BUTTONS);
        TextView amText = ui.text(L10n.tr("画面比例与手机不同，可一键匹配全屏"), 12, false);
        amText.setTextColor(Color.WHITE);
        amText.setMaxWidth(ui.dp(220));
        autoMatchPromptBanner.addView(amText);
        TextView amApply = pillButton(L10n.tr("立即匹配"), ui.primaryFill, Color.WHITE, () -> {
            autoMatchPromptDismissed = true;
            autoMatchPromptBanner.setVisibility(GONE);
            positionTopBanners();
            actions.toggleAutoMatchResolution(true);
        });
        LinearLayout.LayoutParams amBtnLp = ui.size(-2, 30);
        amBtnLp.leftMargin = ui.dp(8);
        autoMatchPromptBanner.addView(amApply, amBtnLp);
        ImageButton amClose = new ImageButton(context, null, android.R.attr.borderlessButtonStyle);
        amClose.setImageResource(android.R.drawable.ic_menu_close_clear_cancel);
        amClose.setColorFilter(0xFFD4D6DA);
        amClose.setPadding(ui.dp(8), ui.dp(8), ui.dp(8), ui.dp(8));
        amClose.setContentDescription(L10n.tr("关闭"));
        amClose.setOnClickListener(v -> {
            autoMatchPromptDismissed = true;
            autoMatchPromptBanner.setVisibility(GONE);
            positionTopBanners();
        });
        autoMatchPromptBanner.addView(amClose, ui.size(34, 34));
        LayoutParams amLp = new LayoutParams(-2, -2, Gravity.TOP | Gravity.CENTER_HORIZONTAL);
        amLp.setMargins(ui.dp(10), ui.dp(10), ui.dp(10), 0);
        autoMatchPromptBanner.setVisibility(GONE);
        addView(autoMatchPromptBanner, amLp);

        // First-session 3-second skippable gesture guide bubble.
        gestureGuideBubble = ui.row();
        GradientDrawable guideBg = ui.background(0xEA1D2026, 16);
        guideBg.setStroke(ui.dp(1), 0xFF454B57);
        gestureGuideBubble.setBackground(guideBg);
        gestureGuideBubble.setPadding(ui.dp(14), ui.dp(10), ui.dp(10), ui.dp(10));
        gestureGuideBubble.setClickable(true);
        gestureGuideBubble.setOnClickListener(v -> dismissGestureGuide());
        TextView guideText = ui.text(
                L10n.tr("单指点击 / 长按拖拽 · 双指右键 / 滚动 / 捏合平移 · 三指轻点呼出快捷栏"),
                12, false);
        guideText.setTextColor(Color.WHITE);
        guideText.setMaxWidth(ui.dp(270));
        gestureGuideBubble.addView(guideText, new LinearLayout.LayoutParams(0, -2, 1));
        TextView guideSkip = pillButton(L10n.tr("跳过"), 0xFF3A4E73, Color.WHITE, this::dismissGestureGuide);
        LinearLayout.LayoutParams skipLp = ui.size(-2, 28);
        skipLp.leftMargin = ui.dp(8);
        gestureGuideBubble.addView(guideSkip, skipLp);
        LayoutParams guideLp = new LayoutParams(-2, -2, Gravity.BOTTOM | Gravity.CENTER_HORIZONTAL);
        guideLp.setMargins(ui.dp(14), 0, ui.dp(14), ui.dp(26));
        gestureGuideBubble.setVisibility(GONE);
        addView(gestureGuideBubble, guideLp);

        // Edge-swipe wake strips (active only when full-screen orb hide is enabled).
        leftEdgeWake = createEdgeWakeStrip(true);
        rightEdgeWake = createEdgeWakeStrip(false);
        addView(leftEdgeWake, new LayoutParams(ui.dp(18), -1, Gravity.START));
        addView(rightEdgeWake, new LayoutParams(ui.dp(18), -1, Gravity.END));
        leftEdgeWake.setVisibility(GONE);
        rightEdgeWake.setVisibility(GONE);

        // Floating orb.
        orb = new FrameLayout(context);
        orb.setContentDescription(L10n.tr("展开远程控制菜单"));
        orb.setFocusable(true);
        orb.setClipChildren(false);
        orb.setElevation(ui.dp(7));
        addView(orb, new LayoutParams(ui.dp(54), ui.dp(54)));
        orbFace = new FrameLayout(context);
        orbFace.setImportantForAccessibility(IMPORTANT_FOR_ACCESSIBILITY_NO_HIDE_DESCENDANTS);
        orbFace.setBackground(ui.background(ui.dark ? ui.surface : 0xFFF5F5F7, 27));
        orbFace.setElevation(ui.dp(7));
        orb.addView(orbFace, new LayoutParams(-1, -1));
        ImageView brand = new ImageView(context);
        brand.setImageResource(R.drawable.mobile_brand);
        brand.setScaleType(ImageView.ScaleType.CENTER_CROP);
        brand.setBackground(ui.background(Color.WHITE, 23));
        brand.setClipToOutline(true);
        brand.setImportantForAccessibility(IMPORTANT_FOR_ACCESSIBILITY_NO);
        orbFace.addView(brand, new LayoutParams(ui.dp(46), ui.dp(46), Gravity.CENTER));
        drag(orb, orb, () -> { if (menu == null) openMenu("controls"); else closeMenu(); });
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

        // In-session auto-reconnect overlay (darkened translucent scrim over frozen last frame).
        reconnectOverlay = new FrameLayout(context);
        reconnectOverlay.setBackgroundColor(0xB8101318);
        reconnectOverlay.setClickable(true);
        reconnectOverlay.setOnGenericMotionListener(CONSUME_MOUSE_BUTTONS);
        LinearLayout recCard = ui.column();
        recCard.setGravity(Gravity.CENTER_HORIZONTAL);
        recCard.setPadding(ui.dp(22), ui.dp(20), ui.dp(22), ui.dp(18));
        GradientDrawable recBg = ui.background(0xF5202329, 20);
        recBg.setStroke(ui.dp(1), 0xFF3E434D);
        recCard.setBackground(recBg);
        reconnectSpinner = new ProgressBar(context);
        reconnectSpinner.setIndeterminateTintList(android.content.res.ColorStateList.valueOf(0xFF82ADFF));
        recCard.addView(reconnectSpinner, ui.size(32, 32));
        ui.gap(recCard, 12);
        reconnectTitle = ui.text("", 16, true);
        reconnectTitle.setTextColor(Color.WHITE);
        reconnectTitle.setGravity(Gravity.CENTER);
        recCard.addView(reconnectTitle);
        ui.gap(recCard, 6);
        reconnectDetail = ui.text("", 12, false);
        reconnectDetail.setTextColor(0xFFB2B5BD);
        reconnectDetail.setGravity(Gravity.CENTER);
        recCard.addView(reconnectDetail);
        ui.gap(recCard, 16);
        LinearLayout recButtons = ui.row();
        reconnectRetryBtn = pillButton(L10n.tr("立即重试"), ui.primaryFill, Color.WHITE, () -> actions.reconnectNow(false));
        recButtons.addView(reconnectRetryBtn, new LinearLayout.LayoutParams(0, ui.dp(40), 1));
        reconnectRelayBtn = pillButton(L10n.tr("切换中继"), 0xFF384254, Color.WHITE, () -> actions.reconnectNow(true));
        LinearLayout.LayoutParams relayLp = new LinearLayout.LayoutParams(0, ui.dp(40), 1);
        relayLp.leftMargin = ui.dp(8);
        recButtons.addView(reconnectRelayBtn, relayLp);
        recCard.addView(recButtons, ui.size(-1, 40));
        ui.gap(recCard, 8);
        reconnectExitBtn = ui.action(L10n.tr("退出会话"), 0xFFFF9799, actions::exitAfterDisconnect);
        reconnectExitBtn.setTextSize(14);
        reconnectExitBtn.setMinHeight(ui.dp(38));
        recCard.addView(reconnectExitBtn, ui.size(-1, 38));
        LayoutParams recCardLp = new LayoutParams(ui.dp(310), -2, Gravity.CENTER);
        reconnectOverlay.addView(recCard, recCardLp);
        reconnectOverlay.setVisibility(GONE);
        addView(reconnectOverlay, new LayoutParams(-1, -1));
    }

    private TextView pillButton(String label, int bgColor, int textColor, Runnable click) {
        TextView btn = ui.action(label, textColor, click);
        btn.setTextSize(12);
        btn.setMinHeight(0);
        btn.setSingleLine();
        btn.setAutoSizeTextTypeUniformWithConfiguration(9, 12, 1, android.util.TypedValue.COMPLEX_UNIT_SP);
        btn.setPadding(ui.dp(10), 0, ui.dp(10), 0);
        btn.setBackground(ui.background(bgColor, 8));
        return btn;
    }

    @android.annotation.SuppressLint("ClickableViewAccessibility")
    private View createEdgeWakeStrip(boolean leftEdge) {
        View strip = new View(getContext());
        strip.setOnTouchListener(new OnTouchListener() {
            float downX;
            boolean tracking;
            @Override public boolean onTouch(View v, MotionEvent e) {
                if (!hideOrbFullscreen || menu != null || pictureInPicture || reconnectOverlay.getVisibility() == VISIBLE) {
                    return false;
                }
                switch (e.getActionMasked()) {
                    case MotionEvent.ACTION_DOWN -> {
                        downX = e.getRawX();
                        tracking = true;
                        return true;
                    }
                    case MotionEvent.ACTION_MOVE -> {
                        if (!tracking) return false;
                        float dx = e.getRawX() - downX;
                        if ((leftEdge && dx > ui.dp(24)) || (!leftEdge && dx < -ui.dp(24))) {
                            tracking = false;
                            performHapticFeedback(HapticFeedbackConstants.KEYBOARD_TAP);
                            openControlCenter();
                        }
                        return true;
                    }
                    case MotionEvent.ACTION_UP, MotionEvent.ACTION_CANCEL -> {
                        tracking = false;
                        return true;
                    }
                }
                return false;
            }
        });
        return strip;
    }

    private void updateOrbVisibility() {
        boolean hideOrb = hideOrbFullscreen && menu == null && !pictureInPicture;
        orb.setVisibility(hideOrb ? GONE : VISIBLE);
        int edgeVis = hideOrb && reconnectOverlay.getVisibility() != VISIBLE ? VISIBLE : GONE;
        leftEdgeWake.setVisibility(edgeVis);
        rightEdgeWake.setVisibility(edgeVis);
    }

    void openControlCenter() {
        if (menu == null) openMenu("controls");
    }

    void toggleShortcutBarOrKeyboard() {
        if (reconnectOverlay.getVisibility() == VISIBLE || pictureInPicture) return;
        if (hideOrbFullscreen && menu == null && !keyboard.isOpen()) {
            openControlCenter();
            return;
        }
        if (menu != null) closeMenu();
        keyboard.bringToFront();
        if (keyboard.isOpen()) keyboard.close();
        else keyboard.openBarOnly();
    }

    void showGestureGuideIfNeeded(SharedPreferences appPrefs) {
        if (appPrefs == null || appPrefs.getBoolean(GESTURE_GUIDE_SHOWN_KEY, false)) return;
        if (gameSession != null && gameSession.isViewOnly()) return;
        appPrefs.edit().putBoolean(GESTURE_GUIDE_SHOWN_KEY, true).apply();
        showGestureGuide();
    }

    private void showGestureGuide() {
        removeCallbacks(hideGestureGuide);
        gestureGuideBubble.setVisibility(VISIBLE);
        gestureGuideBubble.bringToFront();
        postDelayed(hideGestureGuide, 3500L);
    }

    private void dismissGestureGuide() {
        removeCallbacks(hideGestureGuide);
        gestureGuideBubble.setVisibility(GONE);
    }

    void showAutoMatchPrompt(boolean show) {
        boolean visible = show && !autoMatchPromptDismissed && !pictureInPicture
                && reconnectOverlay.getVisibility() != VISIBLE;
        autoMatchPromptBanner.setVisibility(visible ? VISIBLE : GONE);
        positionTopBanners();
    }

    void showReconnectOverlay(boolean visible, boolean retrying, int attempt, int maxAttempts,
                              String detail, boolean canSwitchRelay) {
        if (visible) {
            closeMenu();
            closeKeyboard();
            cancelMouseInput();
            dismissGestureGuide();
            reconnectOverlay.setVisibility(VISIBLE);
            reconnectOverlay.bringToFront();
            reconnectSpinner.setVisibility(retrying ? VISIBLE : GONE);
            reconnectTitle.setText(retrying
                    ? L10n.format("连接已中断，正在自动重连（第 {0}/{1} 次）…", attempt, maxAttempts)
                    : L10n.tr("自动重连失败"));
            String sub = detail != null && !detail.isEmpty() ? detail
                    : L10n.tr(retrying ? "保留当前画面，恢复网络后将自动续接会话" : "请检查网络状态后重试，或尝试切换中继连接");
            reconnectDetail.setText(sub);
            reconnectRetryBtn.setText(L10n.tr(retrying ? "立即重试" : "重新连接"));
            reconnectRelayBtn.setVisibility(canSwitchRelay ? VISIBLE : GONE);
        } else {
            reconnectOverlay.setVisibility(GONE);
        }
        updateOrbVisibility();
    }

    void resetStutterDetector() {
        stutterDetector.reset();
        activeStutter = RemoteNetworkStatistics.StutterCause.NONE;
        stutterBanner.setVisibility(GONE);
        positionTopBanners();
    }

    void setRelative(boolean value) {
        relative = value;
        refreshControlsInPlace();
    }

    void setAudioVolumePercent(int percent) {
        audioVolumePercent = Math.max(0, Math.min(100, percent));
        refreshControlsInPlace();
    }

    void setCutoutFullScreen(boolean enabled) {
        cutoutFullScreen = enabled;
        refreshControlsInPlace();
    }

    void setOrientationMode(RemoteOrientation.Mode mode) {
        orientationMode = mode == null ? RemoteOrientation.Mode.AUTO : mode;
        refreshControlsInPlace();
    }

    void setDisplayList(List<String> names, int selected) {
        cachedDisplayNames = names == null ? Collections.emptyList() : new ArrayList<>(names);
        cachedDisplayIndex = selected;
        renderDisplayPills();
    }

    void setExternalMouseActive(boolean active) {
        if (externalMouseActive == active) return;
        externalMouseActive = active;
        positionMouse();
        refreshControlsInPlace();
    }

    void setExternalPeripherals(boolean mouseConnected, boolean keyboardConnected) {
        boolean changed = externalMouseActive != mouseConnected || externalKeyboardActive != keyboardConnected;
        externalMouseActive = mouseConnected;
        externalKeyboardActive = keyboardConnected;
        if (!changed) return;
        positionMouse();
        refreshControlsInPlace();
    }

    void setHostPlatform(String platform) {
        hostPlatform = platform == null ? "" : platform;
        keyboard.setPlatform(hostPlatform);
        macHost = "macos".equals(hostPlatform);
        knownHost = !hostPlatform.isEmpty() && !"unknown".equals(hostPlatform);
        renderLockBanner();
        refreshGamepadStatus();
        refreshControlsInPlace();
    }

    boolean swapMacCtrlCmd() {
        return macHost && !gameActive && inputDefaults != null
                && inputDefaults.getBoolean(SWAP_MAC_CTRL_CMD_KEY, false);
    }

    @Override public boolean dispatchKeyEventPreIme(KeyEvent event) {
        return (keyboard.editor.isFocused() && actions.preImeKey(event)) || super.dispatchKeyEventPreIme(event);
    }

    boolean gameModeActive() { return gameActive; }
    boolean isEditingGameControls() { return gamePad != null && gamePad.isEditing(); }
    boolean toggleGameMouse() { return gameActive && gamePad.toggleGameMouse(); }

    private boolean acceptsGameInput() {
        return gameActive && !pictureInPicture && !orbPressed && !keyboard.isOpen()
                && menu == null && waiting.getVisibility() == GONE
                && reconnectOverlay.getVisibility() != VISIBLE;
    }

    void attachGamePad(NativeSession session, RemoteVideoView video, SharedPreferences defaults) {
        gameSession = session;
        gameVideo = video;
        inputDefaults = defaults;
        if (gamePad != null) gamePad.setSession(session);
        gameMouseVisible = defaults.getBoolean(VirtualMousePreference.GAME_KEY, false);
        SharedPreferences appPrefs = getContext().getSharedPreferences("settings", Context.MODE_PRIVATE);
        hideOrbFullscreen = appPrefs.getBoolean(HIDE_ORB_FULLSCREEN_KEY, false);
        miniHudEnabled = appPrefs.getBoolean(MINI_HUD_KEY, false);
        audioVolumePercent = actions.audioVolumePercent();
        cutoutFullScreen = actions.cutoutFullScreen();
        orientationMode = actions.orientationMode();
        updateOrbVisibility();
        updateMiniHud();
        if (!session.isViewOnly() && defaults.getBoolean("gameMode", false)) setGameActive(true);
        refreshTouchCapability();
        video.setStreamFrameRate(settings.applied.frameRate);
    }

    private void toggleNativeTouch(boolean enabled) {
        if (inputDefaults == null) return;
        inputDefaults.edit().putBoolean("nativeTouch", enabled).apply();
        refreshTouchCapability();
    }

    void refreshTouchCapability() {
        if (gameVideo == null || inputDefaults == null || gameSession == null) return;
        gameVideo.setNativeTouch(!gameSession.isViewOnly() && inputDefaults.getBoolean("nativeTouch", false));
        positionMouse();
        refreshControlsInPlace();
    }

    private GradientDrawable sessionStatusBackground() { return ui.background(0xB0202024, 14); }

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
        refreshControlsInPlace();
    }

    private void toggleGame() {
        closeMenu();
        closeKeyboard();
        cancelMouseInput();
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
            FrameLayout videoParent = (FrameLayout) gameVideo.getParent();
            videoParent.addView(gamePad, videoParent.indexOfChild(gameVideo) + 1, new LayoutParams(-1, -1));
        }
        if (!active) gamePad.setEditing(false);
        updateGamePadVisibility();
    }

    private void updateGamePadVisibility() {
        if (gamePad != null)
            gamePad.setVisibility(gameActive && !pictureInPicture && waiting.getVisibility() == GONE ? VISIBLE : GONE);
    }

    void attachMouseBar(FrameLayout container, int index, VirtualMouseBar bar) {
        mouseBar = bar;
        container.addView(bar, index, new FrameLayout.LayoutParams(
                ui.dp(VirtualMouseBar.WIDTH_DP), ui.dp(VirtualMouseBar.HEIGHT_DP), Gravity.TOP | Gravity.LEFT));
        drag(bar.dragHandle, bar, null);
        bar.setVisibility(GONE);
    }

    void cancelMouseInput() {
        if (gameVideo != null) gameVideo.releaseMouse();
        if (mouseBar != null) mouseBar.cancelInput();
        if (gameActive && gamePad != null) gamePad.release();
    }

    void setPictureInPicture(boolean value) {
        pictureInPicture = value;
        if (value) { cancelMouseInput(); closeMenu(); closeKeyboard(); dismissGestureGuide(); }
        setVisibility(value ? GONE : VISIBLE);
        updateGamePadVisibility();
        positionMouse();
        updateOrbIdleTimer();
        updateOrbVisibility();
        updateMiniHud();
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
        if (!show) { positionTopBanners(); return; }
        boolean canControl = gameSession != null && !gameSession.isViewOnly();
        lockSasButton.setVisibility(canControl && "windows".equals(hostPlatform) ? VISIBLE : GONE);
        lockKeyboardButton.setVisibility(canControl ? VISIBLE : GONE);
        positionTopBanners();
    }

    void updateRemoteUpdateBanner(String text, int progress, boolean reconnecting, boolean dismissible) {
        boolean show = !pictureInPicture && text != null && !text.isEmpty();
        updateBanner.setVisibility(show ? VISIBLE : GONE);
        if (show) {
            if (!android.text.TextUtils.equals(updateBannerText.getText(), text)) updateBannerText.setText(text);
            updateBannerCancel.setVisibility(reconnecting ? VISIBLE : GONE);
            updateBannerDismiss.setVisibility(!reconnecting && dismissible ? VISIBLE : GONE);
            boolean showBar = progress >= 0 && progress <= 100;
            updateBannerProgress.setVisibility(showBar ? VISIBLE : GONE);
            if (showBar) updateBannerProgress.setProgress(progress);
        }
        positionTopBanners();
    }

    private void positionTopBanners() {
        int yOffset = 0;
        View[] banners = {updateBanner, lockBanner, stutterBanner, autoMatchPromptBanner};
        for (View banner : banners) {
            if (banner.getVisibility() != VISIBLE) {
                banner.setTranslationY(0);
                continue;
            }
            banner.setTranslationY(yOffset);
            int h = banner.getHeight() > 0 ? banner.getHeight() : ui.dp(46);
            yOffset += h + ui.dp(8);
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
        positionMouse();
        refreshControlsInPlace();
    }

    void setVirtualMouseVisible(boolean value) {
        if (regularMouseVisible == value) return;
        regularMouseVisible = value;
        positionMouse();
        refreshControlsInPlace();
    }

    private void positionMouse() {
        if (mouseBar == null || gameVideo == null) return;
        boolean visible = gameSession != null && !gameSession.isViewOnly()
                && !externalMouseActive && !externalKeyboardActive
                && VirtualMousePreference.shown(mouseVisible(), gameActive && gamePad != null && gamePad.isEditing(),
                        pictureInPicture, waiting.getVisibility() != GONE);
        if (!visible) {
            if (mouseBar.getVisibility() == VISIBLE) cancelMouseInput();
            mouseBar.setVisibility(GONE);
            gameVideo.positionMouseBar(null, 0, 0);
            return;
        }
        int hostWidth = gameVideo.getWidth() > 0 ? gameVideo.getWidth() : getWidth();
        int hostHeight = gameVideo.getHeight() > 0 ? gameVideo.getHeight() : getHeight();
        float height = ui.dp(gameVideo.mouseBarHeightDp());
        float maxY = hostHeight - height - ui.dp(8);
        gameVideo.positionMouseBar(mouseBar, hostWidth - ui.dp(VirtualMouseBar.WIDTH_DP + 8), maxY);
        mouseBar.setVisibility(menu == null ? VISIBLE : INVISIBLE);
    }

    void refreshSessionControls() { refreshControlsInPlace(); }

    void setMuted(boolean value) {
        muted = value;
        refreshControlsInPlace();
    }

    boolean acceptsTouchpadScroll() {
        return menu == null && waiting.getVisibility() == GONE && reconnectOverlay.getVisibility() != VISIBLE;
    }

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

    void videoSize(int width, int height) {
        waiting.setVisibility(GONE);
        updateGamePadVisibility();
        positionMouse();
    }

    void resetVideoStatistics() {
        statistics(new RemoteNetworkStatistics.Snapshot(network.report, 0, 0, 0, Double.NaN,
                network.rtt, network.remoteEncoder, network.localDecoder, network.host, network.captureMethod));
    }

    void statistics(RemoteNetworkStatistics.Snapshot value) {
        network = value;
        updateMiniHud();
        updateHeaderStatus();
        renderNetwork();
        evaluateStutter(value);
    }

    private void evaluateStutter(RemoteNetworkStatistics.Snapshot snap) {
        if (pictureInPicture || reconnectOverlay.getVisibility() == VISIBLE || waiting.getVisibility() == VISIBLE) {
            return;
        }
        int targetFps = settings != null && settings.applied.frameRate > 0 ? settings.applied.frameRate : 60;
        RemoteNetworkStatistics.StutterCause cause = stutterDetector.observe(snap, targetFps, SystemClock.elapsedRealtime());
        if (cause == RemoteNetworkStatistics.StutterCause.NONE || cause == activeStutter) return;
        activeStutter = cause;
        boolean canRelay = gameSession != null && !gameSession.isDirectSession() && snap.isDirect();
        if (cause == RemoteNetworkStatistics.StutterCause.NETWORK) {
            stutterText.setText(L10n.tr("网络延迟或丢包偏高"));
            if (canRelay) {
                stutterPrimaryBtn.setText(L10n.tr("切换中继"));
                stutterPrimaryBtn.setVisibility(VISIBLE);
                stutterSecondaryBtn.setText(L10n.tr("切省流"));
                stutterSecondaryBtn.setVisibility(VISIBLE);
            } else {
                stutterPrimaryBtn.setText(L10n.tr("省流流畅"));
                stutterPrimaryBtn.setVisibility(VISIBLE);
                stutterSecondaryBtn.setVisibility(GONE);
            }
        } else {
            stutterText.setText(L10n.tr("解码负载偏高或帧率下降"));
            stutterPrimaryBtn.setText(L10n.tr("降 60fps / 省流"));
            stutterPrimaryBtn.setVisibility(VISIBLE);
            stutterSecondaryBtn.setVisibility(GONE);
        }
        stutterBanner.setVisibility(VISIBLE);
        positionTopBanners();
    }

    private int qualityDotColor() {
        if (network == null || !Double.isFinite(network.rtt)) return 0xFF34C759;
        if (network.rtt > 120.0) return 0xFFFF453A;
        if (network.rtt > 60.0) return 0xFFFFCC00;
        return 0xFF34C759;
    }

    private void updateMiniHud() {
        boolean show = miniHudEnabled && !pictureInPicture && waiting.getVisibility() == GONE
                && reconnectOverlay.getVisibility() != VISIBLE;
        miniHud.setVisibility(show ? VISIBLE : GONE);
        if (!show) return;
        miniHudDot.setBackground(ui.background(qualityDotColor(), 4));
        String rttStr = RemoteNetworkStatistics.latency(network.rtt);
        String tag = network.shortModeTag();
        String text = (tag.isEmpty() ? "" : tag + " · ") + rttStr + " · " + network.fps + "fps";
        if (!android.text.TextUtils.equals(miniHudText.getText(), text)) miniHudText.setText(text);
    }

    private void updateHeaderStatus() {
        if (headerStatusText == null || headerStatusDot == null) return;
        headerStatusDot.setBackground(ui.background(qualityDotColor(), 4));
        boolean direct = network.isDirect();
        String badge = network.transportBadge();
        if (headerModeBadge != null) {
            if (badge.isEmpty()) {
                headerModeBadge.setVisibility(GONE);
            } else {
                headerModeBadge.setVisibility(VISIBLE);
                if (!android.text.TextUtils.equals(headerModeBadge.getText(), badge)) {
                    headerModeBadge.setText(badge);
                }
                GradientDrawable badgeBg = ui.background(direct ? ui.successSurface : ui.warningSurface, 6);
                badgeBg.setStroke(Math.max(1, ui.dp(0.5f)), direct ? ui.green : ui.warning);
                headerModeBadge.setBackground(badgeBg);
                headerModeBadge.setTextColor(direct ? ui.green : ui.warning);
            }
        }
        String mode = network.mode();
        if ("—".equals(mode) || (badge.isEmpty() && L10n.tr("未知").equals(mode))) {
            mode = L10n.tr("已连接");
        }
        String summary = mode + " · " + RemoteNetworkStatistics.latency(network.rtt) + " · " + network.fps + "fps";
        if (!android.text.TextUtils.equals(headerStatusText.getText(), summary)) {
            headerStatusText.setText(summary);
        }
        if (headerStatusText.getParent() instanceof View capsule) {
            String desc = L10n.tr("网络状态") + "，" + (badge.isEmpty() ? "" : badge + " ") + summary;
            if (!android.text.TextUtils.equals(capsule.getContentDescription(), desc)) {
                capsule.setContentDescription(desc);
            }
        }
        if (encryptionBadge != null) {
            boolean srtp = network.report != null && network.report.srtp;
            String encText = srtp ? "🔒 " + L10n.tr("SRTP 端到端媒体加密已启用") : L10n.tr("安全传输链路");
            if (!android.text.TextUtils.equals(encryptionBadge.getText(), encText)) {
                encryptionBadge.setText(encText);
            }
            encryptionBadge.setTextColor(srtp ? ui.green : ui.secondary);
        }
    }

    void videoSettings(RemoteVideoSettings value) {
        settings = value;
        if (gameVideo != null) gameVideo.setStreamFrameRate(value.applied.frameRate);
        renderVideoSettings();
    }

    void displayResolutions(RemoteDisplayResolutions value, int display) {
        resolutions = value;
        resolutionDisplay = display;
        renderResolutions();
    }

    void displayDpi(RemoteDisplayDpi value, int display) {
        displayDpi = value;
        resolutionDisplay = display;
        renderDpi();
    }

    void autoMatchResolution(RemoteAutoMatchResolution value) {
        autoMatch = value;
        renderAutoMatch();
    }

    void remoteHostUpdater(RemoteHostUpdater value, String fallbackLatestVersion, boolean versionCheckOutdated) {
        hostUpdater = value;
        remoteUpdateFallbackVersion = fallbackLatestVersion == null ? "" : fallbackLatestVersion;
        remoteUpdateVersionOutdated = versionCheckOutdated;
        renderRemoteUpdate();
    }

    void closeFileBrowser() { if (remoteList != null) closeMenu(); }
    void onHostInfo() { if (remoteList != null) remoteList.onHostInfo(); }
    void fileBrowserChanged(org.json.JSONObject event) { if (remoteList != null) remoteList.receive(event); }

    void privacyScreen(RemotePrivacyScreen value) { privacy = value; renderPrivacy(); }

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
        if (transferButton == null || sendLabel == null || receiveLabel == null) return;
        SessionFiles files = gameSession.files;
        transferLabel(sendLabel, files.sendStatus());
        transferLabel(receiveLabel, files.receiveStatus());
        SessionFiles.Transfer only = files.size() == 1 ? files.get(0) : null;
        String title = files.size() == 0 ? "" : L10n.tr("查看传输队列") + " (" + files.size() + ")";
        if (only != null && only.canSave()) {
            title = L10n.tr(only.state == SessionFiles.State.SAVE_FAILED ? "重试" : "保存收到的文件");
        }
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

    private void closeMenu() { closeMenu(true); }

    private void closeMenu(boolean restoreMouse) {
        if (remoteList != null) { remoteList.close(); remoteList = null; }
        dismissDialogs();
        if (menu != null) { removeView(menu); menu = null; menuScroll = null; }
        if (shield != null) { removeView(shield); shield = null; }
        clearMenuRefs();
        orb.setContentDescription(L10n.tr("展开远程控制菜单"));
        if (restoreMouse) positionMouse();
        updateOrbVisibility();
        updateOrbIdleTimer();
    }

    private void clearMenuRefs() {
        headerStatusDot = null;
        headerModeBadge = null;
        headerStatusText = null;
        tabButtons = null;
        tabPanels = null;
        touchModeCard = pointerModeCard = null;
        workstationBanner = null;
        workstationBannerText = null;
        touchModeIcon = pointerModeIcon = null;
        touchModeTitle = pointerModeTitle = null;
        tileKeyboard = tileShortcutBar = tileVirtualMouse = tileGameMode = null;
        tileVirtualMouseCaption = tileGameModeCaption = editGameBtn = null;
        sensitivitySeek = null;
        sensitivityValue = null;
        advancedInputBody = null;
        advancedInputChevron = loupeHintView = offsetHintView = null;
        swTouchLoupe = swPointerOffset = swNativeTouch = swPinPointer = swFollowPointer = swInvertWheel = swFixedPicture = null;
        btnKeyMapping = null;
        controlGamepadHost = advGamepadHost = audioGamepadHost = null;
        presetButtons = null;
        presetSubtitle = null;
        displayPillsSection = displayPillsRow = null;
        orientationControl = null;
        cutoutSwitch = null;
        customVideoBody = null;
        customVideoChevron = null;
        videoFeedback = resolutionButton = resolutionFeedback = null;
        dpiSection = null;
        dpiButton = dpiFeedback = null;
        autoMatchSwitch = null;
        autoMatchFeedback = null;
        settingRows.clear();
        qualityButtons = null;
        qualityHostNotice = null;
        sendLabel = receiveLabel = transferButton = null;
        fileRemoteBtn = fileSendBtn = null;
        swClipboardSync = swHideOrb = swMiniHud = null;
        btnOpenClipboard = null;
        tileViewOnly = tilePortForward = null;
        tilePortForwardCaption = null;
        powerSection = null;
        btnPowerLock = btnPowerRestart = null;
        privacyButton = null;
        privacyIcon = null;
        privacyFeedback = privacyCaption = encryptionBadge = null;
        swReceiveAudio = swHostAudioMute = swMicrophone = null;
        volumeSeek = null;
        volumeValueText = null;
        remoteUpdateSection = null;
        remoteUpdateBadge = remoteUpdateButton = remoteUpdateStatus = null;
        remoteUpdateProgress = null;
        gamepadCountView = gamepadNamesView = gamepadStatusView = null;
        gamepadPassthroughSwitch = gamepadRumbleSwitch = null;
        fileList = null;
        trafficCells = null;
        trafficRows = null;
        networkDetails = null;
        netModeCard = null;
        netModeBadge = netModeDetail = null;
        netSummaryMode = netSummaryRtt = netSummaryFps = netSummaryRes = null;
        netProBody = null;
        netProChevron = null;
        p2pDiagSection = natRow = punchRow = portMapRow = degradeRow = routeSection = null;
        natValue = punchValue = firewallBadge = portMapValue = degradeValue = null;
        routeButtons = null;
        encryptionLock = encryptionOpen = null;
    }

    private void openMenu(String page) {
        actions.releasePhysicalKeys();
        cancelMouseInput();
        closeMenu(false);
        menuPage = page;

        shield = new View(getContext());
        shield.setBackgroundColor(0x38000000);
        shield.setOnGenericMotionListener(CONSUME_MOUSE_BUTTONS);
        shield.setOnClickListener(v -> closeMenu());
        addView(shield, new LayoutParams(-1, -1));

        menu = ui.column();
        menu.setPadding(ui.dp(12), ui.dp(10), ui.dp(12), ui.dp(10));
        ui.card(menu, 20);
        menu.setElevation(ui.dp(14));
        menu.setClickable(true);
        menu.setOnGenericMotionListener(CONSUME_MOUSE_BUTTONS);
        menu.setImportantForAccessibility(IMPORTANT_FOR_ACCESSIBILITY_NO);

        if ("controls".equals(page)) {
            buildControlCenterHeader();
            buildControlCenterTabs();
            menuScroll = new ScrollView(getContext());
            menuScroll.setScrollBarStyle(View.SCROLLBARS_OUTSIDE_OVERLAY);
            menuScroll.setClipToPadding(false);
            menuScroll.setPadding(0, 0, 0, ui.dp(12));
            menu.addView(menuScroll, new LinearLayout.LayoutParams(-1, 0, 1));
            FrameLayout tabHost = new FrameLayout(getContext());
            menuScroll.addView(tabHost, new FrameLayout.LayoutParams(-1, -2));
            tabPanels = new LinearLayout[4];
            tabPanels[0] = buildInputTab();
            tabPanels[1] = buildVideoTab();
            tabPanels[2] = buildToolsTab();
            tabPanels[3] = buildSecurityAudioTab();
            for (int i = 0; i < 4; i++) {
                tabPanels[i].setVisibility(i == activeTab ? VISIBLE : GONE);
                tabHost.addView(tabPanels[i], new FrameLayout.LayoutParams(-1, -2));
            }
            selectTab(activeTab, false);
            refreshControlsInPlace();
        } else {
            buildSubPage(page);
        }

        int availW = getWidth() > 0 ? getWidth() : getMeasuredWidth();
        int availH = getHeight() > 0 ? getHeight() : getMeasuredHeight();
        addView(menu, new LayoutParams(panelWidth(availW, availH), panelHeight(availW, availH)));
        orb.bringToFront();
        orb.setContentDescription(L10n.tr("收起远程控制菜单"));
        positionMouse();
        updateOrbVisibility();
        updateOrbIdleTimer();
    }

    private void buildControlCenterHeader() {
        LinearLayout header = ui.row();
        header.setGravity(Gravity.CENTER_VERTICAL);

        // Compact live status capsule (click -> Network Diagnostics).
        LinearLayout statusCapsule = ui.row();
        statusCapsule.setBackground(ui.background(ui.dark ? ui.control : 0xFFF0F2F6, 14));
        statusCapsule.setPadding(ui.dp(10), ui.dp(6), ui.dp(10), ui.dp(6));
        statusCapsule.setClickable(true);
        statusCapsule.setFocusable(true);
        statusCapsule.setContentDescription(L10n.tr("网络状态"));
        statusCapsule.setOnClickListener(v -> openMenu("network"));
        headerStatusDot = new View(getContext());
        headerStatusDot.setBackground(ui.background(qualityDotColor(), 4));
        LinearLayout.LayoutParams dotLp = ui.size(8, 8);
        dotLp.rightMargin = ui.dp(6);
        statusCapsule.addView(headerStatusDot, dotLp);
        headerModeBadge = ui.text("", 10, true);
        headerModeBadge.setSingleLine();
        headerModeBadge.setPadding(ui.dp(6), ui.dp(2), ui.dp(6), ui.dp(2));
        headerModeBadge.setVisibility(GONE);
        LinearLayout.LayoutParams badgeLp = ui.size(-2, -2);
        badgeLp.rightMargin = ui.dp(6);
        statusCapsule.addView(headerModeBadge, badgeLp);
        headerStatusText = ui.text(L10n.tr("已连接"), 12, true);
        headerStatusText.setGravity(Gravity.CENTER_VERTICAL | Gravity.START);
        headerStatusText.setSingleLine();
        headerStatusText.setEllipsize(android.text.TextUtils.TruncateAt.END);
        headerStatusText.setAutoSizeTextTypeUniformWithConfiguration(9, 12, 1, android.util.TypedValue.COMPLEX_UNIT_SP);
        headerStatusText.setFontFeatureSettings("tnum");
        statusCapsule.addView(headerStatusText, new LinearLayout.LayoutParams(0, ui.dp(22), 1));
        TextView arrow = ui.text("›", 15, false);
        arrow.setTextColor(ui.secondary);
        arrow.setPadding(ui.dp(4), 0, 0, 0);
        statusCapsule.addView(arrow);
        header.addView(statusCapsule, new LinearLayout.LayoutParams(0, ui.dp(36), 1));

        // Right-side compact red disconnect power icon.
        FrameLayout disconnectBtn = new FrameLayout(getContext());
        disconnectBtn.setBackground(ui.background(DANGER_FILL, 10));
        disconnectBtn.setContentDescription(L10n.tr("断开连接"));
        disconnectBtn.setClickable(true);
        disconnectBtn.setFocusable(true);
        disconnectBtn.addView(ui.icon("power", Color.WHITE), new LayoutParams(ui.dp(18), ui.dp(18), Gravity.CENTER));
        disconnectBtn.setOnClickListener(v -> {
            v.performHapticFeedback(HapticFeedbackConstants.VIRTUAL_KEY);
            closeMenu();
            closeKeyboard();
            actions.disconnect();
        });
        LinearLayout.LayoutParams discLp = ui.size(34, 34);
        discLp.leftMargin = ui.dp(8);
        header.addView(disconnectBtn, discLp);

        View closeBtn = ui.iconButton("close", L10n.tr("关闭控制栏"), this::closeMenu);
        LinearLayout.LayoutParams closeLp = ui.size(34, 34);
        closeLp.leftMargin = ui.dp(6);
        header.addView(closeBtn, closeLp);

        menu.addView(header);
        ui.gap(menu, 10);
        updateHeaderStatus();
    }

    private void buildControlCenterTabs() {
        String[] titles = {L10n.tr("操控"), L10n.tr("画面"), L10n.tr("工具"), L10n.tr("安全与音频")};
        LinearLayout bar = ui.row();
        bar.setBackground(ui.background(ui.control, 12));
        bar.setPadding(ui.dp(3), ui.dp(3), ui.dp(3), ui.dp(3));
        tabButtons = new TextView[4];
        for (int i = 0; i < 4; i++) {
            final int tab = i;
            TextView btn = ui.action(titles[i], ui.ink, () -> selectTab(tab, true));
            btn.setTextSize(12);
            btn.setMinHeight(0);
            btn.setSingleLine();
            btn.setAutoSizeTextTypeUniformWithConfiguration(9, 12, 1, android.util.TypedValue.COMPLEX_UNIT_SP);
            btn.setPadding(ui.dp(4), 0, ui.dp(4), 0);
            btn.setOnClickListener(v -> {
                v.performHapticFeedback(HapticFeedbackConstants.KEYBOARD_TAP);
                selectTab(tab, true);
            });
            bar.addView(btn, new LinearLayout.LayoutParams(0, ui.dp(32), 1));
            tabButtons[i] = btn;
        }
        menu.addView(bar);
        ui.gap(menu, 10);
    }

    private void selectTab(int tab, boolean resetScroll) {
        activeTab = Math.max(0, Math.min(3, tab));
        if (tabButtons != null) {
            for (int i = 0; i < tabButtons.length; i++) {
                boolean selected = i == activeTab;
                tabButtons[i].setSelected(selected);
                tabButtons[i].setBackground(selected ? ui.background(ui.selection, 9) : null);
                tabButtons[i].setTextColor(selected ? (ui.dark ? Color.WHITE : ui.blue) : ui.secondary);
            }
        }
        if (tabPanels != null) {
            for (int i = 0; i < tabPanels.length; i++) {
                tabPanels[i].setVisibility(i == activeTab ? VISIBLE : GONE);
            }
        }
        if (resetScroll && menuScroll != null) menuScroll.scrollTo(0, 0);
        if (activeTab == 1) {
            renderDisplayPills();
            renderVideoSettings();
            renderResolutions();
            renderDpi();
            renderAutoMatch();
        } else if (activeTab == 2) {
            filesChanged();
        } else if (activeTab == 3) {
            renderPrivacy();
            renderRemoteUpdate();
        }
        refreshGamepadStatus();
        requestLayout();
    }

    // ==================== TAB 0: 操控 ====================
    private LinearLayout buildInputTab() {
        LinearLayout panel = ui.column();

        // Peripheral workstation adaptive status banner (visible when external mouse/keyboard connected).
        workstationBanner = ui.row();
        workstationBanner.setBackground(ui.background(ui.accentSurface, 12));
        workstationBanner.setPadding(ui.dp(10), ui.dp(8), ui.dp(10), ui.dp(8));
        workstationBanner.addView(ui.icon("keyboard", ui.blue), ui.size(16, 16));
        workstationBannerText = ui.text("", 12, true);
        workstationBannerText.setTextColor(ui.blue);
        workstationBannerText.setPadding(ui.dp(8), 0, 0, 0);
        workstationBanner.addView(workstationBannerText, new LinearLayout.LayoutParams(0, -2, 1));
        LinearLayout.LayoutParams wsLp = new LinearLayout.LayoutParams(-1, -2);
        wsLp.bottomMargin = ui.dp(10);
        workstationBanner.setVisibility(GONE);
        panel.addView(workstationBanner, wsLp);

        // Primary 2-mode toggle: 触控模式 / 指针模式.
        LinearLayout modeRow = ui.row();
        touchModeIcon = ui.icon("touch", ui.ink);
        touchModeTitle = ui.text(L10n.tr("触控模式"), 13, true);
        touchModeCard = modeChoiceCard(touchModeIcon, touchModeTitle, L10n.tr("点哪打哪 · 单指平移"), () -> {
            if (relative) actions.mouse();
        });
        pointerModeIcon = ui.icon("mouse", ui.ink);
        pointerModeTitle = ui.text(L10n.tr("指针模式"), 13, true);
        pointerModeCard = modeChoiceCard(pointerModeIcon, pointerModeTitle, L10n.tr("触控板 · 双击拖拽"), () -> {
            if (!relative) actions.mouse();
        });
        modeRow.addView(touchModeCard, new LinearLayout.LayoutParams(0, -2, 1));
        LinearLayout.LayoutParams pLp = new LinearLayout.LayoutParams(0, -2, 1);
        pLp.leftMargin = ui.dp(8);
        modeRow.addView(pointerModeCard, pLp);
        panel.addView(modeRow);
        ui.gap(panel, 10);

        // 4 Quick action tiles.
        LinearLayout quickRow = ui.row();
        tileKeyboard = actionTile("keyboard", L10n.tr("键盘"), () -> { closeMenu(); toggleKeyboard(); });
        tileShortcutBar = actionTile("shortcuts", L10n.tr("快捷键条"), () -> {
            closeMenu();
            keyboard.bringToFront();
            keyboard.toggleBarOnly();
        });
        tileVirtualMouse = actionTile("mouse", L10n.tr("虚拟鼠标"), this::toggleMouse);
        tileVirtualMouseCaption = (TextView) tileVirtualMouse.getChildAt(2);
        tileGameMode = actionTile("gamepad", L10n.tr("游戏模式"), this::toggleGame);
        tileGameModeCaption = (TextView) tileGameMode.getChildAt(2);
        LinearLayout[] tiles = {tileKeyboard, tileShortcutBar, tileVirtualMouse, tileGameMode};
        for (int i = 0; i < tiles.length; i++) {
            LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(0, ui.dp(56), 1);
            if (i > 0) lp.leftMargin = ui.dp(7);
            quickRow.addView(tiles[i], lp);
        }
        panel.addView(quickRow);

        editGameBtn = ui.action(L10n.tr("编辑游戏按键"), ui.blue, () -> {
            closeMenu();
            if (gamePad != null) gamePad.setEditing(true);
        });
        editGameBtn.setTextSize(13);
        editGameBtn.setMinHeight(ui.dp(36));
        editGameBtn.setBackground(ui.background(ui.accentSurface, 10));
        LinearLayout.LayoutParams editLp = new LinearLayout.LayoutParams(-1, ui.dp(36));
        editLp.topMargin = ui.dp(8);
        panel.addView(editGameBtn, editLp);

        ui.gap(panel, 10);

        // Pointer sensitivity slider card (0.5x – 3.0x, default 1.35x).
        LinearLayout sensCard = subCard();
        LinearLayout sensTop = ui.row();
        sensTop.addView(ui.text(L10n.tr("指针灵敏度"), 13, true), new LinearLayout.LayoutParams(0, -2, 1));
        sensitivityValue = ui.text("1.35x", 12, true);
        sensitivityValue.setTextColor(ui.blue);
        sensitivityValue.setFontFeatureSettings("tnum");
        sensTop.addView(sensitivityValue);
        sensCard.addView(sensTop);
        sensitivitySeek = new SeekBar(getContext());
        sensitivitySeek.setMax(50); // 0.50 .. 3.00 in 0.05 steps
        sensitivitySeek.setOnSeekBarChangeListener(new SeekBar.OnSeekBarChangeListener() {
            @Override public void onProgressChanged(SeekBar seekBar, int progress, boolean fromUser) {
                float val = 0.5f + progress * 0.05f;
                sensitivityValue.setText(String.format(Locale.ROOT, "%.2fx", val));
                if (fromUser && !updatingUi) actions.setPointerSensitivity(val);
            }
            @Override public void onStartTrackingTouch(SeekBar seekBar) {}
            @Override public void onStopTrackingTouch(SeekBar seekBar) {}
        });
        sensCard.addView(sensitivitySeek, ui.size(-1, -2));
        panel.addView(sensCard);

        // On-demand gamepad card slot (appears automatically only when a gamepad is connected).
        controlGamepadHost = ui.column();
        panel.addView(controlGamepadHost);

        ui.gap(panel, 10);

        // Collapsible advanced input section.
        LinearLayout advCard = subCard();
        LinearLayout advHeader = ui.row();
        advHeader.setClickable(true);
        advHeader.setFocusable(true);
        advHeader.addView(ui.text(L10n.tr("高级操控"), 13, true), new LinearLayout.LayoutParams(0, -2, 1));
        advancedInputChevron = ui.text(advancedInputExpanded ? "▾" : "▸", 15, false);
        advancedInputChevron.setTextColor(ui.secondary);
        advHeader.addView(advancedInputChevron);
        advCard.addView(advHeader, ui.size(-1, 34));

        advancedInputBody = ui.column();
        advancedInputBody.setVisibility(advancedInputExpanded ? VISIBLE : GONE);
        advHeader.setOnClickListener(v -> {
            advancedInputExpanded = !advancedInputExpanded;
            advancedInputChevron.setText(advancedInputExpanded ? "▾" : "▸");
            advancedInputBody.setVisibility(advancedInputExpanded ? VISIBLE : GONE);
            refreshGamepadStatus();
            requestLayout();
        });

        swTouchLoupe = switchRow(advancedInputBody, L10n.tr("精准触控放大镜"), checked -> {
            actions.setTouchLoupeEnabled(checked);
            refreshControlsInPlace();
        });
        loupeHintView = ui.text(L10n.tr("触控模式下长按或拖点时在指尖上方显示放大准星"), 11, false);
        loupeHintView.setTextColor(ui.secondary);
        loupeHintView.setPadding(0, 0, 0, ui.dp(4));
        advancedInputBody.addView(loupeHintView);
        swPointerOffset = switchRow(advancedInputBody, L10n.tr("指针防遮挡偏移"), checked -> {
            actions.setPointerFingerOffsetEnabled(checked);
            refreshControlsInPlace();
        });
        offsetHintView = ui.text(L10n.tr("触控模式下将指针相对指尖上移 16dp，避免手指遮挡小按钮"), 11, false);
        offsetHintView.setTextColor(ui.secondary);
        offsetHintView.setPadding(0, 0, 0, ui.dp(4));
        advancedInputBody.addView(offsetHintView);

        swNativeTouch = switchRow(advancedInputBody, L10n.tr("原生触控"), checked -> toggleNativeTouch(checked));
        swPinPointer = switchRow(advancedInputBody, L10n.tr("固定指针"), checked -> {
            if (gameVideo == null || inputDefaults == null) return;
            VirtualMousePreference mouse = new VirtualMousePreference(inputDefaults);
            Mode next = checked ? Mode.PINNED : Mode.MANUAL;
            gameVideo.setMouseBarMode(next);
            mouse.setMode(next);
            refreshControlsInPlace();
        });
        swFollowPointer = switchRow(advancedInputBody, L10n.tr("虚拟鼠标跟随指针"), checked -> {
            if (gameVideo == null || inputDefaults == null) return;
            VirtualMousePreference mouse = new VirtualMousePreference(inputDefaults);
            Mode next = checked ? Mode.FOLLOW : Mode.MANUAL;
            gameVideo.setMouseBarMode(next);
            mouse.setMode(next);
            refreshControlsInPlace();
        });
        swInvertWheel = switchRow(advancedInputBody, L10n.tr("翻转滚轮方向"), checked -> {
            if (gameVideo == null || inputDefaults == null) return;
            gameVideo.setInvertWheel(checked);
            inputDefaults.edit().putBoolean(VirtualMousePreference.INVERT_WHEEL_KEY, checked).apply();
            refreshControlsInPlace();
        });
        swFixedPicture = switchRow(advancedInputBody, L10n.tr("光标贴边保持画面原位"), checked -> {
            if (gameVideo == null || inputDefaults == null) return;
            gameVideo.setFixedPicture(checked);
            inputDefaults.edit().putBoolean("fixedPicture", checked).apply();
            refreshControlsInPlace();
        });

        btnKeyMapping = compactLinkRow(advancedInputBody, L10n.tr("外接按键映射"), () -> {
            closeMenu();
            actions.releasePhysicalKeys();
            actions.keyboardMapping();
        });
        compactLinkRow(advancedInputBody, L10n.tr("手势操作说明"), () -> {
            closeMenu();
            showGestureGuide();
        });
        advGamepadHost = ui.column();
        advancedInputBody.addView(advGamepadHost);

        advCard.addView(advancedInputBody);
        panel.addView(advCard);
        return panel;
    }

    // ==================== TAB 1: 画面 ====================
    private LinearLayout buildVideoTab() {
        LinearLayout panel = ui.column();

        // 4+1 scenario video quality presets at top.
        LinearLayout presetCard = subCard();
        presetCard.addView(ui.text(L10n.tr("画质场景模式"), 13, true));
        ui.gap(presetCard, 8);
        RemoteVideoSettings.Preset[] presets = RemoteVideoSettings.Preset.values();
        presetButtons = new TextView[presets.length];
        LinearLayout row1 = ui.row();
        LinearLayout row2 = ui.row();
        for (int i = 0; i < presets.length; i++) {
            final RemoteVideoSettings.Preset preset = presets[i];
            TextView pill = ui.action(preset.title(), ui.ink, () -> actions.applyVideoPreset(preset));
            pill.setTextSize(12);
            pill.setSingleLine();
            pill.setAutoSizeTextTypeUniformWithConfiguration(9, 12, 1, android.util.TypedValue.COMPLEX_UNIT_SP);
            pill.setMinHeight(ui.dp(34));
            pill.setPadding(ui.dp(6), 0, ui.dp(6), 0);
            LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(0, ui.dp(34), 1);
            if (i < 3) {
                if (i > 0) lp.leftMargin = ui.dp(6);
                row1.addView(pill, lp);
            } else {
                if (i > 3) lp.leftMargin = ui.dp(6);
                row2.addView(pill, lp);
            }
            presetButtons[i] = pill;
        }
        presetCard.addView(row1);
        ui.gap(presetCard, 6);
        presetCard.addView(row2);
        ui.gap(presetCard, 6);
        presetSubtitle = ui.text("", 11, false);
        presetSubtitle.setTextColor(ui.secondary);
        presetCard.addView(presetSubtitle);
        panel.addView(presetCard);
        ui.gap(panel, 10);

        // Horizontal multi-display one-tap pill switcher (no AlertDialog!).
        displayPillsSection = subCard();
        displayPillsSection.addView(ui.text(L10n.tr("切换显示器"), 13, true));
        ui.gap(displayPillsSection, 8);
        HorizontalScrollView displayScroll = new HorizontalScrollView(getContext());
        displayScroll.setHorizontalScrollBarEnabled(false);
        displayPillsRow = ui.row();
        displayScroll.addView(displayPillsRow);
        displayPillsSection.addView(displayScroll, ui.size(-1, -2));
        panel.addView(displayPillsSection);
        ui.gap(panel, 10);

        // Screen adaptation card: auto-match, 3-state orientation, cutout full-bleed.
        LinearLayout screenCard = subCard();
        autoMatchSwitch = switchRow(screenCard, L10n.tr("自动匹配手机屏幕"), checked -> actions.toggleAutoMatchResolution(checked));
        autoMatchFeedback = ui.text("", 11, false);
        autoMatchFeedback.setTextColor(ui.secondary);
        autoMatchFeedback.setAccessibilityLiveRegion(ACCESSIBILITY_LIVE_REGION_POLITE);
        screenCard.addView(autoMatchFeedback);
        ui.gap(screenCard, 8);

        TextView orientTitle = ui.text(L10n.tr("屏幕方向"), 12, false);
        orientTitle.setTextColor(ui.secondary);
        screenCard.addView(orientTitle);
        ui.gap(screenCard, 5);
        orientationControl = new SegmentedControl(ui, RemoteOrientation.modeLabels(), orientationMode.ordinal(), true, idx -> {
            RemoteOrientation.Mode next = RemoteOrientation.Mode.values()[idx];
            orientationMode = next;
            actions.setOrientationMode(next);
        });
        screenCard.addView(orientationControl);
        ui.gap(screenCard, 8);

        cutoutSwitch = switchRow(screenCard, L10n.tr("异形屏全屏铺满"), checked -> {
            cutoutFullScreen = checked;
            actions.setCutoutFullScreen(checked);
        });
        panel.addView(screenCard);
        ui.gap(panel, 10);

        // Collapsible custom video parameters section.
        LinearLayout customCard = subCard();
        LinearLayout customHeader = ui.row();
        customHeader.setClickable(true);
        customHeader.setFocusable(true);
        customHeader.addView(ui.text(L10n.tr("自定义视频参数"), 13, true), new LinearLayout.LayoutParams(0, -2, 1));
        customVideoChevron = ui.text(customVideoExpanded ? "▾" : "▸", 15, false);
        customVideoChevron.setTextColor(ui.secondary);
        customHeader.addView(customVideoChevron);
        customCard.addView(customHeader, ui.size(-1, 34));

        customVideoBody = ui.column();
        customVideoBody.setVisibility(customVideoExpanded ? VISIBLE : GONE);
        customHeader.setOnClickListener(v -> {
            customVideoExpanded = !customVideoExpanded;
            customVideoChevron.setText(customVideoExpanded ? "▾" : "▸");
            customVideoBody.setVisibility(customVideoExpanded ? VISIBLE : GONE);
            requestLayout();
        });

        videoFeedback = ui.text("", 12, false);
        videoFeedback.setOnClickListener(v -> actions.retryVideoSettings());
        videoFeedback.setPadding(0, ui.dp(4), 0, ui.dp(6));
        customVideoBody.addView(videoFeedback);

        TextView resolutionTitle = ui.text(L10n.tr("被控端分辨率"), 12, false);
        resolutionTitle.setTextColor(ui.secondary);
        customVideoBody.addView(resolutionTitle);
        ui.gap(customVideoBody, 5);
        resolutionButton = ui.action("", ui.ink, this::chooseResolution);
        resolutionButton.setTextSize(13);
        resolutionButton.setBackground(ui.background(ui.dark ? 0xFF393C44 : 0xFFE6E8EE, 8));
        customVideoBody.addView(resolutionButton, ui.size(-1, 34));
        resolutionFeedback = ui.text("", 11, false);
        resolutionFeedback.setTextColor(ui.secondary);
        customVideoBody.addView(resolutionFeedback);
        ui.gap(customVideoBody, 10);

        dpiSection = ui.column();
        TextView dpiTitle = ui.text(L10n.tr("缩放比例 (DPI)"), 12, false);
        dpiTitle.setTextColor(ui.secondary);
        dpiSection.addView(dpiTitle);
        ui.gap(dpiSection, 5);
        dpiButton = ui.action("", ui.ink, this::chooseDpi);
        dpiButton.setTextSize(13);
        dpiButton.setBackground(ui.background(ui.dark ? 0xFF393C44 : 0xFFE6E8EE, 8));
        dpiSection.addView(dpiButton, ui.size(-1, 34));
        dpiFeedback = ui.text("", 11, false);
        dpiFeedback.setTextColor(ui.secondary);
        dpiSection.addView(dpiFeedback);
        ui.gap(dpiSection, 10);
        customVideoBody.addView(dpiSection);

        buildQualityPicker(customVideoBody);
        ui.gap(customVideoBody, 10);
        settingRows.add(new SettingRow(customVideoBody, 1, L10n.tr("画面采集帧率"),
                new String[]{"30 fps", "60 fps", "120 fps", "144 fps"}, new int[]{30, 60, 120, 144}));
        ui.gap(customVideoBody, 10);
        settingRows.add(new SettingRow(customVideoBody, 2, L10n.tr("画面偏好"),
                RemoteVideoSettings.preferences(), new int[]{0, 1, 2}));

        customCard.addView(customVideoBody);
        panel.addView(customCard);
        return panel;
    }

    // ==================== TAB 2: 工具 ====================
    private LinearLayout buildToolsTab() {
        LinearLayout panel = ui.column();

        // Unified File Transfer card (merged old "远端文件" + "文件传输").
        LinearLayout fileCard = subCard();
        fileCard.addView(ui.text(L10n.tr("文件传输"), 13, true));
        ui.gap(fileCard, 8);
        LinearLayout fileBtnRow = ui.row();
        int teal = FileUi.teal(ui);
        fileRemoteBtn = FileUi.button(ui, "display", L10n.tr("远端文件"), teal, FileUi.tint(teal), () -> {
            browserReturnPage = "controls";
            openMenu("browser");
        });
        fileSendBtn = FileUi.button(ui, "upload", L10n.tr("发送文件"), ui.blue, FileUi.tint(ui.blue), actions::sendFile);
        fileBtnRow.addView(fileRemoteBtn, new LinearLayout.LayoutParams(0, ui.dp(44), 1));
        fileBtnRow.addView(new View(getContext()), ui.size(8, 1));
        fileBtnRow.addView(fileSendBtn, new LinearLayout.LayoutParams(0, ui.dp(44), 1));
        fileCard.addView(fileBtnRow);
        sendLabel = ui.text("", 11, false);
        sendLabel.setTextColor(ui.secondary);
        sendLabel.setPadding(0, ui.dp(4), 0, 0);
        fileCard.addView(sendLabel);
        receiveLabel = ui.text("", 11, false);
        receiveLabel.setTextColor(ui.secondary);
        fileCard.addView(receiveLabel);
        transferButton = ui.action("", ui.blue, this::showTransfers);
        transferButton.setTextSize(13);
        transferButton.setMinHeight(ui.dp(34));
        fileCard.addView(transferButton);
        panel.addView(fileCard);
        ui.gap(panel, 10);

        // Clipboard card with persistent auto-sync toggle + modern BottomSheet button.
        LinearLayout clipCard = subCard();
        swClipboardSync = switchRow(clipCard, L10n.tr("剪贴板双向自动同步"), checked -> {
            actions.setClipboardAutoSync(checked);
            refreshControlsInPlace();
        });
        btnOpenClipboard = compactLinkRow(clipCard, L10n.tr("打开剪贴板面板"), () -> {
            closeMenu();
            actions.clipboard();
        });
        panel.addView(clipCard);
        ui.gap(panel, 10);

        // Utility tiles: 仅观看 / 端口转发 / 网络诊断.
        LinearLayout utilRow = ui.row();
        tileViewOnly = actionTile("monitor_eye", L10n.tr("仅观看"), this::toggleViewOnly);
        tilePortForward = actionTile("tunnel", L10n.tr("端口转发"), () -> {
            closeMenu();
            actions.releasePhysicalKeys();
            actions.portForward();
        });
        tilePortForwardCaption = (TextView) tilePortForward.getChildAt(2);
        LinearLayout tileNet = actionTile("chart", L10n.tr("网络诊断"), () -> openMenu("network"));
        LinearLayout[] utilTiles = {tileViewOnly, tilePortForward, tileNet};
        for (int i = 0; i < utilTiles.length; i++) {
            LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(0, ui.dp(56), 1);
            if (i > 0) lp.leftMargin = ui.dp(7);
            utilRow.addView(utilTiles[i], lp);
        }
        panel.addView(utilRow);
        ui.gap(panel, 10);

        // Remote power shortcuts (Lock / Restart with double confirmation).
        powerSection = subCard();
        powerSection.addView(ui.text(L10n.tr("远端电源快捷操作"), 13, true));
        ui.gap(powerSection, 8);
        LinearLayout powerRow = ui.row();
        btnPowerLock = pillActionButton("lock", L10n.tr("锁定远端"), ui.ink,
                ui.dark ? 0xFF393C44 : 0xFFE6E8EE, this::confirmLockRemote);
        btnPowerRestart = pillActionButton("refresh", L10n.tr("重启远端"), ui.red,
                ui.errorSurface, this::confirmRestartRemote);
        powerRow.addView(btnPowerLock, new LinearLayout.LayoutParams(0, ui.dp(40), 1));
        powerRow.addView(new View(getContext()), ui.size(8, 1));
        powerRow.addView(btnPowerRestart, new LinearLayout.LayoutParams(0, ui.dp(40), 1));
        powerSection.addView(powerRow);
        panel.addView(powerSection);
        ui.gap(panel, 10);

        // Overlay display switches: Fullscreen hide orb & touch-passthrough mini HUD.
        LinearLayout displayPrefsCard = subCard();
        swHideOrb = switchRow(displayPrefsCard, L10n.tr("全屏隐藏悬浮球"), checked -> {
            hideOrbFullscreen = checked;
            getContext().getSharedPreferences("settings", Context.MODE_PRIVATE)
                    .edit().putBoolean(HIDE_ORB_FULLSCREEN_KEY, checked).apply();
            updateOrbVisibility();
            if (checked) {
                Toast.makeText(getContext(), L10n.tr("悬浮球已隐藏，可从屏幕左右边缘内滑或三指轻点唤出"), Toast.LENGTH_LONG).show();
            }
        });
        TextView orbHint = ui.text(L10n.tr("开启后隐藏球体，支持边缘内滑或三指轻点唤出"), 11, false);
        orbHint.setTextColor(ui.secondary);
        displayPrefsCard.addView(orbHint);
        ui.gap(displayPrefsCard, 6);
        swMiniHud = switchRow(displayPrefsCard, L10n.tr("迷你延迟/FPS 胶囊"), checked -> {
            miniHudEnabled = checked;
            getContext().getSharedPreferences("settings", Context.MODE_PRIVATE)
                    .edit().putBoolean(MINI_HUD_KEY, checked).apply();
            updateMiniHud();
        });
        TextView hudHint = ui.text(L10n.tr("左上角常驻极简网络胶囊，100% 触控透传不挡操作"), 11, false);
        hudHint.setTextColor(ui.secondary);
        displayPrefsCard.addView(hudHint);
        panel.addView(displayPrefsCard);

        return panel;
    }

    // ==================== TAB 3: 安全与音频 ====================
    private LinearLayout buildSecurityAudioTab() {
        LinearLayout panel = ui.column();

        // Privacy & encryption card.
        LinearLayout privacyCard = subCard();
        privacyButton = ui.row();
        privacyButton.setClickable(true);
        privacyButton.setFocusable(true);
        privacyButton.setPadding(ui.dp(6), ui.dp(6), ui.dp(6), ui.dp(6));
        privacyButton.setBackground(ui.background(ui.dark ? 0xFF393C44 : 0xFFE8ECF2, 10));
        privacyIcon = ui.icon("eye", ui.ink);
        privacyButton.addView(privacyIcon, ui.size(20, 20));
        privacyCaption = ui.text(L10n.tr("隐私屏"), 14, true);
        privacyCaption.setPadding(ui.dp(10), 0, 0, 0);
        privacyButton.addView(privacyCaption, new LinearLayout.LayoutParams(0, -2, 1));
        privacyButton.setOnClickListener(v -> actions.togglePrivacy());
        privacyCard.addView(privacyButton, ui.size(-1, 44));
        privacyFeedback = ui.text("", 11, false);
        privacyFeedback.setTextColor(ui.secondary);
        privacyFeedback.setPadding(0, ui.dp(6), 0, 0);
        privacyCard.addView(privacyFeedback);

        ui.gap(privacyCard, 8);
        encryptionBadge = ui.text("", 11, false);
        encryptionBadge.setTextColor(ui.green);
        privacyCard.addView(encryptionBadge);
        panel.addView(privacyCard);
        ui.gap(panel, 10);

        // Audio & Microphone card (with 0-100% local volume slider driving native AAudio!).
        LinearLayout audioCard = subCard();
        audioCard.addView(ui.text(L10n.tr("音频与麦克风"), 13, true));
        ui.gap(audioCard, 6);
        swReceiveAudio = switchRow(audioCard, L10n.tr("接收远端声音"), checked -> {
            if (muted == checked) actions.mute();
        });
        LinearLayout volHeader = ui.row();
        volHeader.setPadding(0, ui.dp(6), 0, 0);
        volHeader.addView(ui.text(L10n.tr("本机播放音量"), 12, false), new LinearLayout.LayoutParams(0, -2, 1));
        volumeValueText = ui.text(audioVolumePercent + "%", 12, true);
        volumeValueText.setTextColor(ui.blue);
        volumeValueText.setFontFeatureSettings("tnum");
        volHeader.addView(volumeValueText);
        audioCard.addView(volHeader);
        volumeSeek = new SeekBar(getContext());
        volumeSeek.setMax(100);
        volumeSeek.setProgress(audioVolumePercent);
        volumeSeek.setOnSeekBarChangeListener(new SeekBar.OnSeekBarChangeListener() {
            @Override public void onProgressChanged(SeekBar seekBar, int progress, boolean fromUser) {
                volumeValueText.setText(progress + "%");
                if (fromUser && !updatingUi) {
                    audioVolumePercent = progress;
                    actions.setAudioVolumePercent(progress);
                }
            }
            @Override public void onStartTrackingTouch(SeekBar seekBar) {}
            @Override public void onStopTrackingTouch(SeekBar seekBar) {}
        });
        audioCard.addView(volumeSeek, ui.size(-1, -2));

        swHostAudioMute = switchRow(audioCard, L10n.tr("被控端静音运行"), checked -> {
            if (gameSession != null && gameSession.isHostLocalAudioMuted() != checked) {
                actions.toggleHostAudio();
            }
        });
        swMicrophone = switchRow(audioCard, L10n.tr("共享麦克风"), checked -> actions.toggleMicrophone());
        panel.addView(audioCard);
        ui.gap(panel, 10);

        // Remote host updater card (migrated from Video tab; highlighted when update available).
        remoteUpdateSection = subCard();
        LinearLayout ruHeader = ui.row();
        ruHeader.addView(ui.text(L10n.tr("远程升级被控端"), 13, true), new LinearLayout.LayoutParams(0, -2, 1));
        remoteUpdateBadge = ui.text(L10n.tr("新版本"), 10, true);
        remoteUpdateBadge.setTextColor(Color.WHITE);
        remoteUpdateBadge.setBackground(ui.background(ui.primaryFill, 8));
        remoteUpdateBadge.setPadding(ui.dp(7), ui.dp(2), ui.dp(7), ui.dp(2));
        remoteUpdateBadge.setVisibility(GONE);
        ruHeader.addView(remoteUpdateBadge);
        remoteUpdateSection.addView(ruHeader);
        ui.gap(remoteUpdateSection, 8);
        remoteUpdateButton = ui.action("", ui.blue, actions::triggerRemoteUpdate);
        remoteUpdateButton.setTextSize(13);
        remoteUpdateButton.setMinHeight(ui.dp(36));
        remoteUpdateButton.setBackground(ui.background(ui.dark ? 0xFF393C44 : 0xFFE8ECF2, 8));
        remoteUpdateSection.addView(remoteUpdateButton, ui.size(-1, 36));
        remoteUpdateProgress = new ProgressBar(getContext(), null, android.R.attr.progressBarStyleHorizontal);
        remoteUpdateProgress.setMax(100);
        remoteUpdateProgress.setVisibility(GONE);
        LinearLayout.LayoutParams ruProgParams = new LinearLayout.LayoutParams(-1, ui.dp(6));
        ruProgParams.topMargin = ui.dp(6);
        remoteUpdateSection.addView(remoteUpdateProgress, ruProgParams);
        remoteUpdateStatus = ui.text("", 11, false);
        remoteUpdateStatus.setTextColor(ui.secondary);
        remoteUpdateStatus.setPadding(0, ui.dp(4), 0, 0);
        remoteUpdateSection.addView(remoteUpdateStatus);
        panel.addView(remoteUpdateSection);

        // On-demand gamepad card slot when peripheral is connected.
        audioGamepadHost = ui.column();
        panel.addView(audioGamepadHost);
        return panel;
    }

    private void confirmLockRemote() {
        new AlertDialog.Builder(getContext())
                .setTitle(L10n.tr("锁定远端电脑？"))
                .setMessage(L10n.tr("将立即锁定远端系统屏幕，之后需要输入系统密码或锁屏凭据才能解锁。"))
                .setNegativeButton(L10n.tr("取消"), null)
                .setPositiveButton(L10n.tr("确认锁定"), (d, w) -> {
                    closeMenu();
                    actions.lockWorkstation();
                })
                .show();
    }

    private void confirmRestartRemote() {
        new AlertDialog.Builder(getContext())
                .setTitle(L10n.tr("重启远端电脑？"))
                .setMessage(L10n.tr("重启将关闭远端所有未保存的程序并暂时断开连接。请确认远端工作已保存。"))
                .setNegativeButton(L10n.tr("取消"), null)
                .setPositiveButton(L10n.tr("确认重启"), (d, w) -> {
                    closeMenu();
                    actions.restartRemoteHost();
                })
                .show();
    }

    private LinearLayout subCard() {
        LinearLayout card = ui.column();
        card.setBackground(ui.background(ui.dark ? ui.control : 0xFFF3F4F7, 14));
        card.setPadding(ui.dp(12), ui.dp(10), ui.dp(12), ui.dp(10));
        return card;
    }

    private LinearLayout modeChoiceCard(MobileUi.Icon icon, TextView titleView, String subtitle, Runnable onClick) {
        LinearLayout card = ui.column();
        card.setPadding(ui.dp(10), ui.dp(10), ui.dp(10), ui.dp(10));
        card.setClickable(true);
        card.setFocusable(true);
        LinearLayout top = ui.row();
        top.addView(icon, ui.size(18, 18));
        titleView.setPadding(ui.dp(6), 0, 0, 0);
        top.addView(titleView, new LinearLayout.LayoutParams(0, -2, 1));
        card.addView(top);
        ui.gap(card, 3);
        TextView sub = ui.text(subtitle, 10, false);
        sub.setTextColor(ui.secondary);
        sub.setMaxLines(1);
        sub.setEllipsize(android.text.TextUtils.TruncateAt.END);
        card.addView(sub);
        card.setOnClickListener(v -> {
            v.performHapticFeedback(HapticFeedbackConstants.VIRTUAL_KEY);
            onClick.run();
        });
        return card;
    }

    private LinearLayout actionTile(String iconName, String label, Runnable onClick) {
        LinearLayout tile = ui.column();
        tile.setGravity(Gravity.CENTER);
        tile.setBackground(ui.background(ui.dark ? ui.control : 0xFFF3F4F7, 12));
        tile.setClickable(true);
        tile.setFocusable(true);
        tile.addView(ui.icon(iconName, ui.ink), ui.size(19, 19));
        ui.gap(tile, 4);
        TextView caption = ui.text(label, 11, false);
        caption.setGravity(Gravity.CENTER);
        caption.setSingleLine();
        caption.setAutoSizeTextTypeUniformWithConfiguration(8, 11, 1, android.util.TypedValue.COMPLEX_UNIT_SP);
        caption.setPadding(ui.dp(3), 0, ui.dp(3), 0);
        tile.addView(caption, new LinearLayout.LayoutParams(-1, -2));
        tile.setContentDescription(label);
        tile.setOnClickListener(v -> {
            v.performHapticFeedback(HapticFeedbackConstants.VIRTUAL_KEY);
            onClick.run();
        });
        return tile;
    }

    private LinearLayout pillActionButton(String iconName, String label, int textColor, int bgColor, Runnable onClick) {
        LinearLayout btn = ui.row();
        btn.setGravity(Gravity.CENTER);
        btn.setBackground(ui.background(bgColor, 10));
        btn.setClickable(true);
        btn.setFocusable(true);
        btn.addView(ui.icon(iconName, textColor), ui.size(16, 16));
        TextView tv = ui.text(label, 12, true);
        tv.setTextColor(textColor);
        tv.setPadding(ui.dp(6), 0, 0, 0);
        btn.addView(tv);
        btn.setOnClickListener(v -> {
            v.performHapticFeedback(HapticFeedbackConstants.VIRTUAL_KEY);
            onClick.run();
        });
        return btn;
    }

    private Switch switchRow(LinearLayout parent, String title, java.util.function.Consumer<Boolean> onChanged) {
        Switch sw = new Switch(getContext());
        sw.setText(title);
        sw.setTextSize(13);
        sw.setTextColor(ui.ink);
        sw.setOnCheckedChangeListener((btn, checked) -> {
            if (updatingUi) return;
            onChanged.accept(checked);
        });
        parent.addView(sw, ui.size(-1, 38));
        return sw;
    }

    private View compactLinkRow(LinearLayout parent, String title, Runnable onClick) {
        LinearLayout row = ui.row();
        row.setClickable(true);
        row.setFocusable(true);
        row.setPadding(0, ui.dp(8), 0, ui.dp(8));
        row.addView(ui.text(title, 13, false), new LinearLayout.LayoutParams(0, -2, 1));
        TextView chevron = ui.text("›", 17, false);
        chevron.setTextColor(ui.secondary);
        row.addView(chevron);
        row.setOnClickListener(v -> onClick.run());
        parent.addView(row, ui.size(-1, -2));
        return row;
    }

    // ==================== IN-PLACE DIFF REFRESH (ZERO REBUILD, ZERO SCROLL JUMP) ====================
    private void refreshControlsInPlace() {
        if (menu == null || !"controls".equals(menuPage)) return;
        updatingUi = true;
        try {
            boolean viewOnly = gameSession != null && gameSession.isViewOnly();
            VirtualMousePreference mouse = inputDefaults == null ? null : new VirtualMousePreference(inputDefaults);
            Mode barMode = mouse == null ? Mode.MANUAL : mouse.mode();
            boolean pinned = barMode == Mode.PINNED;
            boolean follows = barMode == Mode.FOLLOW;
            boolean inverted = inputDefaults != null && inputDefaults.getBoolean(VirtualMousePreference.INVERT_WHEEL_KEY, false);
            boolean fixedPic = inputDefaults != null && inputDefaults.getBoolean("fixedPicture", false);
            boolean nativeTouchOn = gameVideo != null && gameVideo.nativeTouchEnabled();

            // Tab 0: 操控
            if (workstationBanner != null && workstationBannerText != null) {
                boolean hasExt = (externalMouseActive || externalKeyboardActive) && !viewOnly;
                workstationBanner.setVisibility(hasExt ? VISIBLE : GONE);
                if (hasExt) {
                    String wsText = externalMouseActive && externalKeyboardActive
                            ? L10n.tr("外设工作站模式 · 已接入外接键鼠，虚拟鼠标已自动隐藏")
                            : externalMouseActive
                            ? L10n.tr("外设工作站模式 · 已接入外接鼠标，虚拟鼠标已自动隐藏")
                            : L10n.tr("外设工作站模式 · 已接入外接键盘，虚拟鼠标已自动隐藏");
                    workstationBannerText.setText(wsText);
                }
            }
            if (touchModeCard != null && pointerModeCard != null) {
                boolean touchSelected = !relative && !nativeTouchOn;
                boolean pointerSelected = relative && !nativeTouchOn;
                styleModeCard(touchModeCard, touchModeIcon, touchModeTitle, touchSelected, !viewOnly && !gameActive);
                styleModeCard(pointerModeCard, pointerModeIcon, pointerModeTitle, pointerSelected, !viewOnly && !gameActive);
            }
            if (tileKeyboard != null) {
                setTileState(tileKeyboard, keyboard.isOpen() && !keyboard.isBarOnly(), !viewOnly && !gameActive);
            }
            if (tileShortcutBar != null) {
                setTileState(tileShortcutBar, keyboard.isBarOnly(), !viewOnly && !gameActive);
            }
            if (tileVirtualMouse != null) {
                tileVirtualMouseCaption.setText(L10n.tr(mouseVisible() ? "收起鼠标" : "虚拟鼠标"));
                setTileState(tileVirtualMouse, mouseVisible(), !viewOnly);
            }
            if (tileGameMode != null) {
                tileGameModeCaption.setText(L10n.tr(gameActive ? "退出游戏" : "游戏模式"));
                setTileState(tileGameMode, gameActive, !viewOnly);
            }
            if (editGameBtn != null) {
                editGameBtn.setVisibility(gameActive && !viewOnly ? VISIBLE : GONE);
            }
            if (sensitivitySeek != null) {
                float sens = actions.pointerSensitivity();
                int prog = Math.max(0, Math.min(50, Math.round((sens - 0.5f) * 20f)));
                if (sensitivitySeek.getProgress() != prog) sensitivitySeek.setProgress(prog);
                sensitivityValue.setText(String.format(Locale.ROOT, "%.2fx", sens));
                sensitivitySeek.setEnabled(!viewOnly);
            }
            boolean showTouchPrecision = !gameActive && !viewOnly;
            if (swTouchLoupe != null) {
                swTouchLoupe.setVisibility(showTouchPrecision ? VISIBLE : GONE);
                swTouchLoupe.setChecked(actions.touchLoupeEnabled());
            }
            if (loupeHintView != null) {
                loupeHintView.setVisibility(showTouchPrecision ? VISIBLE : GONE);
            }
            if (swPointerOffset != null) {
                swPointerOffset.setVisibility(showTouchPrecision ? VISIBLE : GONE);
                swPointerOffset.setChecked(actions.pointerFingerOffsetEnabled());
            }
            if (offsetHintView != null) {
                offsetHintView.setVisibility(showTouchPrecision ? VISIBLE : GONE);
            }
            if (swNativeTouch != null) {
                boolean showNative = gameSession != null && gameSession.supportsNativeTouch() && !viewOnly;
                swNativeTouch.setVisibility(showNative ? VISIBLE : GONE);
                swNativeTouch.setChecked(nativeTouchOn);
            }
            if (swPinPointer != null) {
                swPinPointer.setVisibility(!gameActive && !viewOnly ? VISIBLE : GONE);
                swPinPointer.setChecked(pinned);
            }
            if (swFollowPointer != null) {
                swFollowPointer.setVisibility(!gameActive && !viewOnly ? VISIBLE : GONE);
                swFollowPointer.setChecked(follows);
            }
            if (swInvertWheel != null) {
                swInvertWheel.setVisibility(!gameActive && !viewOnly ? VISIBLE : GONE);
                swInvertWheel.setChecked(inverted);
            }
            if (swFixedPicture != null) {
                swFixedPicture.setChecked(fixedPic);
            }
            if (btnKeyMapping != null) {
                btnKeyMapping.setVisibility(knownHost && !gameActive && !viewOnly ? VISIBLE : GONE);
            }

            // Tab 1: 画面
            if (orientationControl != null) {
                orientationControl.setSelection(orientationMode.ordinal());
            }
            if (cutoutSwitch != null) {
                cutoutSwitch.setChecked(cutoutFullScreen);
            }

            // Tab 2: 工具
            if (fileRemoteBtn != null) fileRemoteBtn.setVisibility(viewOnly ? GONE : VISIBLE);
            if (fileSendBtn != null) fileSendBtn.setVisibility(viewOnly ? GONE : VISIBLE);
            if (swClipboardSync != null) {
                swClipboardSync.setChecked(actions.clipboardAutoSync());
                swClipboardSync.setEnabled(!viewOnly);
                swClipboardSync.setAlpha(viewOnly ? 0.45f : 1f);
            }
            if (btnOpenClipboard != null) {
                btnOpenClipboard.setEnabled(!viewOnly);
                btnOpenClipboard.setAlpha(viewOnly ? 0.45f : 1f);
            }
            if (tileViewOnly != null) {
                setTileState(tileViewOnly, viewOnly, gameSession != null);
            }
            if (tilePortForward != null) {
                int activePf = gameSession != null ? gameSession.activePortForwardCount() : 0;
                tilePortForwardCaption.setText(activePf > 0 ? L10n.tr("端口转发") + " (" + activePf + ")" : L10n.tr("端口转发"));
                setTileState(tilePortForward, activePf > 0, !viewOnly && gameSession != null);
            }
            if (powerSection != null) {
                powerSection.setVisibility(viewOnly ? GONE : VISIBLE);
            }
            if (swHideOrb != null) swHideOrb.setChecked(hideOrbFullscreen);
            if (swMiniHud != null) swMiniHud.setChecked(miniHudEnabled);

            // Tab 3: 安全与音频
            if (encryptionBadge != null) {
                boolean srtp = network != null && network.report != null && network.report.srtp;
                encryptionBadge.setText(srtp ? "🔒 " + L10n.tr("SRTP 端到端媒体加密已启用") : L10n.tr("安全传输链路"));
                encryptionBadge.setTextColor(srtp ? ui.green : ui.secondary);
            }
            if (swReceiveAudio != null) {
                swReceiveAudio.setChecked(!muted);
            }
            if (volumeSeek != null) {
                if (volumeSeek.getProgress() != audioVolumePercent) volumeSeek.setProgress(audioVolumePercent);
                volumeValueText.setText(audioVolumePercent + "%");
                volumeSeek.setEnabled(!muted);
                volumeSeek.setAlpha(muted ? 0.45f : 1f);
            }
            if (swHostAudioMute != null) {
                boolean supported = gameSession != null && gameSession.supportsRemoteHostAudioMute();
                boolean available = supported && !viewOnly;
                swHostAudioMute.setChecked(supported && gameSession.isHostLocalAudioMuted());
                swHostAudioMute.setEnabled(available);
                swHostAudioMute.setAlpha(available ? 1f : 0.45f);
            }
            if (swMicrophone != null) {
                boolean showMic = gameSession != null && gameSession.supportsMicrophone && !viewOnly;
                swMicrophone.setVisibility(showMic ? VISIBLE : GONE);
                if (showMic) {
                    swMicrophone.setChecked(gameSession.microphoneSharing || gameSession.microphonePending());
                    swMicrophone.setText(L10n.tr(gameSession.microphonePending() ? "共享麦克风（连接中…）" : "共享麦克风"));
                }
            }
        } finally {
            updatingUi = false;
        }
        renderPrivacy();
        renderVideoSettings();
        renderDisplayPills();
        renderAutoMatch();
        renderResolutions();
        renderDpi();
        renderRemoteUpdate();
        refreshGamepadStatus();
        filesChanged();
        updateHeaderStatus();
    }

    private void styleModeCard(LinearLayout card, MobileUi.Icon icon, TextView title, boolean selected, boolean enabled) {
        GradientDrawable bg = ui.background(selected ? ui.accentSurface : (ui.dark ? ui.control : 0xFFF3F4F7), 14);
        if (selected) bg.setStroke(ui.dp(1.5f), ui.blue);
        card.setBackground(bg);
        icon.setColor(selected ? ui.blue : ui.ink);
        title.setTextColor(selected ? ui.blue : ui.ink);
        card.setEnabled(enabled);
        card.setAlpha(enabled ? 1f : 0.45f);
    }

    private void setTileState(LinearLayout tile, boolean selected, boolean enabled) {
        tile.setSelected(selected);
        tile.setBackground(ui.background(selected ? ui.accentSurface : (ui.dark ? ui.control : 0xFFF3F4F7), 12));
        tile.setEnabled(enabled);
        tile.setAlpha(enabled ? 1f : 0.45f);
    }

    private void renderDisplayPills() {
        if (displayPillsSection == null || displayPillsRow == null) return;
        List<String> names = cachedDisplayNames.isEmpty() ? actions.displayNames() : cachedDisplayNames;
        int selected = cachedDisplayIndex >= 0 ? cachedDisplayIndex : actions.selectedDisplayIndex();
        if (names.isEmpty()) {
            displayPillsSection.setVisibility(GONE);
            return;
        }
        displayPillsSection.setVisibility(VISIBLE);
        displayPillsRow.removeAllViews();
        for (int i = 0; i < names.size(); i++) {
            final int idx = i;
            boolean active = i == selected;
            String label = names.get(i);
            TextView pill = ui.action(label, active ? Color.WHITE : ui.ink, () -> {
                cachedDisplayIndex = idx;
                actions.selectDisplay(idx);
                renderDisplayPills();
            });
            pill.setTextSize(12);
            pill.setMinHeight(0);
            pill.setSingleLine();
            pill.setPadding(ui.dp(12), 0, ui.dp(12), 0);
            pill.setBackground(ui.background(active ? ui.primaryFill : (ui.dark ? 0xFF393C44 : 0xFFE6E8EE), 16));
            LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(-2, ui.dp(32));
            if (i > 0) lp.leftMargin = ui.dp(6);
            displayPillsRow.addView(pill, lp);
        }
    }

    void refreshGamepadStatus() {
        if (menu == null || !"controls".equals(menuPage)) return;
        int count = actions.connectedGamepadCount();
        boolean hasDriverWarning = false;
        if (actions.isGamepadPassthroughEnabled() && gameSession != null && gameSession.isConnected()) {
            String driver = gameSession.gamepadDriverStatus();
            hasDriverWarning = "missing".equals(driver) || "permission_denied".equals(driver);
        }
        boolean showOnDemand = count > 0 || hasDriverWarning;
        LinearLayout targetHost = null;
        if (showOnDemand && activeTab == 0 && controlGamepadHost != null) targetHost = controlGamepadHost;
        else if (showOnDemand && activeTab == 3 && audioGamepadHost != null) targetHost = audioGamepadHost;
        else if (advancedInputExpanded && activeTab == 0 && advGamepadHost != null) targetHost = advGamepadHost;

        for (LinearLayout host : new LinearLayout[]{controlGamepadHost, advGamepadHost, audioGamepadHost}) {
            if (host != null && host != targetHost) {
                host.removeAllViews();
                host.setVisibility(GONE);
            }
        }
        if (targetHost == null) {
            gamepadCountView = gamepadNamesView = gamepadStatusView = null;
            gamepadPassthroughSwitch = gamepadRumbleSwitch = null;
            return;
        }
        targetHost.setVisibility(VISIBLE);
        if (targetHost.getChildCount() == 0) {
            buildGamepadCardInto(targetHost);
        }
        boolean passthrough = actions.isGamepadPassthroughEnabled();
        boolean rumble = actions.isGamepadRumbleEnabled();
        updatingUi = true;
        if (gamepadPassthroughSwitch != null) gamepadPassthroughSwitch.setChecked(passthrough);
        if (gamepadRumbleSwitch != null) {
            gamepadRumbleSwitch.setChecked(rumble);
            gamepadRumbleSwitch.setEnabled(passthrough);
            gamepadRumbleSwitch.setAlpha(passthrough ? 1f : 0.45f);
        }
        updatingUi = false;
        if (gamepadCountView != null) {
            String countText = count > 0 ? L10n.format("已连接 {0} 个手柄", count)
                    : passthrough ? L10n.tr("未检测到本地手柄") : "";
            gamepadCountView.setText(countText);
            gamepadCountView.setTextColor(count > 0 ? ui.green : ui.secondary);
            gamepadCountView.setVisibility(countText.isEmpty() ? GONE : VISIBLE);
        }
        if (gamepadNamesView != null) {
            List<String> names = actions.connectedGamepadNames();
            if (names != null && !names.isEmpty()) {
                gamepadNamesView.setText(String.join(" · ", names));
                gamepadNamesView.setVisibility(VISIBLE);
            } else {
                gamepadNamesView.setVisibility(GONE);
            }
        }
        if (gamepadStatusView != null) {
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
    }

    private void buildGamepadCardInto(LinearLayout host) {
        ui.gap(host, 8);
        LinearLayout gpCard = subCard();
        LinearLayout gpHeader = ui.row();
        gpHeader.addView(ui.icon("gamepad", ui.blue), ui.size(16, 16));
        TextView gpTitle = ui.text(L10n.tr("游戏手柄"), 12, true);
        gpTitle.setPadding(ui.dp(6), 0, ui.dp(6), 0);
        gpHeader.addView(gpTitle, new LinearLayout.LayoutParams(0, -2, 1));
        gamepadCountView = ui.text("", 11, false);
        gamepadCountView.setTextColor(ui.secondary);
        gpHeader.addView(gamepadCountView);
        gpCard.addView(gpHeader);
        gamepadNamesView = ui.text("", 11, false);
        gamepadNamesView.setTextColor(ui.secondary);
        gamepadNamesView.setSingleLine();
        gamepadNamesView.setEllipsize(android.text.TextUtils.TruncateAt.END);
        gamepadNamesView.setPadding(0, ui.dp(4), 0, 0);
        gamepadNamesView.setVisibility(GONE);
        gpCard.addView(gamepadNamesView);
        ui.gap(gpCard, 4);
        gamepadPassthroughSwitch = switchRow(gpCard, L10n.tr("游戏手柄透传"), checked -> {
            actions.toggleGamepadPassthrough(checked);
            refreshGamepadStatus();
        });
        gamepadRumbleSwitch = switchRow(gpCard, L10n.tr("手柄震动反馈"), checked -> {
            actions.toggleGamepadRumble(checked);
            refreshGamepadStatus();
        });
        gamepadStatusView = ui.text("", 11, false);
        gamepadStatusView.setAccessibilityLiveRegion(ACCESSIBILITY_LIVE_REGION_POLITE);
        gpCard.addView(gamepadStatusView);
        host.addView(gpCard);
    }

    private void renderPrivacy() {
        long now = SystemClock.elapsedRealtime();
        privacy.tick(now);
        String warning = privacy.sessionWarning(now);
        if (!android.text.TextUtils.equals(privacyNoticeText.getText(), warning)) {
            privacyNotice.setVisibility(warning.isEmpty() ? GONE : VISIBLE);
            privacyNoticeText.setText(warning);
        }
        if (privacyFeedback != null) {
            String feedback = privacy.feedback(now);
            if (!android.text.TextUtils.equals(privacyFeedback.getText(), feedback)) privacyFeedback.setText(feedback);
            privacyFeedback.setVisibility(feedback.isEmpty() ? GONE : VISIBLE);
        }
        if (privacyButton == null) return;
        boolean showPrivacy = privacy.desktopAvailable() && (gameSession == null || !gameSession.isViewOnly());
        privacyButton.setVisibility(showPrivacy ? VISIBLE : GONE);
        if (!showPrivacy) return;
        boolean enabled = privacy.enabled(now);
        String action = privacy.active() ? L10n.tr("关闭隐私屏") : L10n.tr("开启隐私屏");
        privacyIcon.setName(enabled ? "eye_off" : "eye");
        privacyIcon.setColor(enabled ? Color.WHITE : ui.ink);
        privacyCaption.setText(privacy.buttonTitle(now));
        privacyCaption.setTextColor(enabled ? Color.WHITE : ui.ink);
        privacyButton.setSelected(enabled);
        privacyButton.setBackground(ui.background(enabled ? ui.primaryFill : (ui.dark ? 0xFF393C44 : 0xFFE8ECF2), 10));
        privacyButton.setContentDescription(action + "，" + privacy.status(now));
        privacyButton.setEnabled(privacy.canToggle(now));
        privacyButton.setAlpha(privacyButton.isEnabled() ? 1f : .45f);
    }

    private final class SettingRow {
        final int field;
        final int[] values;
        final SegmentedControl group;

        SettingRow(LinearLayout body, int field, String title, String[] labels, int[] values) {
            this.field = field;
            this.values = values;
            TextView label = ui.text(title, 12, false);
            label.setTextColor(ui.secondary);
            body.addView(label);
            ui.gap(body, 5);
            group = new SegmentedControl(ui, labels, selectionIndex(), settings.supported,
                    index -> actions.videoSettings(field, values[index]));
            group.setPadding(ui.dp(2), ui.dp(2), ui.dp(2), ui.dp(2));
            body.addView(group);
            for (int i = 0; i < labels.length; i++) {
                TextView button = (TextView) group.getChildAt(i);
                button.setTextSize(12);
                button.setMinHeight(ui.dp(28));
                button.setSingleLine();
                button.setAutoSizeTextTypeUniformWithConfiguration(9, 12, 1, android.util.TypedValue.COMPLEX_UNIT_SP);
                button.setContentDescription(title + "，" + labels[i]);
                button.setLayoutParams(new LinearLayout.LayoutParams(0, ui.dp(28), 1));
            }
        }

        int selectionIndex() {
            if (!settings.pending && settings.appliedRequestId < 0) return -1;
            int selected = field == 0 ? settings.selection.quality : field == 1 ? settings.selection.frameRate : settings.selection.preference;
            for (int i = 0; i < values.length; i++) if (values[i] == selected) return i;
            return 0;
        }

        void render() {
            group.setSelection(selectionIndex());
            group.setOptionsEnabled(settings.supported);
            if (field == 1) {
                for (int i = 0; i < values.length; i++) {
                    group.getChildAt(i).setVisibility(values[i] <= 60 || settings.highFrameRate ? VISIBLE : GONE);
                }
            }
        }
    }

    private void renderResolutions() {
        if (resolutionButton == null) return;
        RemoteDisplayResolutions.Display display = resolutions.display(resolutionDisplay);
        boolean enabled = (gameSession == null || !gameSession.isViewOnly()) && display != null && !display.modes.isEmpty() && !resolutions.pending;
        resolutionButton.setText(display == null ? L10n.tr("设备不支持") : display.current.label() + " ▾");
        resolutionButton.setEnabled(enabled);
        resolutionButton.setAlpha(enabled ? 1f : .45f);
        String feedback = resolutions.feedback();
        resolutionFeedback.setText(feedback);
        resolutionFeedback.setVisibility(feedback.isEmpty() ? GONE : VISIBLE);
    }

    private void chooseResolution() {
        RemoteDisplayResolutions.Display display = resolutions.display(resolutionDisplay);
        if (display == null || resolutions.pending || display.modes.isEmpty()) return;
        String[] labels = new String[display.modes.size()];
        int selected = -1;
        for (int i = 0; i < labels.length; i++) {
            labels[i] = display.modes.get(i).label();
            if (display.current.same(display.modes.get(i))) selected = i;
        }
        if (resolutionDialog != null) { resolutionDialog.dismiss(); resolutionDialog = null; }
        AlertDialog dialog = new AlertDialog.Builder(getContext()).setTitle(L10n.tr("被控端分辨率"))
                .setSingleChoiceItems(labels, selected, (d, index) -> {
                    d.dismiss();
                    RemoteDisplayResolutions.Display current = resolutions.display(resolutionDisplay);
                    if (current != null && current.id == display.id && current.key.equals(display.key)) {
                        actions.displayResolution(display.modes.get(index));
                    }
                }).setNegativeButton(L10n.tr("取消"), null).create();
        resolutionDialog = dialog;
        dialog.setOnDismissListener(d -> { if (resolutionDialog == dialog) resolutionDialog = null; });
        dialog.show();
    }

    private void renderAutoMatch() {
        if (autoMatchSwitch == null || autoMatchFeedback == null) return;
        boolean available = (gameSession == null || !gameSession.isViewOnly()) && autoMatch.supported && !autoMatch.pending;
        updatingUi = true;
        autoMatchSwitch.setChecked(autoMatch.enabled);
        autoMatchSwitch.setEnabled(available);
        autoMatchSwitch.setAlpha(available ? 1f : 0.45f);
        updatingUi = false;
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
        List<Integer> scales = entry.supportedScales;
        String[] labels = new String[scales.size()];
        int selected = -1;
        for (int i = 0; i < scales.size(); i++) {
            int scale = scales.get(i);
            labels[i] = RemoteDisplayDpi.scaleLabel(scale, entry.recommendedDpiPercent);
            if (scale == entry.currentDpiPercent) selected = i;
        }
        if (dpiDialog != null) { dpiDialog.dismiss(); dpiDialog = null; }
        AlertDialog dialog = new AlertDialog.Builder(getContext())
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
        boolean hasUpdate = hostUpdater.isKnownOutdated(remoteUpdateFallbackVersion, remoteUpdateVersionOutdated);
        boolean enabled = !hostUpdater.isBusy();
        GradientDrawable cardBg = ui.background(hasUpdate ? ui.accentSurface : (ui.dark ? ui.control : 0xFFF3F4F7), 14);
        if (hasUpdate) cardBg.setStroke(ui.dp(1), ui.blue);
        remoteUpdateSection.setBackground(cardBg);
        if (remoteUpdateBadge != null) remoteUpdateBadge.setVisibility(hasUpdate ? VISIBLE : GONE);
        remoteUpdateButton.setText(hostUpdater.buttonText(remoteUpdateFallbackVersion, remoteUpdateVersionOutdated));
        remoteUpdateButton.setBackground(ui.background(hasUpdate ? ui.primaryFill : (ui.dark ? 0xFF393C44 : 0xFFE8ECF2), 8));
        remoteUpdateButton.setTextColor(hasUpdate ? Color.WHITE : ui.blue);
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
        qualityHostNotice.setVisibility(GONE);
        body.addView(qualityHostNotice);
    }

    private void renderPresetButtons() {
        if (presetButtons == null) return;
        RemoteVideoSettings.Preset active = settings.activePreset();
        RemoteVideoSettings.Preset[] all = RemoteVideoSettings.Preset.values();
        boolean enabled = settings.supported;
        for (int i = 0; i < presetButtons.length; i++) {
            boolean selected = all[i] == active;
            TextView btn = presetButtons[i];
            btn.setSelected(selected);
            btn.setEnabled(enabled);
            btn.setAlpha(enabled ? 1f : 0.45f);
            btn.setBackground(ui.background(selected ? ui.primaryFill : (ui.dark ? 0xFF393C44 : 0xFFE6E8EE), 9));
            btn.setTextColor(selected ? Color.WHITE : ui.ink);
        }
        if (presetSubtitle != null) {
            presetSubtitle.setText(active != null ? active.subtitle() : L10n.tr("当前使用自定义视频参数"));
        }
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
            pill.setBackground(ui.background(isSelected ? ui.primaryFill : (ui.dark ? 0xFF393C44 : 0xFFE6E8EE), 8));
            pill.setTextColor(isSelected ? Color.WHITE : ui.ink);
        }
        if (qualityHostNotice != null) qualityHostNotice.setVisibility(legacy ? VISIBLE : GONE);
    }

    private void renderVideoSettings() {
        if (videoFeedback != null) {
            String feedback = settings.feedback();
            videoFeedback.setText(feedback);
            videoFeedback.setEnabled(settings.failed);
            videoFeedback.setTextColor(settings.failed ? ui.blue : ui.secondary);
            videoFeedback.setVisibility(feedback.isEmpty() ? GONE : VISIBLE);
        }
        renderPresetButtons();
        renderQualityPicker();
        for (SettingRow row : settingRows) row.render();
    }

    // ==================== SUB-PAGES: NETWORK / FILES / BROWSER ====================
    private void buildSubPage(String page) {
        LinearLayout header = ui.row();
        boolean browser = "browser".equals(page);
        String backTarget = browser ? browserReturnPage : "controls";
        header.addView(ui.iconButton("back", L10n.tr("files".equals(backTarget) ? "文件传输" : "返回控制栏"),
                () -> openMenu(backTarget)), ui.size(30, 32));
        String label = switch (page) {
            case "browser" -> "远端文件";
            case "files" -> "文件传输";
            default -> "网络状态";
        };
        boolean filePage = "files".equals(page) || browser;
        TextView title = ui.text(L10n.tr(label), filePage ? 16 : 15, true);
        title.setPadding(ui.dp(6), 0, 0, 0);
        header.addView(title, new LinearLayout.LayoutParams(0, -2, 1));
        header.addView(ui.iconButton("close", L10n.tr("关闭控制栏"), this::closeMenu), ui.size(30, 32));
        menu.addView(header);
        ui.gap(menu, 10);

        if (browser) {
            remoteList = new RemoteFileList(ui, menu, gameSession, () -> openMenu("files"));
        } else if ("files".equals(page)) {
            if (!gameSession.isViewOnly()) {
                LinearLayout buttons = ui.row();
                int teal = FileUi.teal(ui);
                buttons.addView(FileUi.button(ui, "display", L10n.tr("远端文件"), teal,
                        FileUi.tint(teal), () -> { browserReturnPage = "files"; openMenu("browser"); }),
                        new LinearLayout.LayoutParams(0, ui.dp(48), 1));
                buttons.addView(new View(getContext()), ui.size(10, 1));
                buttons.addView(FileUi.button(ui, "upload", L10n.tr("发送文件"), ui.blue,
                        FileUi.tint(ui.blue), actions::sendFile), new LinearLayout.LayoutParams(0, ui.dp(48), 1));
                menu.addView(buttons);
                ui.gap(menu, 8);
            }
            fileList = new SessionFileList(ui, gameSession.files, actions::saveFile,
                    gameSession.isViewOnly() ? null : gameSession::retryFile);
            fileList.attach(menu);
        } else {
            menuScroll = new ScrollView(getContext());
            menuScroll.setScrollBarStyle(View.SCROLLBARS_OUTSIDE_OVERLAY);
            menuScroll.setClipToPadding(false);
            menuScroll.setPadding(0, 0, 0, ui.dp(12));
            menu.addView(menuScroll, new LinearLayout.LayoutParams(-1, 0, 1));
            LinearLayout body = ui.column();
            body.setPadding(0, 0, ui.dp(6), 0);
            menuScroll.addView(body, new FrameLayout.LayoutParams(-1, -2));
            networkPage(body);
        }
    }

    private void networkPage(LinearLayout body) {
        endpointsExpanded = false;
        // Prominent full-width connection type banner (P2P / LAN / IPv6 vs Relay).
        netModeCard = subCard();
        LinearLayout modeHeader = ui.row();
        TextView modeHeading = ui.text(L10n.tr("连接方式"), 11, false);
        modeHeading.setTextColor(ui.secondary);
        modeHeader.addView(modeHeading, new LinearLayout.LayoutParams(0, -2, 1));
        netModeBadge = ui.text("", 10, true);
        netModeBadge.setSingleLine();
        netModeBadge.setPadding(ui.dp(8), ui.dp(2), ui.dp(8), ui.dp(2));
        netModeBadge.setVisibility(GONE);
        modeHeader.addView(netModeBadge);
        netModeCard.addView(modeHeader);
        ui.gap(netModeCard, 4);
        netSummaryMode = ui.text("—", 16, true);
        netSummaryMode.setMaxLines(2);
        netSummaryMode.setFontFeatureSettings("tnum");
        netModeCard.addView(netSummaryMode);
        netModeDetail = ui.text("", 11, false);
        netModeDetail.setTextColor(ui.secondary);
        netModeDetail.setFontFeatureSettings("tnum");
        netModeDetail.setMaxLines(2);
        netModeDetail.setEllipsize(android.text.TextUtils.TruncateAt.END);
        netModeDetail.setPadding(0, ui.dp(4), 0, 0);
        netModeDetail.setVisibility(GONE);
        netModeCard.addView(netModeDetail);
        body.addView(netModeCard);
        ui.gap(body, 8);

        // Compact 3-metric summary row: Latency / FPS / Resolution.
        LinearLayout summaryRow = ui.row();
        netSummaryRtt = summaryTile(summaryRow, L10n.tr("延迟"), false);
        netSummaryFps = summaryTile(summaryRow, L10n.tr("帧率"), true);
        netSummaryRes = summaryTile(summaryRow, L10n.tr("分辨率"), true);
        body.addView(summaryRow);
        ui.gap(body, 10);

        // Collapsible pro diagnostics & manual route switching (expanded by default).
        LinearLayout proCard = subCard();
        LinearLayout proHeader = ui.row();
        proHeader.setClickable(true);
        proHeader.setFocusable(true);
        proHeader.addView(ui.text(L10n.tr("专业诊断与路由切换"), 13, true), new LinearLayout.LayoutParams(0, -2, 1));
        netProChevron = ui.text(networkProExpanded ? "▾" : "▸", 15, false);
        netProChevron.setTextColor(ui.secondary);
        proHeader.addView(netProChevron);
        proCard.addView(proHeader, ui.size(-1, 34));

        netProBody = ui.column();
        netProBody.setVisibility(networkProExpanded ? VISIBLE : GONE);
        proHeader.setOnClickListener(v -> {
            networkProExpanded = !networkProExpanded;
            netProChevron.setText(networkProExpanded ? "▾" : "▸");
            netProBody.setVisibility(networkProExpanded ? VISIBLE : GONE);
            requestLayout();
        });

        trafficCells = new TextView[4][3];
        trafficRows = new LinearLayout[4];
        String[] names = {L10n.tr("视频"), L10n.tr("音频"), L10n.tr("数据"), L10n.tr("合计")};
        LinearLayout heading = trafficRow(netProBody, "", new TextView[3], false);
        ((TextView) heading.getChildAt(1)).setText(L10n.tr("接收"));
        ((TextView) heading.getChildAt(2)).setText(L10n.tr("发送"));
        ((TextView) heading.getChildAt(3)).setText(L10n.tr("丢包率"));
        for (int i = 0; i < heading.getChildCount(); i++) ((TextView) heading.getChildAt(i)).setTextColor(ui.secondary);
        for (int i = 0; i < 4; i++) trafficRows[i] = trafficRow(netProBody, names[i], trafficCells[i], i == 3);
        ui.gap(netProBody, 10);
        ui.divider(netProBody);
        ui.gap(netProBody, 10);

        String[] titles = {L10n.tr("帧率"), L10n.tr("目标帧率"), L10n.tr("分辨率"), L10n.tr("画面延时"),
                L10n.tr("连接延时（RTT）"), L10n.tr("连接方式"), L10n.tr("本端地址"), L10n.tr("对端地址"),
                L10n.tr("媒体加密"), L10n.tr("控制端"), L10n.tr("被控端"), L10n.tr("采集方式"),
                L10n.tr("被控端编码器"), L10n.tr("控制端解码器")};
        networkDetails = new TextView[titles.length];
        for (int i = 0; i < titles.length; i++) {
            LinearLayout row = ui.row();
            boolean longValue = i >= LOCAL_ENDPOINT && i != ENCRYPTION;
            TextView title = ui.text(titles[i], 12, false);
            title.setTextColor(ui.secondary);
            row.addView(title, longValue ? new LinearLayout.LayoutParams(-2, -2) : new LinearLayout.LayoutParams(0, -2, 1));
            if (i == ENCRYPTION) {
                encryptionLock = ui.icon("lock", ui.green);
                encryptionOpen = ui.icon("unlock", ui.secondary);
                for (View icon : new View[]{encryptionLock, encryptionOpen}) {
                    LinearLayout.LayoutParams p = ui.size(14, 14);
                    p.rightMargin = ui.dp(4);
                    row.addView(icon, p);
                }
            }
            TextView value = ui.text("—", 12, false);
            value.setFontFeatureSettings("tnum");
            if (longValue) {
                value.setGravity(Gravity.END);
                value.setSingleLine();
                value.setEllipsize(android.text.TextUtils.TruncateAt.MARQUEE);
                value.setMarqueeRepeatLimit(-1);
                value.setSelected(true);
                LinearLayout.LayoutParams p = new LinearLayout.LayoutParams(0, -2, 1);
                p.leftMargin = ui.dp(8);
                row.addView(value, p);
            } else {
                row.addView(value);
            }
            if (i == CONNECTION_MODE) {
                row.setOnClickListener(v -> { endpointsExpanded = !endpointsExpanded; renderNetwork(); requestLayout(); });
            }
            networkDetails[i] = value;
            LinearLayout.LayoutParams layout = new LinearLayout.LayoutParams(-1, -2);
            if (i > 0) layout.topMargin = ui.dp(7);
            netProBody.addView(row, layout);
        }

        p2pDiagSection = ui.column();
        ui.gap(p2pDiagSection, 10);
        ui.divider(p2pDiagSection);
        ui.gap(p2pDiagSection, 8);
        LinearLayout diagCard = ui.column();
        diagCard.setBackground(ui.background(ui.dark ? 0xFF282B31 : 0xFFEAECEF, 8));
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
        netProBody.addView(p2pDiagSection);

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
            btn.setBackground(ui.background(ui.dark ? 0xFF393C44 : 0xFFE6E8EE, 7));
            LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(0, ui.dp(32), 1);
            if (i > 0) lp.leftMargin = ui.dp(5);
            routeRow.addView(btn, lp);
            routeButtons[i] = btn;
        }
        routeSection.addView(routeRow);
        routeSection.setVisibility(gameSession != null && !gameSession.isDirectSession() ? VISIBLE : GONE);
        netProBody.addView(routeSection);

        proCard.addView(netProBody);
        body.addView(proCard);
        renderNetwork();
    }

    private TextView summaryTile(LinearLayout row, String label, boolean leftMargin) {
        LinearLayout card = subCard();
        card.setGravity(Gravity.CENTER_HORIZONTAL);
        card.setPadding(ui.dp(8), ui.dp(9), ui.dp(8), ui.dp(9));
        TextView k = ui.text(label, 10, false);
        k.setTextColor(ui.secondary);
        k.setGravity(Gravity.CENTER);
        k.setSingleLine();
        card.addView(k, new LinearLayout.LayoutParams(-1, -2));
        ui.gap(card, 4);
        TextView v = ui.text("—", 13, true);
        v.setGravity(Gravity.CENTER);
        v.setSingleLine();
        v.setAutoSizeTextTypeUniformWithConfiguration(9, 13, 1, android.util.TypedValue.COMPLEX_UNIT_SP);
        v.setFontFeatureSettings("tnum");
        card.addView(v, new LinearLayout.LayoutParams(-1, ui.dp(20)));
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(0, -2, 1);
        if (leftMargin) lp.leftMargin = ui.dp(7);
        row.addView(card, lp);
        return v;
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

    private LinearLayout trafficRow(LinearLayout body, String title, TextView[] cells, boolean total) {
        LinearLayout row = ui.row();
        row.setPadding(ui.dp(4), ui.dp(5), ui.dp(4), ui.dp(5));
        body.addView(row);
        if (total) row.setBackground(ui.background(ui.dark ? 0xFF393C44 : 0x122E7ADB, 5));
        TextView label = ui.text(title, 11, total);
        row.addView(label, ui.size(28, -2));
        for (int i = 0; i < 3; i++) {
            TextView cell = ui.text("—", 11, total);
            cell.setGravity(Gravity.END);
            cell.setSingleLine();
            cell.setFontFeatureSettings("tnum");
            cell.setAutoSizeTextTypeUniformWithConfiguration(8, 11, 1, android.util.TypedValue.COMPLEX_UNIT_SP);
            LinearLayout.LayoutParams p = i == 2 ? ui.size(46, 16) : new LinearLayout.LayoutParams(0, ui.dp(16), 1);
            p.leftMargin = ui.dp(4);
            row.addView(cell, p);
            cells[i] = cell;
        }
        return row;
    }

    private void renderNetwork() {
        boolean isDirect = network.isDirect();
        boolean isRelay = network.isRelay();
        if (netSummaryMode != null) {
            netSummaryMode.setText(network.mode());
            netSummaryMode.setTextColor(isDirect ? ui.green : isRelay ? ui.warning : ui.ink);
            if (netModeCard != null) {
                GradientDrawable bg = ui.background(
                        isDirect ? ui.successSurface : isRelay ? ui.warningSurface : (ui.dark ? ui.control : 0xFFF3F4F7), 14);
                if (isDirect) bg.setStroke(ui.dp(1), ui.green);
                else if (isRelay) bg.setStroke(ui.dp(1), ui.warning);
                netModeCard.setBackground(bg);
            }
            if (netModeBadge != null) {
                String badge = network.transportBadge();
                if (badge.isEmpty()) {
                    netModeBadge.setVisibility(GONE);
                } else {
                    netModeBadge.setVisibility(VISIBLE);
                    netModeBadge.setText(badge);
                    netModeBadge.setTextColor(Color.WHITE);
                    netModeBadge.setBackground(ui.background(isDirect ? 0xFF248A3D : 0xFFB86200, 8));
                }
            }
            if (netModeDetail != null) {
                RemoteNetworkStatistics.Report rep = network.report;
                String detail = "";
                if (isDirect && rep != null && !rep.localEndpoint.isEmpty() && !rep.remoteEndpoint.isEmpty()) {
                    detail = rep.localEndpoint + " ↔ " + rep.remoteEndpoint;
                } else if (isRelay && rep != null && !rep.punchSummary().isEmpty()) {
                    detail = rep.punchSummary();
                } else if (rep != null && rep.srtp) {
                    detail = L10n.tr("SRTP 已启用");
                }
                netModeDetail.setText(detail);
                netModeDetail.setVisibility(detail.isEmpty() ? GONE : VISIBLE);
            }
            netSummaryRtt.setText(RemoteNetworkStatistics.latency(network.rtt));
            netSummaryFps.setText(network.fps + " FPS");
            if (netSummaryRes != null) netSummaryRes.setText(network.resolution());
        }
        if (trafficCells == null) return;
        String[] names = {L10n.tr("视频"), L10n.tr("音频"), L10n.tr("数据"), L10n.tr("合计")};
        for (int i = 0; i < 4; i++) {
            RemoteNetworkStatistics.Traffic traffic = network.report == null ? null : network.report.traffic[i];
            String in = RemoteNetworkStatistics.bitrate(traffic == null ? -1 : traffic.inbound);
            String out = RemoteNetworkStatistics.bitrate(traffic == null ? -1 : traffic.outbound);
            String loss = RemoteNetworkStatistics.loss(traffic == null ? Double.NaN : traffic.loss);
            trafficCells[i][0].setText(in);
            trafficCells[i][1].setText(out);
            trafficCells[i][2].setText(loss);
            trafficRows[i].setContentDescription(L10n.format("{0}，接收 {1}，发送 {2}，丢包率 {3}", names[i], in, out, loss));
        }
        boolean direct = network.isDirect() && network.report != null
                && !network.report.localEndpoint.isEmpty() && !network.report.remoteEndpoint.isEmpty();
        if (!direct) endpointsExpanded = false;
        View modeRow = (View) networkDetails[CONNECTION_MODE].getParent();
        modeRow.setClickable(direct);
        modeRow.setFocusable(direct);
        String mode = network.mode();
        if (direct) mode += endpointsExpanded ? "  ▾" : "  ▸";
        String targetFps = settings != null && settings.appliedRequestId >= 0 && settings.applied.frameRate > 0
                ? settings.applied.frameRate + " FPS" : "—";
        String[] values = {network.fps + " FPS", targetFps, network.resolution(),
                RemoteNetworkStatistics.latency(network.latency), RemoteNetworkStatistics.latency(network.rtt),
                mode, direct ? network.report.localEndpoint : "", direct ? network.report.remoteEndpoint : "",
                network.report == null ? "—" : network.report.srtp ? L10n.tr("SRTP 已启用") : L10n.tr("未启用"),
                "Android / " + BuildConfig.VERSION_NAME, network.host,
                network.captureMethod.isEmpty() ? "—" : network.captureMethod,
                network.remoteEncoder.isEmpty() ? "—" : network.remoteEncoder,
                network.localDecoder.isEmpty() ? "—" : network.localDecoder};
        for (int i = LOCAL_ENDPOINT; i <= REMOTE_ENDPOINT; i++) {
            ((View) networkDetails[i].getParent()).setVisibility(endpointsExpanded ? VISIBLE : GONE);
        }
        for (int i = 0; i < values.length; i++) {
            if (!android.text.TextUtils.equals(networkDetails[i].getText(), values[i])) {
                networkDetails[i].setText(values[i]);
            }
        }
        networkDetails[CONNECTION_MODE].setTextColor(isDirect ? ui.blue : isRelay ? ui.warning : ui.ink);
        networkDetails[ENCRYPTION].setTextColor(network.report != null && network.report.srtp ? ui.green : ui.secondary);
        encryptionLock.setVisibility(network.report != null && network.report.srtp ? VISIBLE : GONE);
        encryptionOpen.setVisibility(network.report != null && !network.report.srtp ? VISIBLE : GONE);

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
                        selected ? ui.accentSurface : (ui.dark ? 0xFF393C44 : 0xFFE6E8EE), 7));
                routeButtons[i].setTextColor(selected ? ui.blue : ui.ink);
            }
        }
    }

    private boolean isLandscapeLayout(int width, int height) {
        return width > height && width >= ui.dp(500);
    }

    private int panelWidth(int width, int height) {
        if (isLandscapeLayout(width, height)) return Math.max(1, Math.min(ui.dp(376), width - ui.dp(24)));
        return Math.max(1, Math.min(ui.dp(440), width - ui.dp(16)));
    }

    private int panelHeight(int width, int height) {
        if (remoteList != null) return Math.min(ui.dp(566), Math.max(1, height - ui.dp(16)));
        if (fileList != null) {
            int rows = Math.max(2, Math.min(6, fileList.getCount()));
            return Math.min(ui.dp((gameSession.isViewOnly() ? 104 : 162) + 70 * rows), Math.max(1, height - ui.dp(16)));
        }
        boolean shortViewport = width > height || height < ui.dp(520);
        int cap = shortViewport ? Math.max(1, height - ui.dp(16)) : Math.max(1, Math.round(height * 0.68f));
        if (menuScroll == null) return cap;
        int targetWidth = panelWidth(width, height);
        LinearLayout.LayoutParams scrollParams = (LinearLayout.LayoutParams) menuScroll.getLayoutParams();
        scrollParams.height = LayoutParams.WRAP_CONTENT;
        scrollParams.weight = 0;
        menu.forceLayout();
        menuScroll.forceLayout();
        menu.measure(MeasureSpec.makeMeasureSpec(targetWidth, MeasureSpec.EXACTLY),
                MeasureSpec.makeMeasureSpec(0, MeasureSpec.UNSPECIFIED));
        int contentHeight = menu.getMeasuredHeight();
        scrollParams.height = 0;
        scrollParams.weight = 1;
        menu.forceLayout();
        menuScroll.forceLayout();
        return Math.max(1, Math.min(contentHeight, cap));
    }

    private void positionMenu() {
        if (menu == null) return;
        int w = getWidth(), h = getHeight();
        int margin = ui.dp(8);
        float maxX = Math.max(margin, w - menu.getWidth() - margin);
        float maxY = Math.max(margin, h - menu.getHeight() - margin);
        if (isLandscapeLayout(w, h)) {
            float x = orbDockedLeft ? orb.getRight() + margin : orb.getLeft() - margin - menu.getWidth();
            menu.setX(bound(x, margin, maxX));
            menu.setY(bound((h - menu.getHeight()) / 2f, margin, maxY));
        } else {
            // Portrait: modern bottom sheet centered horizontally.
            float x = (w - menu.getWidth()) / 2f;
            float y = h - menu.getHeight() - ui.dp(10);
            menu.setX(bound(x, margin, maxX));
            menu.setY(bound(y, margin, maxY));
        }
    }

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
                menu == null && !orbPressed && !orbHovered && !hideOrbFullscreen) {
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

    boolean closeKeyboard() { return keyboard.close(); }
    void resetKeyboardContext() { keyboard.resetContext(); }
    void keyboardInsets(int height, boolean visible, int navigation) { keyboard.updateInsets(height, visible, navigation); }
    private void toggleKeyboard() { keyboard.bringToFront(); keyboard.toggle(); }

    @android.annotation.SuppressLint("ClickableViewAccessibility")
    private void drag(View handle, View target, Runnable tap) {
        if (tap != null) handle.setOnClickListener(v -> tap.run());
        final int orbDragThreshold = Math.max(ui.dp(10), ViewConfiguration.get(getContext()).getScaledTouchSlop());
        handle.setOnTouchListener(new View.OnTouchListener() {
            float startX, startY, originX, originY;
            boolean moved;
            int pointer = -1;

            private void updateDrag(MotionEvent event, int index) {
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
                    startX = rawX;
                    startY = rawY;
                }
                moved = true;
                positionPrivacyNotice();
            }

            @Override public boolean onTouch(View v, MotionEvent event) {
                switch (event.getActionMasked()) {
                    case MotionEvent.ACTION_DOWN -> {
                        if (target == orb) {
                            cancelMouseInput();
                            orbPressed = true;
                            updateOrbIdleTimer();
                            originX = orb.getLeft();
                            originY = orb.getTop();
                        }
                        pointer = event.getPointerId(0);
                        startX = event.getRawX();
                        startY = event.getRawY();
                        moved = false;
                    }
                    case MotionEvent.ACTION_MOVE -> {
                        int index = event.findPointerIndex(pointer);
                        if (index >= 0) updateDrag(event, index);
                    }
                    case MotionEvent.ACTION_POINTER_UP, MotionEvent.ACTION_UP -> {
                        if (event.getPointerId(event.getActionIndex()) == pointer) {
                            updateDrag(event, event.getActionIndex());
                            if (!moved && tap != null && (target != orb || orbPressed)) v.performClick();
                            if (target == orb) finishOrbTouch();
                            pointer = -1;
                        }
                    }
                    case MotionEvent.ACTION_CANCEL -> {
                        if (target == orb) finishOrbTouch();
                        pointer = -1;
                    }
                }
                return true;
            }
        });
    }

    void constrainPanels() {
        cancelMouseInput();
        layoutOrb();
        if (menu != null || keyboard.isOpen()) requestLayout();
        positionMouse();
    }

    @Override protected void onMeasure(int widthSpec, int heightSpec) {
        super.onMeasure(widthSpec, heightSpec);
        boolean resized = false;
        int availW = getMeasuredWidth(), availH = getMeasuredHeight();
        if (menu != null) {
            // Use this traversal's viewport, including rotation/inset changes, before drawing.
            ViewGroup.LayoutParams p = menu.getLayoutParams();
            int width = panelWidth(availW, availH);
            int height = panelHeight(availW, availH);
            // panelHeight may perform an unconstrained measurement of menu/menuScroll;
            // always re-measure with the final capped dimensions even when LayoutParams did not change.
            p.width = width;
            p.height = height;
            menu.forceLayout();
            if (menuScroll != null) menuScroll.forceLayout();
            resized = true;
        }
        if (keyboard.isOpen()) {
            ViewGroup.LayoutParams p = keyboard.getLayoutParams();
            int height = Math.min(keyboard.preferredHeight(), Math.max(1, availH - keyboard.bottomInset()));
            if (p.height != height) { p.height = height; resized = true; }
        }
        if (resized) super.onMeasure(widthSpec, heightSpec);
    }

    @Override protected void onLayout(boolean changed, int left, int top, int right, int bottom) {
        super.onLayout(changed, left, top, right, bottom);
        layoutOrb();
        if (menu != null) positionMenu();
        if (keyboard.isOpen()) {
            int kBottom = getHeight() - keyboard.bottomInset();
            keyboard.layout(0, Math.max(0, kBottom - keyboard.getMeasuredHeight()),
                    getWidth(), Math.max(keyboard.getMeasuredHeight(), kBottom));
        }
        int inset = keyboard.isOpen() ? getHeight() - keyboard.getTop() : 0;
        if (keyboardInsetChanged != null) keyboardInsetChanged.accept(inset);
        positionTopBanners();
        positionPrivacyNotice();
        positionMouse();
    }

    @Override protected void onAttachedToWindow() {
        super.onAttachedToWindow();
        getViewTreeObserver().addOnGlobalLayoutListener(legacyKeyboardLayout);
        updateOrbIdleTimer();
    }

    @Override protected void onDetachedFromWindow() {
        removeCallbacks(hideIdleOrb);
        removeCallbacks(hideGestureGuide);
        getViewTreeObserver().removeOnGlobalLayoutListener(legacyKeyboardLayout);
        super.onDetachedFromWindow();
    }

    @Override protected void onSizeChanged(int width, int height, int oldWidth, int oldHeight) {
        super.onSizeChanged(width, height, oldWidth, oldHeight);
        post(this::constrainPanels);
    }

    @Override public void onWindowFocusChanged(boolean hasWindowFocus) {
        super.onWindowFocusChanged(hasWindowFocus);
        updateOrbIdleTimer();
    }

    private static float bound(float value, float min, float max) {
        return Math.max(min, Math.min(max, value));
    }
}
