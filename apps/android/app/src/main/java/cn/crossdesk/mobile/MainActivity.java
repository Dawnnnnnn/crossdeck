package cn.crossdesk.mobile;

import android.app.Activity;
import android.app.AlertDialog;
import android.app.Dialog;
import android.app.UiModeManager;
import android.content.ActivityNotFoundException;
import android.content.BroadcastReceiver;
import android.content.ClipData;
import android.content.ClipboardManager;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.content.SharedPreferences;
import android.content.pm.ActivityInfo;
import android.content.res.ColorStateList;
import android.content.res.Configuration;
import android.graphics.Color;
import android.graphics.Rect;
import android.graphics.Typeface;
import android.graphics.drawable.GradientDrawable;
import android.graphics.drawable.InsetDrawable;
import android.hardware.input.InputManager;
import android.net.Uri;
import android.os.Build;
import android.os.Bundle;
import android.text.*;
import android.text.method.PasswordTransformationMethod;
import android.view.*;
import android.view.inputmethod.InputMethodManager;
import android.widget.*;
import org.json.JSONArray;
import org.json.JSONObject;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.LinkedHashSet;
import java.util.List;
import java.util.Set;
import cn.crossdesk.mobile.VirtualMousePreference.Mode;

import static cn.crossdesk.mobile.MobileUi.DANGER_FILL;

public final class MainActivity extends Activity implements NativeSession.Listener {
    private MobileUi ui;
    private PageHost pageHost;
    private AboutPages aboutPages;
    private AppUpdateChecker appUpdates;
    private AppUpdateInstaller appUpdateInstaller;
    private View settingsUpdateDot, aboutUpdateDot, settingsUpdateButton, aboutUpdateRow;
    private TextView aboutUpdateLabel, gamepadSettingsCount;
    private View settingsInlineUpdateDot;
    private TextView settingsUpdateVersionLabel, settingsInlineUpdateBadge, settingsUpdateAvailableLink,
            settingsUpdateStatusLabel, settingsCheckUpdateBtn, settingsDownloadUpdateBtn, settingsCancelDownloadBtn;
    private ProgressBar settingsUpdateProgress;
    private LinearLayout homeReconnectBanner;
    private TextView homeReconnectText;
    private boolean navigatingBack;
    private FrameLayout canvas, videoLayer, safeArea;
    private View buttonBar;
    // A per-app night override can mask system changes from onConfigurationChanged.
    private final BroadcastReceiver systemAppearance=new BroadcastReceiver() {
        @Override public void onReceive(Context context,Intent intent) { applySystemBars(); }
    };
    private LinearLayout root;
    private EditText remote;
    private boolean connectViewOnly;
    private TextView status, signalBadge, identitySummary;
    private AnnouncementInbox announcementInbox;
    private AnnouncementView announcementView;
    private TextView announcementBadge;
    private View announcementRefresh;
    private String announcementServer="";
    private static final String FIXED_PICTURE = "fixedPicture";
    private static final String AUTO_PICTURE_IN_PICTURE = "autoPictureInPicture";
    private static final String CUTOUT_FULLSCREEN = "cutoutFullScreen";
    private static final String CLIPBOARD_AUTO_SYNC = "clipboardAutoSync";
    private static final String RIGHT_CTRL_AS_WIN = "rightCtrlAsWin", ALT_CAPS_AS_ALT_TAB = "altCapsAsAltTab";
    private static final int MAX_SESSION_RECONNECT_ATTEMPTS = 5;
    private static final int[] SESSION_RECONNECT_BACKOFF_MS = {1000, 2000, 4000, 8000, 12000};
    private SharedPreferences preferences;
    private ThemeMode.Choice themeMode;
    private String settingsDeviceId;
    private boolean recreatingForTheme, skipThemeConsent;
    private RecentConnections history;
    private PortForwardRuleStore portForwardStore;
    private final RecentConnectionPresence recentPresence=new RecentConnectionPresence();
    private LinearLayout recentGrid, recentSearchBar, recentGroupPills;
    private HorizontalScrollView recentGroupScroll;
    private EditText recentSearchInput;
    private View recentSearchClear;
    private TextView recentCount, recentFilterButton;
    private LanDiscovery lanDiscovery;
    private List<LanDiscovery.Device> discoveredLanDevices = new ArrayList<>();
    private boolean lanDiscoveryScanning, lanNetworkAvailable;
    private LinearLayout lanSection, lanDeviceRow;
    private HorizontalScrollView lanDeviceScroll;
    private TextView lanStatusText;
    private View lanRefreshButton;
    private String recentFilter, recentFilterServer, recentSearchQuery = "";
    private int recentColumns=2;
    private final Runnable presenceTick=new Runnable(){public void run(){
        if(!recentPresence.isConnected())return;
        recentPresence.maintain(android.os.SystemClock.elapsedRealtime());
        mainHandler.postDelayed(this,1000);
    }};
    private RemotePreviewStore previews;
    private RemotePreviewStore.Capture previewCapture;
    private boolean previewCopying,updatingPreviewSwitch;
    private int previewAttempts;
    private Switch previewSwitch;
    private TextView clearPreviewsButton,previewCleanupError;
    private AlertDialog previewDialog;
    private Dialog clipboardDialog;
    private final java.util.List<Runnable> previewCards=new java.util.ArrayList<>();
    private final Runnable previewChanged=this::renderPreviews;
    private NativeSession session, signaling;
    private final CrossDeskApplication.NetworkListener networkListener = this::onNetworkChanged;
    private void onNetworkChanged(boolean hasActiveNetwork) {
        if (!foreground || !hasNetworkConsent()) return;
        if (signaling != null && !signaling.isClosed()) signaling.onNetworkChanged(hasActiveNetwork);
        if (session != null && session != signaling && !session.isClosed()) {
            session.onNetworkChanged(hasActiveNetwork);
        }
        if ("home".equals(page) && resumed && session == null && lanDiscovery != null) {
            if (hasActiveNetwork) lanDiscovery.refresh(recentLanEndpoints());
            else lanDiscovery.stop();
        }
    }
    private void verifySignaling() {
        if ((signaling == null && session == null) || !hasNetworkConsent()) return;
        boolean canResume = foreground && resumed && !isInPictureInPictureMode() &&
                getSystemService(android.net.ConnectivityManager.class).getActiveNetwork() != null;
        if (signaling != null) signaling.verifySignaling(canResume);
        if (session != null && session != signaling) session.verifySignaling(canResume);
    }
    private void markSignalingBackgrounded() {
        if (signaling != null) signaling.markBackgrounded();
        if (session != null && session != signaling) session.markBackgrounded();
    }
    private String signalingServer="", localIdentity="", signalError="";
    private int signalState=-1;
    private boolean foreground, resumed;
    private boolean keyboardCaptureRequested;
    private boolean pictureInPictureUi;
    private boolean enteredPictureInPicture;
    private BackgroundSession backgroundSession;
    private int videoWidth,videoHeight;
    private final RemotePictureInPicture pictureInPicture=new RemotePictureInPicture();
    private RemoteVideoView video;
    private SessionControls controls;
    private Dialog passwordDialog, progressDialog, privacyDialog, portForwardDialog;
    private PortForwardView portForwardView;
    private StandaloneFileTransferView standaloneFilesView;
    private AlertDialog disconnectDialog;
    private AlertDialog displayDialog;
    private TextView disconnectMessage, lockAction, disconnectAction, cancelDisconnect;
    private AlertDialog connectionDialog;
    private String pendingConnectionMessage="";
    private AlertDialog remoteUpdateDialog, remoteUpdateConfirmDialog;
    private AlertDialog privacyUnlockDialog, windowsUnlockDialog;
    private AlertDialog extendedDisplayConfigDialog, extendedDisplayAlertDialog;
    private HomeRemoteUpdateController homeRemoteUpdate;
    private RemoteExtendedDisplay.Config extendedDisplayConfig;
    private String extendedDisplayConfigHostKey = "";
    private RemoteExtendedDisplay.Status extendedDisplayStatus;
    private ExtendedDisplayOverlayView extendedDisplayOverlay;
    private long extendedDisplayRequestSeq;
    private boolean extendedDisplayStartSent, extendedDisplayStopping, extendedDisplayInstallPending;
    private Runnable extendedDisplayStopTimeout;
    private RemoteVersionCheck remoteVersionCheck;
    private RemoteDisplayDpi displayDpi = new RemoteDisplayDpi();
    private Runnable displayDpiTimeout;
    private RemoteAutoMatchResolution autoMatchResolution = new RemoteAutoMatchResolution();
    private Runnable autoMatchResolutionTimeout;
    private RemoteHostUpdater hostUpdater = new RemoteHostUpdater();
    private final RemoteHostUpdater.ReconnectTracker remoteUpdateReconnect = new RemoteHostUpdater.ReconnectTracker();
    private String remoteUpdateCompletedRemoteId = "";
    private String remoteUpdateCompletedMessage = "";
    private long remoteUpdateCompletedUntilMs;
    private char[] activeSessionSecret;
    private boolean activeSessionSavedCredential;
    private int diagnosticsExportRequest = -1;
    private final Runnable remoteUpdateReconnectTick = new Runnable() {
        @Override public void run() {
            tickRemoteUpdateReconnect();
        }
    };
    private String host, connectedRemote="", hostPlatform="", remoteClipboard="", pendingPassword="", page="home";
    private int port,selectedDisplay;
    private JSONArray displays=new JSONArray();
    private boolean muted,ready,rememberPassword;
    private boolean remoteServiceAvailable;
    private boolean physicalMouseConnected, physicalKeyboardConnected;
    private boolean workstationActive, workstationAutoSwitchedMode, savedRelativeBeforeWorkstation;
    private boolean userInitiatedDisconnect, sessionAutoReconnectActive;
    private int sessionReconnectAttempt;
    private String reconnectTargetId = "", reconnectExpectedKey = "";
    private boolean reconnectViewOnly, reconnectRememberPassword, reconnectSavedCredential;
    private String lastFailedRemote = "";
    private boolean lastFailedViewOnly, lastFailedTunnelOnly, lastFailedFileOnly, lastFailedExtDisplayOnly;
    private final Runnable sessionReconnectRunnable = this::performSessionReconnectAttempt;
    private final Runnable autoMatchRotationDebounce = () -> {
        if (ready && session != null && !session.isClosed() && !session.isViewOnly()
                && !session.isNoScreenOnly() && !session.isExtendedDisplayOnly()
                && autoMatchResolution.supported && autoMatchResolution.enabled) {
            sendAutoMatchResolution(true);
        }
    };
    private final RemoteVideoView.Session videoSessionAdapter = new RemoteVideoView.Session() {
        @Override public boolean supportsNativeTouch() { return session != null && session.supportsNativeTouch(); }
        @Override public boolean supportsNativePen() { return session != null && session.supportsNativePen(); }
        @Override public void pen(float[] point) { if (session != null) session.touch(point, true); }
        @Override public boolean supportsRelativeMouse() { return session != null && session.supportsRelativeMouse(); }
        @Override public RemoteMouseInput.WheelBackend wheelBackend() {
            return session != null ? session.wheelBackend() : RemoteMouseInput.WheelBackend.DEFAULT;
        }
        @Override public void pointer(float x, float y, int flag, int wheel) { if (session != null) session.pointer(x, y, flag, wheel, false); }
        @Override public void releaseCompatibilityClick(float x, float y) { if (session != null) session.pointer(x, y, 2, 0, true); }
        @Override public void pointerRelative(int flag, float dx, float dy, int wheel) { if (session != null) session.pointerRelative(flag, dx, dy, wheel); }
        @Override public void surface(Surface surface) { if (session != null) session.surface(surface); }
        @Override public void surfaceDestroyedSync() { if (session != null) session.surfaceDestroyedSync(); }
        @Override public void touch(float[] points) { if (session != null) session.touch(points, false); }
        @Override public boolean isViewOnly() { return session == null || session.isViewOnly(); }
    };
    private NativeSession documentSession;
    private java.io.File documentToSave;
    // 每次选择使用独立请求号，防止旧会话的迟到结果覆盖当前正在选择的文件。
    private int documentRequest,nextDocumentRequest=1000;
    private final Runnable documentTimeout=()->{if(documentSession!=null&&!foreground)end(L10n.tr("文件选择已超时，会话已结束"));};
    private RemoteVideoSettings videoSettings=new RemoteVideoSettings(1);
    private final RemotePrivacyScreen.ReconnectRestoreTracker privacyRestoreTracker =
            new RemotePrivacyScreen.ReconnectRestoreTracker();
    private SharedPreferences sessionDefaults;
    private final android.os.Handler mainHandler=new android.os.Handler(android.os.Looper.getMainLooper());
    private Runnable videoSettingsTimeout;
    private RemoteDisplayResolutions displayResolutions=new RemoteDisplayResolutions();
    private Runnable displayResolutionTimeout;
    private String keyboardProfile = "";
    private final java.util.Set<Integer> mappedShortcuts = new java.util.HashSet<>();
    private final java.util.Set<Integer> mappedKeys = new java.util.HashSet<>();

    private String mappingKey(boolean device) {
        return "keyboardMapping/" + hostPlatform + (device ? "/" + serverKey() + "/" + connectedRemote : "");
    }

    private void loadKeyboardMapping() {
        String profile = preferences.getString(mappingKey(true), preferences.getString(mappingKey(false), ""));
        if (profile.equals(keyboardProfile)) return;
        releaseKeys();
        keyboardProfile = profile;
        mappedKeys.clear();
        mappedShortcuts.clear();
        if (profile.isEmpty()) return;
        JSONObject model = KeyboardMappingDialog.model(profile, false, false, "", -1, -1);
        JSONArray keys = model.optJSONArray("typing"), shortcuts = model.optJSONArray("shortcuts");
        if (keys != null) for (int n=0; n<keys.length(); ++n) mappedKeys.add(keys.optInt(n));
        if (shortcuts != null) for (int n=0; n<shortcuts.length(); ++n) mappedShortcuts.add(shortcuts.optInt(n));
    }

    private boolean mappingEnabled() {
        return !keyboardProfile.isEmpty()
                && ((controls != null && !controls.gameModeActive()) || extendedDisplayOverlay != null);
    }

    private final RemotePhysicalKeyboard physicalKeyboard = new RemotePhysicalKeyboard((code, down) -> {
        if (session != null) session.key(code, down, mappingEnabled() ? keyboardProfile : "",
                controls != null && controls.swapMacCtrlCmd());
    }, this::sendText);
    private PhysicalGamepadBridge physicalGamepad;
    private final InputManager.InputDeviceListener inputDevices = new InputManager.InputDeviceListener() {
        @Override public void onInputDeviceAdded(int id) {
            updateExternalPeripherals(true);
        }
        @Override public void onInputDeviceChanged(int id) {
            physicalKeyboard.releaseDevice(id);
            updateExternalPeripherals(false);
        }
        @Override public void onInputDeviceRemoved(int id) {
            physicalKeyboard.releaseDevice(id);
            if (video != null) video.inputDeviceRemoved(id);
            updateExternalPeripherals(true);
        }
    };
    private boolean hasConnectedPhysicalMouse() {
        InputManager im = getSystemService(InputManager.class);
        if (im == null) return false;
        for (int id : im.getInputDeviceIds()) {
            InputDevice dev = im.getInputDevice(id);
            if (dev == null || dev.isVirtual()) continue;
            int sources = dev.getSources();
            if ((sources & InputDevice.SOURCE_MOUSE) == InputDevice.SOURCE_MOUSE
                    || (sources & InputDevice.SOURCE_MOUSE_RELATIVE) == InputDevice.SOURCE_MOUSE_RELATIVE) {
                return true;
            }
        }
        return false;
    }
    private boolean hasConnectedPhysicalKeyboard() {
        InputManager im = getSystemService(InputManager.class);
        if (im == null) return false;
        for (int id : im.getInputDeviceIds()) {
            InputDevice dev = im.getInputDevice(id);
            if (dev == null || dev.isVirtual()) continue;
            if ((dev.getSources() & InputDevice.SOURCE_KEYBOARD) == InputDevice.SOURCE_KEYBOARD
                    && dev.getKeyboardType() == InputDevice.KEYBOARD_TYPE_ALPHABETIC) {
                return true;
            }
        }
        return false;
    }
    private void updateExternalPeripherals(boolean allowToast) {
        boolean mouseNow = hasConnectedPhysicalMouse();
        boolean keyboardNow = hasConnectedPhysicalKeyboard();
        boolean mouseAdded = mouseNow && !physicalMouseConnected;
        boolean keyboardAdded = keyboardNow && !physicalKeyboardConnected;
        physicalMouseConnected = mouseNow;
        physicalKeyboardConnected = keyboardNow;
        if (controls != null) controls.setExternalPeripherals(mouseNow, keyboardNow);

        boolean activeDesktopSession = ready && "session".equals(page) && session != null
                && !session.isViewOnly() && video != null && controls != null;
        if (!activeDesktopSession) return;

        boolean anyPeripheral = mouseNow || keyboardNow;
        if (!workstationActive && anyPeripheral) {
            workstationActive = true;
            savedRelativeBeforeWorkstation = sessionDefaults.getBoolean("relativeMouse", true);
            if (!savedRelativeBeforeWorkstation) {
                video.setRelative(true);
                controls.setRelative(true);
                workstationAutoSwitchedMode = true;
            } else {
                workstationAutoSwitchedMode = false;
            }
            if (allowToast) {
                if (mouseNow && keyboardNow) {
                    toast(L10n.tr("已连接外接键鼠，已自动切换指针模式并隐藏虚拟鼠标"));
                } else if (mouseNow) {
                    toast(L10n.tr("已连接外接鼠标，已自动切换指针模式并隐藏虚拟鼠标"));
                } else {
                    toast(L10n.tr("已连接外接键盘，已自动切换指针模式并隐藏虚拟鼠标"));
                }
            }
        } else if (workstationActive && anyPeripheral) {
            if (allowToast && (mouseAdded || keyboardAdded) && mouseNow && keyboardNow) {
                toast(L10n.tr("已连接外接键鼠，已自动切换指针模式并隐藏虚拟鼠标"));
            }
        } else if (workstationActive) {
            workstationActive = false;
            if (workstationAutoSwitchedMode) {
                video.setRelative(savedRelativeBeforeWorkstation);
                controls.setRelative(savedRelativeBeforeWorkstation);
                workstationAutoSwitchedMode = false;
            }
            if (allowToast) {
                toast(L10n.tr("外接键鼠已断开，已恢复原触控布局"));
            }
        }
    }
    private boolean isCutoutFullScreen() {
        return preferences == null || preferences.getBoolean(CUTOUT_FULLSCREEN, true);
    }
    private Runnable backAction;

    @Override public void onCreate(Bundle state){
        preferences=getSharedPreferences("settings",MODE_PRIVATE);
        themeMode=ThemeMode.read(preferences);
        ThemeMode.applyToSystem(this,themeMode);
        setTheme(themeMode.isDark(getResources().getConfiguration())?R.style.AppThemeDark:R.style.AppThemeLight);
        super.onCreate(state);
        // Configure edge-to-edge before installing the decor, including on recreation.
        if (Build.VERSION.SDK_INT>=35) getWindow().setDecorFitsSystemWindows(false);
        connectViewOnly = state != null && state.getBoolean("connectViewOnly");
        getSystemService(InputManager.class).registerInputDeviceListener(inputDevices, null);
        physicalGamepad = new PhysicalGamepadBridge(this, preferences,
                (slot, connectedState, sequence, buttons, lx, ly, rx, ry, lt, rt, reliable) -> {
                    if (session != null) {
                        session.gamepadState(slot, connectedState, sequence, buttons,
                                lx, ly, rx, ry, lt, rt, reliable);
                    }
                },
                this::acceptsRemoteGamepad);
        physicalGamepad.setConnectionListener((count, addedName, removedName) -> {
            if (controls != null) controls.refreshGamepadStatus();
            refreshSettingsGamepadCount();
            if (!foreground || !resumed) return;
            boolean inControlSession = "session".equals(page) && session != null && !session.isViewOnly();
            if (addedName != null) {
                if (inControlSession) {
                    toast(addedName.isEmpty()
                            ? L10n.tr("已连接游戏手柄，已在控制中心启用手柄状态")
                            : L10n.format("已连接游戏手柄：{0}，已在控制中心启用手柄状态", addedName));
                } else {
                    toast(addedName.isEmpty()
                            ? L10n.tr("已连接游戏手柄")
                            : L10n.format("已连接游戏手柄：{0}", addedName));
                }
            } else if (removedName != null && inControlSession) {
                toast(removedName.isEmpty()
                        ? L10n.tr("游戏手柄已断开")
                        : L10n.format("游戏手柄已断开：{0}", removedName));
            }
        });
        physicalGamepad.start();
        lanDiscovery = new LanDiscovery(this, (devices, scanning, available) -> {
            discoveredLanDevices = devices;
            lanDiscoveryScanning = scanning;
            lanNetworkAvailable = available;
            renderLanDevices();
        });
        CrossDeskApplication.addNetworkListener(networkListener);
        ui=new MobileUi(this);history=new RecentConnections(this);portForwardStore=new PortForwardRuleStore(this);
        homeRemoteUpdate = new HomeRemoteUpdateController(this, ui, new HomeRemoteUpdateController.Host() {
            @Override public NativeSession currentSession() { return session; }
            @Override public String currentConnectedRemote() { return connectedRemote; }
            @Override public String serverKey() { return MainActivity.this.serverKey(); }
            @Override public RemoteHostUpdater hostUpdater() { return hostUpdater; }
            @Override public RemoteVersionCheck versionCheck() { return remoteVersionCheck; }
            @Override public RemoteHostUpdater.ReconnectTracker reconnectTracker() { return remoteUpdateReconnect; }
            @Override public void startHeadlessRemoteUpdateSession(String remoteId) {
                promptConnection(remoteId, false, false, false, true, false);
            }
            @Override public void closeTemporaryRemoteUpdateSession(boolean preserveReconnect) {
                if (session != null && session.isRemoteUpdateOnly()) {
                    endInternal("", preserveReconnect);
                }
            }
            @Override public void promoteRemoteUpdateToDesktop() {
                promoteNoScreenToDesktop();
            }
            @Override public void cancelHomeReconnect() {
                cancelRemoteUpdateReconnect();
            }
            @Override public void toast(String message) {
                MainActivity.this.toast(message);
            }
        });
        pageHost=new PageHost(ui);setContentView(pageHost);
        if (Build.VERSION.SDK_INT>=35) {
            // The decor reads the theme's contrast policy during setContentView.
            getWindow().setNavigationBarContrastEnforced(false);
            registerReceiver(systemAppearance,new IntentFilter(Intent.ACTION_CONFIGURATION_CHANGED),RECEIVER_NOT_EXPORTED);
        }
        // Session menus, editors and view-only mode can change within the
        // same window. Observe the activity tree once across reconnections.
        if (Build.VERSION.SDK_INT >= 36 && Build.VERSION.SDK_INT_FULL >= Build.VERSION_CODES_FULL.BAKLAVA_1) {
            pageHost.getViewTreeObserver().addOnGlobalLayoutListener(this::syncKeyboardCapture);
            pageHost.getViewTreeObserver().addOnGlobalFocusChangeListener((old, next) -> syncKeyboardCapture());
        }
        host=preferences.getString("host","api.crossdesk.cn");port=preferences.getInt("port",9099);
        physicalKeyboard.setRightCtrlAsWin(preferences.getBoolean(RIGHT_CTRL_AS_WIN, false));
        physicalKeyboard.setAltCapsAsAltTab(preferences.getBoolean(ALT_CAPS_AS_ALT_TAB, false));
        recentPresence.sender=ids->{if(signaling!=null&&!signaling.isClosed())signaling.presenceRequest(ids);};
        recentPresence.changed=this::renderRecentConnections;
        sessionDefaults = preferences;
        remoteVersionCheck=new RemoteVersionCheck(this::showRemoteUpdate);
        remoteVersionCheck.setOnCompleted(() -> {
            if (homeRemoteUpdate != null) homeRemoteUpdate.onVersionCheckCompleted();
        });
        appUpdates=new AppUpdateChecker(applicationVersion(),this::renderAppUpdates);
        appUpdateInstaller=new AppUpdateInstaller(this,this::renderAppUpdates);
        previews=RemotePreviewStore.get(this);previews.addListener(previewChanged);previews.enforceConsent();
        if (getLastNonConfigurationInstance() instanceof AnnouncementInbox inbox
                && state != null && serverKey().equals(state.getString("themeServer"))) {
            announcementInbox=inbox;
            announcementServer=serverKey();
        } else {
            announcementInbox=new AnnouncementInbox(new java.io.File(getNoBackupFilesDir(),"AnnouncementReads"));
        }
        announcementInbox.sender=(request,id)->{if(signaling!=null&&!signaling.isClosed())signaling.announcementRequest(request,id);else announcementInbox.failed(id);};
        announcementInbox.changed=this::renderAnnouncements;
        restoreThemePage(state);
    }
    // Keep the in-memory catalog across a theme change, including paged and offline items.
    // close() detaches the old activity's callbacks before the new one binds them.
    @Override public Object onRetainNonConfigurationInstance() {
        return recreatingForTheme ? announcementInbox : null;
    }
    private void restoreThemePage(Bundle state) {
        if (state == null || !state.containsKey("themePage")) { home(""); return; }
        skipThemeConsent=state.getBoolean("skipThemeConsent");
        updateHomeOrientation();
        recentFilter=state.getString("themeRecentFilter");
        recentFilterServer=state.getString("themeServer");
        String savedPage=state.getString("themePage", "home");
        switch (savedPage) {
            case "settings" -> settings();
            case "advanced-settings" -> advancedSettings(state.getBoolean("serverExpanded"));
            case "device-settings" -> {
                JSONObject device=serverKey().equals(state.getString("themeServer"))
                        ? history.find(serverKey(),state.getString("themeDevice","")) : null;
                if (device!=null) deviceSettings(device);
                else home("");
            }
            case "privacy" -> privacyPage();
            case "privacy-policy" -> privacyPolicyPage();
            case "announcements" -> announcements();
            case "announcement-detail" -> {
                AnnouncementInbox.Item item=announcementInbox.find(state.getLong("themeAnnouncement"),
                        state.getLong("themeRevision"));
                if (item!=null) announcementDetail(item);
                else announcements();
            }
            case "home", "session", "port-forward", "files" -> {
                home(state.getString("themeConnectionMessage", ""));
                if (state.containsKey("themeRemoteInput")) remote.setText(state.getString("themeRemoteInput"));
            }
            default -> aboutPages().restore(savedPage);
        }
    }
    private boolean themeChanged() {
        return themeMode.isDark(getResources().getConfiguration())!=ui.dark;
    }
    private void recreateForTheme() {
        if (recreatingForTheme || isFinishing()) return;
        recreatingForTheme=true;
        pageHost.finish();
        skipThemeConsent=foreground&&(privacyDialog==null||!privacyDialog.isShowing());
        recreate();
    }
    @Override protected void onSaveInstanceState(Bundle state) {
        super.onSaveInstanceState(state);
        state.putBoolean("connectViewOnly", connectViewOnly);
        if (!recreatingForTheme) return;
        state.putString("themePage",page);
        state.putString("themeServer",serverKey());
        state.putString("themeRecentFilter",recentFilter);
        if ("device-settings".equals(page)) state.putString("themeDevice",settingsDeviceId);
        if ("settings".equals(page) || "advanced-settings".equals(page)) {
            View serverFields = root != null ? root.findViewById(R.id.server_fields) : null;
            state.putBoolean("serverExpanded", serverFields != null && serverFields.getVisibility() == View.VISIBLE);
        }
        if ("announcement-detail".equals(page)) {
            state.putLong("themeAnnouncement",announcementView.id);
            state.putLong("themeRevision",announcementView.revision);
        }
        state.putBoolean("skipThemeConsent",skipThemeConsent);
        state.putString("themeConnectionMessage",pendingConnectionMessage);
        if ("home".equals(page) && remote!=null) state.putString("themeRemoteInput",remote.getText().toString());
    }
    private int dp(float value){return ui.dp(value);}
    private LinearLayout column(){return ui.column();}
    private LinearLayout row(){return ui.row();}
    private TextView text(String title,int size,boolean bold){return ui.text(title,size,bold);}
    private String serverKey(){return host+":"+port;}
    private void toast(String value){Toast.makeText(this,value,Toast.LENGTH_SHORT).show();}
    private void hideKeyboard(){((InputMethodManager)getSystemService(INPUT_METHOD_SERVICE)).hideSoftInputFromWindow(root.getWindowToken(),0);root.clearFocus();}
    // Legacy inset handling also includes the IME on non-session pages. The
    // per-page decor-fitting call below is restricted to Android 11–14.
    @SuppressWarnings("deprecation")
    private void installRoot(String nextPage,boolean sessionPage){
        PageHost.Motion motion=PageHost.Motion.NONE;
        if(canvas!=null&&foreground&&!page.equals(nextPage)){
            if(nextPage.equals("session"))motion=PageHost.Motion.SESSION_IN;
            else if(page.equals("session"))motion=PageHost.Motion.SESSION_OUT;
            else motion=navigatingBack||nextPage.equals("home")?PageHost.Motion.POP:PageHost.Motion.PUSH;
        }
        if(root!=null)hideKeyboard();
        boolean wasUpdatePage = page.equals("about") || page.equals("settings");
        boolean nextUpdatePage = nextPage.equals("about") || nextPage.equals("settings");
        page=nextPage;
        if(wasUpdatePage && !nextUpdatePage)appUpdateInstaller.stop();
        syncKeyboardCapture();
        // Remote controls own the IME inset. Android 11–14 otherwise also resize
        // the content, unlike Android 15's enforced edge-to-edge layout.
        if(Build.VERSION.SDK_INT>=30&&Build.VERSION.SDK_INT<35)getWindow().setDecorFitsSystemWindows(!sessionPage);
        signalBadge=null;identitySummary=null;announcementBadge=null;announcementView=null;announcementRefresh=null;
        settingsUpdateDot=null;aboutUpdateDot=null;settingsUpdateButton=null;aboutUpdateRow=null;aboutUpdateLabel=null;
        settingsInlineUpdateDot=null;settingsUpdateVersionLabel=null;settingsInlineUpdateBadge=null;
        settingsUpdateAvailableLink=null;settingsUpdateStatusLabel=null;settingsCheckUpdateBtn=null;
        settingsDownloadUpdateBtn=null;settingsCancelDownloadBtn=null;settingsUpdateProgress=null;
        gamepadSettingsCount=null;homeReconnectBanner=null;homeReconnectText=null;
        previewSwitch=null;clearPreviewsButton=null;previewCleanupError=null;previewCards.clear();
        recentGrid=null;recentSearchBar=null;recentSearchInput=null;recentSearchClear=null;recentGroupPills=null;recentGroupScroll=null;
        lanSection=null;lanDeviceRow=null;lanDeviceScroll=null;lanStatusText=null;lanRefreshButton=null;
        if(!"port-forward".equals(nextPage)&&portForwardDialog==null)portForwardView=null;
        if(!"files".equals(nextPage)&&standaloneFilesView!=null){standaloneFilesView.close();standaloneFilesView=null;}
        if(!"session".equals(nextPage)&&extendedDisplayOverlay!=null){extendedDisplayOverlay.release();extendedDisplayOverlay=null;}
        canvas=new FrameLayout(this);canvas.setBackgroundColor(sessionPage?Color.BLACK:ui.background);
        videoLayer=sessionPage?new FrameLayout(this):null;
        if(videoLayer!=null)canvas.addView(videoLayer,new FrameLayout.LayoutParams(-1,-1));
        safeArea=new FrameLayout(this);canvas.addView(safeArea,new FrameLayout.LayoutParams(-1,-1));
        root=ui.pageColumn(sessionPage?0:nextPage.equals("home")?1200:720);
        safeArea.addView(root,new FrameLayout.LayoutParams(-1,-1,Gravity.TOP|Gravity.CENTER_HORIZONTAL));
        buttonBar=null;
        if (Build.VERSION.SDK_INT>=35 && !sessionPage) {
            buttonBar=new View(this);
            canvas.addView(buttonBar,new FrameLayout.LayoutParams(0,0));
        }
        safeArea.setOnApplyWindowInsetsListener((view,insets)->{
            if (view==safeArea) layoutButtonBar(insets);
            if(sessionPage&&(pictureInPictureUi||isInPictureInPictureMode())){
                view.setPadding(0,0,0,0);
                if(videoLayer!=null)videoLayer.setPadding(0,0,0,0);
                return insets;
            }
            if(sessionPage&&Build.VERSION.SDK_INT>=30){
                android.graphics.Insets cutout=insets.getInsets(WindowInsets.Type.displayCutout());
                android.graphics.Insets bars=insets.getInsets(WindowInsets.Type.systemBars()|WindowInsets.Type.displayCutout());
                view.setPadding(bars.left,bars.top,bars.right,bars.bottom);
                if(videoLayer!=null){
                    if(isCutoutFullScreen())videoLayer.setPadding(0,0,0,0);
                    else videoLayer.setPadding(cutout.left,cutout.top,cutout.right,cutout.bottom);
                }
                updateSessionKeyboardInsets(view,insets,bars.bottom);
            }else if(sessionPage&&Build.VERSION.SDK_INT>=28){
                DisplayCutout dc=insets.getDisplayCutout();
                int cl=dc!=null?dc.getSafeInsetLeft():0;
                int ct=dc!=null?dc.getSafeInsetTop():0;
                int cr=dc!=null?dc.getSafeInsetRight():0;
                int cb=dc!=null?dc.getSafeInsetBottom():0;
                view.setPadding(Math.max(insets.getSystemWindowInsetLeft(),cl),
                        Math.max(insets.getSystemWindowInsetTop(),ct),
                        Math.max(insets.getSystemWindowInsetRight(),cr),
                        Math.max(insets.getSystemWindowInsetBottom(),cb));
                if(videoLayer!=null){
                    if(isCutoutFullScreen())videoLayer.setPadding(0,0,0,0);
                    else videoLayer.setPadding(cl,ct,cr,cb);
                }
            }else{
                view.setPadding(insets.getSystemWindowInsetLeft(),insets.getSystemWindowInsetTop(),insets.getSystemWindowInsetRight(),insets.getSystemWindowInsetBottom());
                if(videoLayer!=null)videoLayer.setPadding(0,0,0,0);
            }
            return insets;
        });
        if(sessionPage)observeSessionImeAnimation(safeArea);
        root.setFocusableInTouchMode(true);pageHost.show(canvas,motion);
        applySystemBars();
        syncLanDiscovery();
    }
    // Some Android 15 taskbars tint the three buttons with the system palette even
    // when the app requests another appearance. Leave gesture insets transparent.
    private void layoutButtonBar(WindowInsets insets) {
        if (Build.VERSION.SDK_INT<35 || buttonBar==null) return;
        android.graphics.Insets buttons=android.graphics.Insets.min(
                insets.getInsets(WindowInsets.Type.navigationBars()),
                insets.getInsets(WindowInsets.Type.tappableElement()));
        int side=Math.max(buttons.left,buttons.right);
        int width=side>0?side:FrameLayout.LayoutParams.MATCH_PARENT;
        int height=side>0?FrameLayout.LayoutParams.MATCH_PARENT:buttons.bottom;
        int gravity=side==0?Gravity.BOTTOM:buttons.left>0?Gravity.LEFT:Gravity.RIGHT;
        FrameLayout.LayoutParams params=(FrameLayout.LayoutParams)buttonBar.getLayoutParams();
        if (params.width==width && params.height==height && params.gravity==gravity) return;
        buttonBar.setLayoutParams(new FrameLayout.LayoutParams(width,height,gravity));
        applySystemBars();
    }

    private void updateSessionKeyboardInsets(View view,WindowInsets insets,int navigationBottom){
        if(android.os.Build.VERSION.SDK_INT<30||view!=safeArea||controls==null||pictureInPictureUi||isInPictureInPictureMode())return;
        int ime=WindowInsets.Type.ime();
        controls.keyboardInsets(Math.max(0,insets.getInsets(ime).bottom-navigationBottom),insets.isVisible(ime),navigationBottom);
    }
    private void observeSessionImeAnimation(View view){
        if(android.os.Build.VERSION.SDK_INT<30)return;
        view.setWindowInsetsAnimationCallback(new WindowInsetsAnimation.Callback(WindowInsetsAnimation.Callback.DISPATCH_MODE_CONTINUE_ON_SUBTREE){
            @Override public WindowInsets onProgress(WindowInsets insets,List<WindowInsetsAnimation> running){return insets;}
            @Override public void onEnd(WindowInsetsAnimation animation){
                if((animation.getTypeMask()&WindowInsets.Type.ime())==0||view!=safeArea||
                        controls==null||pictureInPictureUi||isInPictureInPictureMode())return;
                // Pick up a missed child dispatch now and refresh the root's cached insets next layout.
                view.requestApplyInsets();
                WindowInsets insets=view.getRootWindowInsets();
                if(insets!=null)updateSessionKeyboardInsets(view,insets,insets.getInsets(
                        WindowInsets.Type.systemBars()|WindowInsets.Type.displayCutout()).bottom);
            }
        });
    }
    // Android 8–10 require system UI flags instead of WindowInsetsController.
    @SuppressWarnings("deprecation")
    private void applySystemBars() {
        boolean sessionPage = "session".equals(page);
        boolean immersive = sessionPage && !isInMultiWindowMode();
        boolean lightBars = !sessionPage && !ui.dark;
        if (Build.VERSION.SDK_INT >= 28) {
            WindowManager.LayoutParams lp = getWindow().getAttributes();
            int cutoutMode = (sessionPage && isCutoutFullScreen())
                    ? WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_SHORT_EDGES
                    : WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_DEFAULT;
            if (lp.layoutInDisplayCutoutMode != cutoutMode) {
                lp.layoutInDisplayCutoutMode = cutoutMode;
                getWindow().setAttributes(lp);
            }
        }
        if (Build.VERSION.SDK_INT < 35) {
            int color = sessionPage ? Color.BLACK : ui.background;
            getWindow().setStatusBarColor(color);
            getWindow().setNavigationBarColor(color);
        }
        if (video != null) {
            video.setSessionGestureExclusion(immersive && !isInPictureInPictureMode());
        }
        if (android.os.Build.VERSION.SDK_INT >= 30) {
            WindowInsetsController controller = getWindow().getInsetsController();
            if (controller == null) return;
            int light = WindowInsetsController.APPEARANCE_LIGHT_STATUS_BARS
                    | WindowInsetsController.APPEARANCE_LIGHT_NAVIGATION_BARS;
            boolean lightNavigation=lightBars;
            if (buttonBar!=null && buttonBar.getLayoutParams().height!=0) {
                lightNavigation=switch(getSystemService(UiModeManager.class).getNightMode()) {
                    case UiModeManager.MODE_NIGHT_YES -> false;
                    case UiModeManager.MODE_NIGHT_NO -> true;
                    default -> lightBars;
                };
                buttonBar.setBackgroundColor(getColor(lightNavigation?R.color.app_background_light:R.color.app_background_dark));
            }
            int appearance=(lightBars?WindowInsetsController.APPEARANCE_LIGHT_STATUS_BARS:0)
                    | (lightNavigation?WindowInsetsController.APPEARANCE_LIGHT_NAVIGATION_BARS:0);
            controller.setSystemBarsAppearance(appearance,light);
            int bars = WindowInsets.Type.statusBars() | WindowInsets.Type.navigationBars();
            if (immersive) {
                controller.setSystemBarsBehavior(WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE);
                controller.hide(bars);
            } else {
                controller.show(bars);
            }
        } else {
            int flags = lightBars ? View.SYSTEM_UI_FLAG_LIGHT_STATUS_BAR | View.SYSTEM_UI_FLAG_LIGHT_NAVIGATION_BAR : 0;
            if (immersive) flags |= View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY
                    | View.SYSTEM_UI_FLAG_FULLSCREEN | View.SYSTEM_UI_FLAG_HIDE_NAVIGATION;
            getWindow().getDecorView().setSystemUiVisibility(flags);
        }
    }
    private EditText field(String hint,int type){
        EditText v=new EditText(this);v.setHint(hint);v.setContentDescription(hint);v.setInputType(type);v.setSingleLine(true);v.setTextSize(17);v.setTextColor(ui.ink);v.setHintTextColor(ui.secondary);
        v.setPadding(dp(14),0,dp(14),0);v.setBackground(ui.fieldBackground());v.setImportantForAutofill(View.IMPORTANT_FOR_AUTOFILL_NO);return v;
    }
    private LinearLayout navigation(String title,Runnable back){
        LinearLayout bar=row();bar.setPadding(dp(12),0,dp(12),0);root.addView(bar,ui.size(-1,56));
        bar.addView(ui.iconButton("back",L10n.tr("返回"),this::navigateBack),ui.size(44,44));
        TextView label=text(title,17,true);label.setGravity(Gravity.CENTER);label.setSingleLine();label.setEllipsize(TextUtils.TruncateAt.END);bar.addView(label,new LinearLayout.LayoutParams(0,-1,1));
        bar.addView(new View(this),ui.size(44,44));backAction=back;return bar;
    }
    LinearLayout formPage(String name,String title,Runnable back){
        installRoot(name,false);navigation(title,back);ScrollView scroll=new ScrollView(this);scroll.setId(R.id.page_scroll);scroll.setFillViewport(true);root.addView(scroll,new LinearLayout.LayoutParams(-1,0,1));
        LinearLayout content=column();content.setPadding(dp(20),dp(16),dp(20),dp(28));scroll.addView(content);return content;
    }
    LinearLayout section(LinearLayout content,String title){
        return section(content,title,12);
    }
    private LinearLayout section(LinearLayout content,String title,int radius){
        return section(content,title,radius,null);
    }
    private LinearLayout section(LinearLayout content,String title,int radius,String help){
        if(!title.isEmpty()){
            TextView label=text(title,13,false);label.setTextColor(ui.secondary);label.setPadding(dp(16),dp(12),0,dp(8));
            if(help!=null)label.setTooltipText(help);
            content.addView(label);
        }
        LinearLayout card=column();ui.card(card,radius);content.addView(card);return card;
    }
    void footer(LinearLayout content,String title){TextView v=text(title,12,false);v.setTextColor(ui.secondary);v.setLineSpacing(dp(3),1);v.setPadding(dp(16),dp(8),dp(16),dp(16));content.addView(v);}
    LinearLayout link(LinearLayout parent,String title,String detail,Runnable action){
        LinearLayout item=linkRow(parent,title,detail);
        item.setOnClickListener(v->action.run());
        return item;
    }
    private LinearLayout linkRow(LinearLayout parent,String title,String detail){
        LinearLayout item=row();item.setPadding(dp(16),dp(14),dp(12),dp(14));item.setMinimumHeight(dp(48));
        LinearLayout.LayoutParams titleLp=new LinearLayout.LayoutParams(0,-2,1);titleLp.setMarginEnd(dp(12));
        item.addView(text(title,16,false),titleLp);
        TextView value=text(detail,15,false);value.setTextColor(ui.secondary);value.setMaxLines(1);value.setEllipsize(TextUtils.TruncateAt.END);item.addView(value);
        TextView chevron=text(" ›",23,false);chevron.setTextColor(ui.mutedIcon);item.addView(chevron);item.setContentDescription(title+(detail.isEmpty()?"":"，"+detail));item.setClickable(true);item.setFocusable(true);parent.addView(item);
        return item;
    }
    private LinearLayout subtitleLink(LinearLayout parent, String title, String subtitle, Runnable action) {
        LinearLayout item = row();
        item.setPadding(dp(16), dp(14), dp(12), dp(14));
        item.setMinimumHeight(dp(56));
        LinearLayout labels = column();
        labels.addView(text(title, 16, false));
        if (!subtitle.isEmpty()) {
            ui.gap(labels, 4);
            TextView sub = text(subtitle, 13, false);
            sub.setTextColor(ui.secondary);
            sub.setLineSpacing(dp(2), 1);
            labels.addView(sub);
        }
        LinearLayout.LayoutParams labelLp = new LinearLayout.LayoutParams(0, -2, 1);
        labelLp.setMarginEnd(dp(12));
        item.addView(labels, labelLp);
        TextView chevron = text("›", 23, false);
        chevron.setTextColor(ui.mutedIcon);
        chevron.setGravity(Gravity.CENTER);
        chevron.setMinWidth(dp(16));
        item.addView(chevron);
        item.setContentDescription(title + (subtitle.isEmpty() ? "" : "，" + subtitle));
        item.setClickable(true);
        item.setFocusable(true);
        item.setOnClickListener(v -> action.run());
        parent.addView(item);
        return item;
    }
    private boolean isTablet(){
        boolean tablet=getResources().getConfiguration().smallestScreenWidthDp>=600;
        if(android.os.Build.VERSION.SDK_INT>=30){
            android.graphics.Rect bounds=getWindowManager().getMaximumWindowMetrics().getBounds();
            tablet|=Math.min(bounds.width(),bounds.height())>=dp(600);
        }
        return tablet;
    }
    @android.annotation.SuppressLint("SourceLockedOrientationActivity") // Phones keep the portrait home; tablets and multi-window follow user rotation settings.
    private void updateHomeOrientation(){
        int orientation=isTablet()||isInMultiWindowMode()?ActivityInfo.SCREEN_ORIENTATION_FULL_USER:ActivityInfo.SCREEN_ORIENTATION_PORTRAIT;
        if(getRequestedOrientation()!=orientation)setRequestedOrientation(orientation);
    }
    private void home(String message){
        backAction=null;updateHomeOrientation();installRoot("home",false);
        LinearLayout toolbar=row();toolbar.setPadding(dp(20),0,dp(20),0);root.addView(toolbar,ui.size(-1,56));
        signalBadge=text("",12,true);signalBadge.setGravity(Gravity.CENTER);signalBadge.setPadding(dp(11),0,dp(11),0);signalBadge.setSingleLine(true);
        signalBadge.setOnClickListener(v->{
            if(!preferences.getBoolean("networkConsent",false))consent(this::renderSignaling);
            else if(signalState==1)toast(L10n.tr("已连接 ")+serverKey());
            else {stopSignaling();ensureSignaling();}
        });renderSignaling();toolbar.addView(signalBadge,ui.size(-2,34));toolbar.addView(new View(this),new LinearLayout.LayoutParams(0,1,1));
        FrameLayout announcementButton=(FrameLayout)ui.iconButton("envelope",L10n.tr("通知公告"),this::announcements);announcementButton.setClipChildren(false);toolbar.setClipChildren(false);toolbar.setClipToPadding(false);
        announcementBadge=text("",10,true);announcementBadge.setTextColor(Color.WHITE);announcementBadge.setGravity(Gravity.CENTER);announcementBadge.setMinWidth(dp(16));announcementBadge.setPadding(dp(4),0,dp(4),0);announcementBadge.setBackground(ui.background(DANGER_FILL,12));announcementBadge.setImportantForAccessibility(View.IMPORTANT_FOR_ACCESSIBILITY_NO);
        FrameLayout.LayoutParams badgePosition=new FrameLayout.LayoutParams(-2,dp(16),Gravity.TOP|Gravity.END);badgePosition.topMargin=-dp(3);badgePosition.setMarginEnd(-dp(5));announcementButton.addView(announcementBadge,badgePosition);renderAnnouncements();
        toolbar.addView(announcementButton,ui.size(40,40));View spacer=new View(this);toolbar.addView(spacer,ui.size(12,1));
        FrameLayout settingsButton=(FrameLayout)ui.iconButton("settings",L10n.tr("设置"),this::settings);settingsButton.setClipChildren(false);settingsUpdateButton=settingsButton;
        TextView updateBadge=text("!",10,true);updateBadge.setTextColor(Color.WHITE);updateBadge.setGravity(Gravity.CENTER);updateBadge.setIncludeFontPadding(false);updateBadge.setBackground(ui.background(DANGER_FILL,8));updateBadge.setImportantForAccessibility(View.IMPORTANT_FOR_ACCESSIBILITY_NO);settingsUpdateDot=updateBadge;
        FrameLayout.LayoutParams updatePosition=new FrameLayout.LayoutParams(dp(16),dp(16),Gravity.TOP|Gravity.END);updatePosition.topMargin=-dp(3);updatePosition.setMarginEnd(-dp(5));settingsButton.addView(settingsUpdateDot,updatePosition);
        toolbar.addView(settingsButton,ui.size(40,40));renderAppUpdates();
        homeReconnectBanner = row();
        homeReconnectBanner.setPadding(dp(14), dp(10), dp(10), dp(10));
        homeReconnectBanner.setBackground(ui.background(ui.accentSurface, 14));
        homeReconnectText = text("", 13, false);
        homeReconnectText.setTextColor(ui.ink);
        homeReconnectBanner.addView(homeReconnectText, new LinearLayout.LayoutParams(0, -2, 1));
        TextView cancelReconnect = ui.action(L10n.tr("取消重连"), ui.blue, this::cancelRemoteUpdateReconnect);
        cancelReconnect.setTextSize(13);
        cancelReconnect.setMinHeight(dp(36));
        cancelReconnect.setPadding(dp(10), 0, dp(6), 0);
        homeReconnectBanner.addView(cancelReconnect, ui.size(-2, 36));
        LinearLayout.LayoutParams reconnectBannerLp = new LinearLayout.LayoutParams(-1, -2);
        reconnectBannerLp.setMargins(dp(20), dp(4), dp(20), 0);
        homeReconnectBanner.setVisibility(View.GONE);
        root.addView(homeReconnectBanner, reconnectBannerLp);
        renderRemoteUpdateUi();
        HomeLayout layout=new HomeLayout(ui);root.addView(layout,new LinearLayout.LayoutParams(-1,0,1));LinearLayout content=layout.panels;
        LinearLayout leftPanel = column();
        leftPanel.setClipChildren(false);
        leftPanel.setClipToPadding(false);
        LinearLayout connection=column();connection.setPadding(dp(18),dp(18),dp(18),dp(18));leftPanel.addView(ui.shadowCard(connection,20));
        content.addView(leftPanel);
        LinearLayout connectionHeader = row();
        connectionHeader.addView(text(L10n.tr("远程桌面"), 20, true), new LinearLayout.LayoutParams(0, -2, 1));
        Switch viewOnly = new Switch(this);
        viewOnly.setText(L10n.tr("仅观看"));
        viewOnly.setTextSize(14);
        viewOnly.setTextColor(ui.secondary);
        viewOnly.setSwitchPadding(dp(6));
        viewOnly.setTrackTintList(new ColorStateList(
            new int[][] { {android.R.attr.state_checked}, {} },
            new int[] { ui.dark ? ui.primaryFill : 0xFF69696E, ui.dark ? ui.line : 0xFFD2D2D7 }));
        viewOnly.setThumbTintList(ColorStateList.valueOf(Color.WHITE));
        viewOnly.setChecked(connectViewOnly);
        viewOnly.setOnCheckedChangeListener((button, checked) -> connectViewOnly = checked);
        connectionHeader.addView(viewOnly, ui.size(-2, 48));
        connection.addView(connectionHeader, ui.size(-1, -2));
        ui.gap(connection, 12);
        LinearLayout entry=row();connection.addView(entry,ui.size(-1,54));
        remote=field(L10n.tr("设备 ID、IP 或域名"), InputType.TYPE_CLASS_TEXT
                | InputType.TYPE_TEXT_VARIATION_URI | InputType.TYPE_TEXT_FLAG_NO_SUGGESTIONS);
        remote.setImeOptions(remote.getImeOptions() | android.view.inputmethod.EditorInfo.IME_FLAG_FORCE_ASCII);
        remote.setTextSize(20);remote.setTypeface(Typeface.create("sans-serif-medium",Typeface.NORMAL));
        if(!ui.dark)remote.setOnFocusChangeListener((view,focused)->{GradientDrawable shape=ui.background(ui.background,12);shape.setStroke(dp(focused?2:1),focused?ui.blue:ui.line);remote.setBackground(shape);});
        remote.setText(formatId(preferences.getString("lastRemote","")));
        entry.addView(remote,new LinearLayout.LayoutParams(0,-1,1));
        TextView connect=ui.primary(L10n.tr("连接"),()->promptConnection(id()));connect.setContentDescription(L10n.tr("连接"));LinearLayout.LayoutParams buttonParams=ui.size(96,54);buttonParams.leftMargin=dp(10);entry.addView(connect,buttonParams);
        ui.gap(connection, 10);
        LinearLayout quickActions = row();
        int filesTint = FileUi.teal(ui);
        View fileTransferButton = FileUi.button(ui, "folder", L10n.tr("文件传输"),
                filesTint, FileUi.tint(filesTint), () -> promptFileTransfer(id()));
        View portForwardButton = FileUi.button(ui, "tunnel", L10n.tr("端口转发"),
                ui.blue, FileUi.tint(ui.blue), () -> promptPortForward(id()));
        quickActions.addView(fileTransferButton, new LinearLayout.LayoutParams(0, dp(44), 1));
        quickActions.addView(new View(this), ui.size(10, 1));
        quickActions.addView(portForwardButton, new LinearLayout.LayoutParams(0, dp(44), 1));
        connection.addView(quickActions, ui.size(-1, 44));
        Runnable update=()->{
            boolean readyInput = !id().isEmpty();
            connect.setEnabled(readyInput);connect.setAlpha(readyInput?1:.45f);
            fileTransferButton.setEnabled(readyInput);fileTransferButton.setAlpha(readyInput?1:.45f);
            portForwardButton.setEnabled(readyInput);portForwardButton.setAlpha(readyInput?1:.45f);
        };update.run();
        remote.addTextChangedListener(new TextWatcher(){boolean editing;public void beforeTextChanged(CharSequence s,int start,int count,int after){}public void onTextChanged(CharSequence s,int start,int before,int count){update.run();}public void afterTextChanged(Editable value){if(editing)return;String formatted=formatId(value.toString());if(!formatted.equals(value.toString())){editing=true;int cursor=remote.getSelectionStart(),digits=value.subSequence(0,Math.max(0,cursor)).toString().replaceAll("[^0-9]","").length();remote.setText(formatted);remote.setSelection(Math.min(formatted.length(),digits+Math.max(0,digits-1)/3));editing=false;}}});
        lanSection = column();
        lanSection.setPadding(dp(14), dp(12), dp(14), dp(12));
        ui.card(lanSection, 18);
        LinearLayout lanHeader = row();
        lanHeader.addView(ui.icon("display", ui.blue), ui.size(18, 18));
        TextView lanTitle = text(L10n.tr("局域网设备"), 15, true);
        lanTitle.setPadding(dp(8), 0, dp(8), 0);
        lanHeader.addView(lanTitle);
        lanStatusText = text("", 12, false);
        lanStatusText.setTextColor(ui.secondary);
        lanStatusText.setSingleLine();
        lanStatusText.setEllipsize(TextUtils.TruncateAt.END);
        lanHeader.addView(lanStatusText, new LinearLayout.LayoutParams(0, -2, 1));
        lanRefreshButton = ui.iconButton("refresh", L10n.tr("刷新局域网设备"), () -> {
            if (lanDiscovery != null && hasNetworkConsent()) {
                lanDiscovery.refresh(recentLanEndpoints());
            }
        });
        lanHeader.addView(lanRefreshButton, ui.size(32, 32));
        lanSection.addView(lanHeader);
        lanDeviceScroll = new HorizontalScrollView(this);
        lanDeviceScroll.setHorizontalScrollBarEnabled(false);
        lanDeviceScroll.setClipToPadding(false);
        lanDeviceRow = row();
        lanDeviceScroll.addView(lanDeviceRow, new FrameLayout.LayoutParams(-2, -2));
        LinearLayout.LayoutParams lanScrollLp = new LinearLayout.LayoutParams(-1, -2);
        lanScrollLp.topMargin = dp(10);
        lanSection.addView(lanDeviceScroll, lanScrollLp);
        LinearLayout.LayoutParams lanCardLp = new LinearLayout.LayoutParams(-1, -2);
        lanCardLp.topMargin = dp(14);
        lanSection.setVisibility(View.GONE);
        leftPanel.addView(lanSection, lanCardLp);
        renderLanDevices();
        syncLanDiscovery();
        int panelInset = dp(16);
        int scrollGutter = dp(8);
        LinearLayout recent = column();
        recent.setPadding(panelInset - scrollGutter, panelInset, panelInset - scrollGutter, panelInset);
        ui.card(recent,18);LinearLayout.LayoutParams p=new LinearLayout.LayoutParams(-1,0,1);p.topMargin=dp(20);content.addView(recent,p);
        JSONArray records=history.list(serverKey());recentPresence.watch(records,android.os.SystemClock.elapsedRealtime());LinearLayout heading=row();heading.addView(text(L10n.tr("最近连接"),20,true),new LinearLayout.LayoutParams(0,-2,1));
        if(!serverKey().equals(recentFilterServer)){recentFilter=null;recentFilterServer=serverKey();}
        if(records.length()>0){
            recentCount=text("",12,false);recentCount.setTextColor(ui.secondary);heading.addView(recentCount);
            recentFilterButton=text("",13,true);recentFilterButton.setTextColor(ui.blue);
            recentFilterButton.setSingleLine();recentFilterButton.setEllipsize(TextUtils.TruncateAt.END);
            recentFilterButton.setMaxWidth(dp(120));recentFilterButton.setPadding(dp(8),0,0,0);
            recentFilterButton.setGravity(Gravity.CENTER);recentFilterButton.setOnClickListener(v->showRecentFilter());
            heading.addView(recentFilterButton,ui.size(-2,44));
        }
        heading.setPadding(scrollGutter, 0, scrollGutter, 0);
        recent.addView(heading);
        if(records.length()==0){
            LinearLayout empty = column();
            empty.setPadding(scrollGutter, 0, scrollGutter, 0);
            empty.setGravity(Gravity.CENTER);recent.addView(empty,new LinearLayout.LayoutParams(-1,0,1));empty.addView(ui.icon("history",ui.mutedIcon),ui.size(34,34));ui.gap(empty,12);
            TextView emptyTitle=text(L10n.tr("还没有连接记录"),17,true);emptyTitle.setGravity(Gravity.CENTER);empty.addView(emptyTitle);ui.gap(empty,8);TextView hint=text(L10n.tr("成功连接后，这里会显示最近的远程设备。"),13,false);hint.setTextColor(ui.secondary);hint.setGravity(Gravity.CENTER);empty.addView(hint);
        }else{
            ui.gap(recent, 10);
            recentSearchBar = row();
            recentSearchBar.setBackground(ui.fieldBackground());
            recentSearchBar.setPadding(dp(10), 0, dp(6), 0);
            recentSearchBar.addView(ui.icon("search", ui.secondary), ui.size(16, 16));
            recentSearchInput = new EditText(this);
            recentSearchInput.setHint(L10n.tr("搜索设备名称、ID 或分组"));
            recentSearchInput.setSingleLine(true);
            recentSearchInput.setTextSize(14);
            recentSearchInput.setTextColor(ui.ink);
            recentSearchInput.setHintTextColor(ui.secondary);
            recentSearchInput.setBackgroundColor(Color.TRANSPARENT);
            recentSearchInput.setPadding(dp(8), 0, dp(6), 0);
            recentSearchInput.setText(recentSearchQuery);
            recentSearchBar.addView(recentSearchInput, new LinearLayout.LayoutParams(0, dp(40), 1));
            recentSearchClear = ui.iconButton("close", L10n.tr("清空搜索"), () -> {
                recentSearchQuery = "";
                if (recentSearchInput != null) recentSearchInput.setText("");
            });
            recentSearchClear.setVisibility(recentSearchQuery.isEmpty() ? View.GONE : View.VISIBLE);
            recentSearchBar.addView(recentSearchClear, ui.size(32, 32));
            recentSearchInput.addTextChangedListener(new TextWatcher() {
                public void beforeTextChanged(CharSequence s, int start, int count, int after) {}
                public void onTextChanged(CharSequence s, int start, int before, int count) {
                    recentSearchQuery = s.toString().trim();
                    if (recentSearchClear != null) recentSearchClear.setVisibility(recentSearchQuery.isEmpty() ? View.GONE : View.VISIBLE);
                    renderRecentConnections();
                }
                public void afterTextChanged(Editable s) {}
            });
            LinearLayout.LayoutParams searchLp = new LinearLayout.LayoutParams(-1, dp(40));
            searchLp.setMargins(scrollGutter, 0, scrollGutter, dp(8));
            recent.addView(recentSearchBar, searchLp);

            recentGroupScroll = new HorizontalScrollView(this);
            recentGroupScroll.setHorizontalScrollBarEnabled(false);
            recentGroupScroll.setPadding(scrollGutter, 0, scrollGutter, dp(8));
            recentGroupScroll.setClipToPadding(false);
            recentGroupPills = row();
            recentGroupScroll.addView(recentGroupPills, new FrameLayout.LayoutParams(-2, -2));
            recent.addView(recentGroupScroll, ui.size(-1, -2));

            ScrollView scroll = new ScrollView(this);
            scroll.setPadding(scrollGutter, 0, scrollGutter, 0);
            scroll.setScrollBarStyle(View.SCROLLBARS_OUTSIDE_OVERLAY);
            recent.addView(scroll, new LinearLayout.LayoutParams(-1, 0, 1));
            recentGrid = column();
            scroll.addView(recentGrid);
            recentGrid.addOnLayoutChangeListener((view,left,top,right,bottom,oldLeft,oldTop,oldRight,oldBottom)->{
                int width=right-left;if(width<=0)return;
                int columns=width<dp(300)?1:Math.max(2,Math.min(4,(width+dp(12))/dp(192)));
                if(columns!=recentColumns){recentColumns=columns;view.post(()->{if(view==recentGrid)renderRecentConnections();});}
            });renderRecentConnections();
        }
        if(!message.isEmpty())pendingConnectionMessage=message;
        showConnectionMessage();
    }
    private void showConnectionMessage(){
        if(pendingConnectionMessage.isEmpty()||!foreground||isFinishing()||isDestroyed())return;
        if(connectionDialog!=null)connectionDialog.dismiss();
        String retryId = lastFailedRemote;
        boolean retryViewOnly = lastFailedViewOnly;
        boolean retryTunnelOnly = lastFailedTunnelOnly;
        boolean retryFileOnly = lastFailedFileOnly;
        boolean retryExtDisplayOnly = lastFailedExtDisplayOnly;
        lastFailedRemote = "";
        AlertDialog.Builder builder = new AlertDialog.Builder(this)
                .setTitle(L10n.tr("连接提示"))
                .setMessage(pendingConnectionMessage)
                .setNeutralButton(L10n.tr("复制最近故障信息"), (d, w) -> copyDiagnostics(true));
        if (!retryId.isEmpty()) {
            builder.setNegativeButton(L10n.tr("关闭"), null)
                    .setPositiveButton(L10n.tr("重新连接"), (d, w) -> promptConnection(
                            retryId, retryViewOnly, retryTunnelOnly, retryFileOnly, false, retryExtDisplayOnly));
        } else {
            builder.setPositiveButton(L10n.tr("确定"), null);
        }
        connectionDialog = builder.create();
        connectionDialog.setOnDismissListener(dialog->connectionDialog=null);
        pendingConnectionMessage="";connectionDialog.show();
    }
    private List<String> recentLanEndpoints() {
        List<String> endpoints = new ArrayList<>();
        if (history == null) return endpoints;
        JSONArray records = history.list(serverKey());
        for (int i = 0; i < records.length(); i++) {
            JSONObject item = records.optJSONObject(i);
            if (item == null) continue;
            String id = item.optString("id", "");
            if (id.contains(":")) endpoints.add(id);
        }
        return endpoints;
    }
    private void syncLanDiscovery() {
        if (lanDiscovery == null) return;
        boolean shouldRun = foreground && resumed && "home".equals(page)
                && hasNetworkConsent() && session == null;
        if (shouldRun) {
            lanDiscovery.start(recentLanEndpoints());
        } else {
            lanDiscovery.stop();
        }
    }
    private void renderLanDevices() {
        if (lanSection == null || lanDeviceRow == null || lanStatusText == null) return;
        if (!hasNetworkConsent() || (!lanNetworkAvailable && discoveredLanDevices.isEmpty())) {
            lanSection.setVisibility(View.GONE);
            return;
        }
        lanSection.setVisibility(View.VISIBLE);
        int count = discoveredLanDevices.size();
        if (lanDiscoveryScanning) {
            lanStatusText.setText(count > 0
                    ? L10n.format("已发现 {0} 台 · 扫描中…", count)
                    : L10n.tr("正在发现同网段设备…"));
        } else if (count > 0) {
            lanStatusText.setText(L10n.format("{0} 台可直连", count));
        } else {
            lanStatusText.setText(L10n.tr("未发现同网段桌面端"));
        }
        lanDeviceRow.removeAllViews();
        if (count == 0) {
            lanDeviceScroll.setVisibility(View.GONE);
            return;
        }
        lanDeviceScroll.setVisibility(View.VISIBLE);
        for (int i = 0; i < count; i++) {
            final LanDiscovery.Device device = discoveredLanDevices.get(i);
            JSONObject saved = history != null ? history.find(serverKey(), device.endpoint) : null;
            String title = saved != null ? RecentConnections.displayName(saved) : device.displayName;
            if (title == null || title.isEmpty() || title.equals(device.host) || title.equals(device.endpoint)) {
                title = L10n.tr("局域网主机");
            }
            String subtitle = device.port == LanDiscovery.DEFAULT_LAN_PORT ? device.host : device.endpoint;

            LinearLayout chip = row();
            GradientDrawable bg = ui.background(ui.dark ? ui.control : 0xFFF3F5FA, 12);
            bg.setStroke(dp(0.5f), ui.line);
            chip.setBackground(bg);
            chip.setPadding(dp(12), dp(9), dp(10), dp(9));
            chip.setMinimumWidth(dp(156));
            chip.setClickable(true);
            chip.setFocusable(true);
            chip.setContentDescription(L10n.format("一键直连 {0}", title));

            View dot = new View(this);
            dot.setBackground(ui.background(ui.green, 4));
            LinearLayout.LayoutParams dotLp = ui.size(8, 8);
            dotLp.rightMargin = dp(8);
            chip.addView(dot, dotLp);

            LinearLayout labels = column();
            TextView nameView = text(title, 13, true);
            nameView.setSingleLine();
            nameView.setMaxWidth(dp(140));
            nameView.setEllipsize(TextUtils.TruncateAt.END);
            labels.addView(nameView);
            TextView addrView = text(subtitle, 11, false);
            addrView.setTextColor(ui.secondary);
            addrView.setSingleLine();
            addrView.setFontFeatureSettings("tnum");
            labels.addView(addrView);
            chip.addView(labels, new LinearLayout.LayoutParams(0, -2, 1));

            View arrow = ui.icon("arrow", ui.blue);
            LinearLayout.LayoutParams arrowLp = ui.size(16, 16);
            arrowLp.leftMargin = dp(8);
            chip.addView(arrow, arrowLp);

            chip.setOnClickListener(v -> {
                v.performHapticFeedback(HapticFeedbackConstants.VIRTUAL_KEY);
                promptConnection(device.endpoint, connectViewOnly, false, false);
            });

            LinearLayout.LayoutParams chipLp = new LinearLayout.LayoutParams(-2, -2);
            if (i > 0) chipLp.setMarginStart(dp(10));
            lanDeviceRow.addView(chip, chipLp);
        }
    }
    private String id(){String value=remote.getText().toString().trim();return value.matches("[0-9 ]+")?value.replace(" ",""):value;}
    static String formatId(String value) {
        String target = value.replace(" ", "");
        return target.matches("[0-9]{1,9}") ? target.replaceAll("(.{3})(?=.)", "$1 ") : value;
    }
    private void renderRecentConnections(){
        if(recentGrid==null)return;
        JSONArray all = history.list(serverKey());
        Set<String> availableGroups = RecentConnections.availableGroups(all);
        if (recentFilter != null && !recentFilter.isEmpty() && !availableGroups.contains(recentFilter)) {
            recentFilter = null;
        }
        boolean showSearchAndPills = all.length() > 6;
        if (recentSearchBar != null) {
            recentSearchBar.setVisibility(showSearchAndPills ? View.VISIBLE : View.GONE);
            if (!showSearchAndPills && !recentSearchQuery.isEmpty()) {
                recentSearchQuery = "";
                if (recentSearchInput != null) recentSearchInput.setText("");
            }
        }
        if (recentGroupScroll != null && recentGroupPills != null) {
            recentGroupScroll.setVisibility(showSearchAndPills ? View.VISIBLE : View.GONE);
            if (showSearchAndPills) renderRecentGroupPills(availableGroups);
        }
        JSONArray records = recentPresence.ordered(all, android.os.SystemClock.elapsedRealtime());
        if (recentFilter != null) {
            JSONArray filtered = new JSONArray();
            for (int i = 0; i < records.length(); i++) {
                JSONObject item = records.optJSONObject(i);
                Set<String> groups = RecentConnections.groups(item);
                if (recentFilter.isEmpty() ? groups.isEmpty() : groups.contains(recentFilter)) filtered.put(item);
            }
            records = filtered;
        }
        if (showSearchAndPills && !recentSearchQuery.isEmpty()) {
            String needle = recentSearchQuery.toLowerCase(java.util.Locale.ROOT);
            JSONArray searched = new JSONArray();
            for (int i = 0; i < records.length(); i++) {
                JSONObject item = records.optJSONObject(i);
                if (item == null) continue;
                String id = item.optString("id", "").toLowerCase(java.util.Locale.ROOT);
                String name = RecentConnections.displayName(item).toLowerCase(java.util.Locale.ROOT);
                boolean matched = id.contains(needle) || name.contains(needle);
                if (!matched) {
                    for (String g : RecentConnections.groups(item)) {
                        if (g.toLowerCase(java.util.Locale.ROOT).contains(needle)) { matched = true; break; }
                    }
                }
                if (matched) searched.put(item);
            }
            records = searched;
        }
        recentCount.setText(L10n.format("{0} 台设备",records.length()));
        recentFilterButton.setText(recentGroupLabel(recentFilter)+" ▾");
        recentFilterButton.setContentDescription(L10n.tr("分组")+" · "+recentGroupLabel(recentFilter));
        recentGrid.removeAllViews();previewCards.clear();
        if(records.length()==0){
            TextView empty=text(L10n.tr(!recentSearchQuery.isEmpty() ? "未找到匹配的设备" : "该分组暂无近期连接"),14,false);
            empty.setGravity(Gravity.CENTER);empty.setTextColor(ui.secondary);recentGrid.addView(empty,ui.size(-1,72));
        }
        for(int i=0;i<records.length();i+=recentColumns){LinearLayout line=row();line.setGravity(Gravity.TOP);recentGrid.addView(line);for(int j=i;j<i+recentColumns;j++){View card=j<records.length()?recentCard(records.optJSONObject(j)):new View(this);LinearLayout.LayoutParams cell=new LinearLayout.LayoutParams(0,-2,1);if(j>i)cell.setMarginStart(dp(12));line.addView(card,cell);}ui.gap(recentGrid,12);}
    }
    private void renderRecentGroupPills(Set<String> groups) {
        if (recentGroupPills == null) return;
        recentGroupPills.removeAllViews();
        List<String> filters = new ArrayList<>();
        filters.add(null);
        filters.add("");
        filters.addAll(groups);
        String server = serverKey();
        for (int i = 0; i < filters.size(); i++) {
            final String filter = filters.get(i);
            boolean selected = java.util.Objects.equals(recentFilter, filter);
            TextView pill = ui.action(recentGroupLabel(filter), selected ? Color.WHITE : ui.ink, () -> {
                recentFilter = filter;
                renderRecentConnections();
            });
            pill.setTextSize(12);
            pill.setSingleLine();
            pill.setMinHeight(dp(30));
            pill.setPadding(dp(12), 0, dp(12), 0);
            pill.setBackground(ui.background(selected ? ui.primaryFill : (ui.dark ? ui.control : 0xFFEFF1F5), 15));
            if (filter != null && !filter.isEmpty()) {
                pill.setOnLongClickListener(v -> {
                    confirmDeleteGroup(server, filter);
                    return true;
                });
            }
            LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(-2, dp(30));
            if (i > 0) lp.leftMargin = dp(6);
            recentGroupPills.addView(pill, lp);
        }
    }
    private String recentGroupLabel(String filter) {
        if (filter == null) return L10n.tr("全部设备");
        return filter.isEmpty() ? L10n.tr("未分组") : filter;
    }
    private void showRecentFilter() {
        String server = serverKey();
        List<String> filters = new ArrayList<>();
        filters.add(null);
        filters.add("");
        String[] groups = RecentConnections.availableGroups(history.list(server)).toArray(new String[0]);
        java.util.Collections.addAll(filters, groups);
        String[] labels = new String[filters.size()];
        for (int i = 0; i < labels.length; i++) labels[i] = recentGroupLabel(filters.get(i));
        AlertDialog.Builder picker = new AlertDialog.Builder(this).setTitle(L10n.tr("分组"))
            .setSingleChoiceItems(labels, filters.indexOf(recentFilter), (dialog, index) -> {
                if (!server.equals(serverKey())) return;
                recentFilter = filters.get(index);
                dialog.dismiss();
                renderRecentConnections();
            });
        if (groups.length > 0) {
            picker.setNeutralButton(L10n.tr("删除分组"), (dialog, which) ->
                new AlertDialog.Builder(this).setTitle(L10n.tr("删除分组"))
                    .setItems(groups, (list, index) -> confirmDeleteGroup(server, groups[index]))
                    .setNegativeButton(L10n.tr("取消"), null).show());
        }
        picker.show();
    }
    private void confirmDeleteGroup(String server, String group) {
        new AlertDialog.Builder(this).setTitle(group).setMessage(L10n.tr("组内设备和连接记录将保留。"))
            .setNegativeButton(L10n.tr("取消"), null)
            .setPositiveButton(L10n.tr("删除分组"), (dialog, which) -> {
                if (!server.equals(serverKey())) return;
                if (!history.deleteGroup(server, group)) toast(L10n.tr("保存失败，请重试"));
                renderRecentConnections();
            }).show();
    }
    private View recentCard(JSONObject item){
        if(item==null)return new View(this);String id=item.optString("id"),platform=item.optString("platform");
        LinearLayout card=column();ui.card(card,14);FrameLayout preview=new FrameLayout(this){@Override protected void onMeasure(int w,int h){super.onMeasure(w,MeasureSpec.makeMeasureSpec(MeasureSpec.getSize(w)*9/16,MeasureSpec.EXACTLY));}};
        int color=platform.equals("windows")?0xFF316AB7:platform.equals("macos")?0xFF8057B9:platform.equals("linux")?0xFFAE642B:0xFF677587;preview.setBackgroundColor(color);
        TextView label=text(platform.equals("windows")?"Windows":platform.equals("macos")?"macOS":platform.equals("linux")?"Linux":L10n.tr("远程电脑"),19,true);label.setGravity(Gravity.CENTER);label.setTextColor(Color.WHITE);preview.addView(label,new FrameLayout.LayoutParams(-1,-1));card.addView(preview,ui.size(-1,80));
        ImageView image=new ImageView(this);image.setScaleType(ImageView.ScaleType.CENTER_CROP);image.setVisibility(View.GONE);image.setImportantForAccessibility(View.IMPORTANT_FOR_ACCESSIBILITY_NO);preview.addView(image,new FrameLayout.LayoutParams(-1,-1));
        String server=serverKey();Runnable load=()->{if(!image.isAttachedToWindow())return;Object binding=new Object();image.setTag(binding);image.setImageDrawable(null);image.setVisibility(View.GONE);label.setVisibility(View.VISIBLE);
            previews.load(server,id,bitmap->{if(image.getTag()!=binding||!image.isAttachedToWindow()){if(bitmap!=null)bitmap.recycle();return;}if(bitmap!=null){image.setImageBitmap(bitmap);image.setVisibility(View.VISIBLE);label.setVisibility(View.GONE);}});};previewCards.add(load);image.addOnAttachStateChangeListener(new View.OnAttachStateChangeListener(){public void onViewAttachedToWindow(View view){load.run();}public void onViewDetachedFromWindow(View view){image.setTag(null);}});if(image.isAttachedToWindow())load.run();
        Runnable actions=()->showRecentActions(server,item);
        GradientDrawable capsule = ui.background(ui.background, 9);
        capsule.setStroke(Math.max(1, dp(0.75f)), ui.line);
        ImageButton more = new ImageButton(this);
        more.setImageResource(R.drawable.ic_more_horizontal);
        more.setScaleType(ImageView.ScaleType.CENTER);
        more.setBackground(new InsetDrawable(capsule, dp(9), dp(13.5f), dp(9), dp(13.5f)));
        more.setPadding(0, 0, 0, 0);
        more.setColorFilter(ui.ink);
        more.setContentDescription(L10n.tr("更多操作"));
        more.setOnClickListener(v -> actions.run());
        preview.addView(more, new FrameLayout.LayoutParams(dp(44), dp(44), Gravity.TOP | Gravity.END));
        String title=RecentConnections.displayName(item);
        LinearLayout caption=column();caption.setPadding(dp(9),dp(9),dp(9),dp(9));TextView name=text(title,12,true);name.setSingleLine();name.setEllipsize(TextUtils.TruncateAt.END);caption.addView(name);ui.gap(caption,4);
        Set<String> groups=RecentConnections.groups(item);
        if(!groups.isEmpty()){
            TextView groupNames=text(TextUtils.join(" · ",groups),10,false);groupNames.setTextColor(ui.secondary);
            groupNames.setSingleLine();groupNames.setEllipsize(TextUtils.TruncateAt.END);caption.addView(groupNames);
        }
        LinearLayout details=row();TextView detail=text(id.contains(":") ? id : "ID "+id,10,false);detail.setTypeface(Typeface.create("sans-serif",Typeface.NORMAL));detail.setTextColor(ui.secondary);detail.setSingleLine();detail.setEllipsize(TextUtils.TruncateAt.END);details.addView(detail,new LinearLayout.LayoutParams(0,-2,1));
        if(item.optBoolean("remember")){View key=ui.icon("key",ui.secondary);key.setContentDescription(L10n.tr("已保存密码"));LinearLayout.LayoutParams keySize=ui.size(10,10);keySize.leftMargin=dp(4);details.addView(key,keySize);}
        boolean online=recentPresence.isOnline(id,android.os.SystemClock.elapsedRealtime());String availability=id.contains(":")?"IP":online?L10n.tr("在线"):L10n.tr("离线");TextView presence=text(availability,10,true);presence.setSingleLine();presence.setTextColor(online?ui.green:ui.secondary);LinearLayout.LayoutParams presenceSize=ui.size(-2,-2);presenceSize.leftMargin=dp(5);details.addView(presence,presenceSize);caption.addView(details);card.addView(caption);
        card.setContentDescription(L10n.tr("连接 ")+title+"，ID "+id+(item.optBoolean("remember")?L10n.tr("，已保存密码"):"")+"，"+availability);card.setClickable(true);card.setFocusable(true);card.setOnClickListener(v->promptConnection(id));
        card.setOnLongClickListener(v->{actions.run();return true;});return card;
    }
    private void showRecentActions(String server, JSONObject item) {
        String id = item.optString("id");
        List<String> actions = new ArrayList<>(Arrays.asList(
                "仅观看", "文件传输", "端口转发",
                "检查 / 远程升级", "作为拓展屏连接",
                "修改名称", "修改分组", "修改连接密码"));
        if (RecentConnections.supportsWindowsUnlock(item)) actions.add("修改锁屏密码");
        actions.add("删除记录");
        String[] labels = new String[actions.size()];
        for (int i = 0; i < actions.size(); i++) {
            String key = actions.get(i);
            labels[i] = switch (key) {
                case "检查 / 远程升级" -> RemoteExtendedDisplay.bi("检查 / 远程升级", "Check / Remote Update");
                case "作为拓展屏连接" -> RemoteExtendedDisplay.bi("作为拓展屏连接", "Connect as Extended Display");
                default -> L10n.tr(key);
            };
        }
        new AlertDialog.Builder(this).setTitle(RecentConnections.displayName(item)).setItems(labels, (dialog, index) -> {
            switch (actions.get(index)) {
                case "仅观看": promptConnection(id, true, false, false); break;
                case "文件传输": promptFileTransfer(id); break;
                case "端口转发": promptPortForward(id); break;
                case "检查 / 远程升级": if (homeRemoteUpdate != null) homeRemoteUpdate.start(item); break;
                case "作为拓展屏连接": promptExtendedDisplay(item); break;
                case "修改名称": editRecentDevice(server, item, false); break;
                case "修改分组": editRecentDevice(server, item, true); break;
                case "修改连接密码": editRecentPassword(server, item, false); break;
                case "修改锁屏密码": editRecentPassword(server, item, true); break;
                case "删除记录": history.delete(server, id); home(""); break;
            }
        }).show();
    }
    private void promptExtendedDisplay(JSONObject item) {
        if (item == null) return;
        String id = item.optString("id", "");
        if (id.isEmpty()) return;
        String itemPlatform = item.optString("platform", "");
        if (!itemPlatform.isEmpty() && !"unknown".equals(itemPlatform) && !"windows".equals(itemPlatform)) {
            String platformName = "macos".equals(itemPlatform) ? "macOS"
                    : "linux".equals(itemPlatform) ? "Linux"
                    : "android".equals(itemPlatform) ? "Android"
                    : "ios".equals(itemPlatform) ? "iOS"
                    : "harmonyos".equals(itemPlatform) ? "HarmonyOS" : itemPlatform;
            new AlertDialog.Builder(this)
                    .setTitle(RemoteExtendedDisplay.bi("拓展屏暂不支持此设备", "Extended Display Not Supported"))
                    .setMessage(RemoteExtendedDisplay.biFormat(
                            "当前拓展屏模式仅支持连接 Windows 宿主机（所选设备平台为 {0}）。",
                            "Extended display mode currently supports Windows hosts only (selected device: {0}).",
                            platformName))
                    .setPositiveButton(L10n.tr("确定"), null)
                    .show();
            return;
        }
        if (session != null) {
            toast(RemoteExtendedDisplay.bi("当前已有活跃连接，请先断开后再连接拓展屏。",
                    "Another session is active. Disconnect it first."));
            return;
        }
        if (extendedDisplayConfigDialog != null) {
            extendedDisplayConfigDialog.dismiss();
            extendedDisplayConfigDialog = null;
        }
        String hostKey = extendedDisplayHostKey(id);
        AlertDialog dialog = RemoteExtendedDisplay.showConfigDialog(
                this, ui, preferences, hostKey, RecentConnections.displayName(item), cfg -> {
                    extendedDisplayConfig = cfg;
                    extendedDisplayConfigHostKey = hostKey;
                    promptConnection(id, false, false, false, false, true);
                });
        extendedDisplayConfigDialog = dialog;
        dialog.setOnDismissListener(d -> {
            if (extendedDisplayConfigDialog == dialog) extendedDisplayConfigDialog = null;
        });
    }
    private void editRecentPassword(String server, JSONObject item, boolean lock) {
        String id = item.optString("id");
        LinearLayout fields = column();
        fields.setPadding(dp(22), dp(12), dp(22), dp(4));
        fields.addView(text(RecentConnections.displayName(item) + " · " + id, 13, false));
        ui.gap(fields, 12);
        String itemPlatform = item.optString("platform");
        boolean allowPinMode = lock && (itemPlatform.isEmpty() || "unknown".equals(itemPlatform)
                || "windows".equals(itemPlatform));
        final String[] selectedMode = {RecentConnections.UNLOCK_MODE_PASSWORD};
        String lockHint = "macos".equals(itemPlatform) ? L10n.tr("macOS 账号密码")
                : "linux".equals(itemPlatform) ? L10n.tr("Linux 账号密码")
                : L10n.tr("Windows 账号密码");
        EditText password = field(lock ? lockHint : L10n.tr("访问密码"),
                InputType.TYPE_CLASS_TEXT | InputType.TYPE_TEXT_VARIATION_PASSWORD);
        password.setSaveEnabled(false);
        CheckBox blank = blankAccountOption(password);
        if (allowPinMode) {
            String[] modeLabels = {
                    "Windows Hello PIN",
                    L10n.tr("Windows 账号密码")
            };
            SegmentedControl modePicker = segments(modeLabels, 1, true, index -> {
                boolean pinSelected = index == 0;
                selectedMode[0] = pinSelected
                        ? RecentConnections.UNLOCK_MODE_PIN
                        : RecentConnections.UNLOCK_MODE_PASSWORD;
                password.setHint(pinSelected ? "Windows Hello PIN" : L10n.tr("Windows 账号密码"));
                if (pinSelected) {
                    blank.setChecked(false);
                    blank.setVisibility(View.GONE);
                } else {
                    blank.setVisibility("windows".equals(itemPlatform) ? View.VISIBLE : View.GONE);
                }
            });
            fields.addView(modePicker);
            ui.gap(fields, 10);
        }
        fields.addView(password, ui.size(-1, 48));
        if (lock && "windows".equals(itemPlatform)) fields.addView(blank);
        ui.gap(fields, 8);
        String hint = lock ? L10n.tr("保存在本机，供解锁此设备上的账号时使用。")
                : (id.contains(":") ? L10n.tr("访问密码必须为 6 位英文字母或数字，区分大小写。")
                : L10n.tr("请输入 1–6 位英文字母或数字密码"));
        fields.addView(text(hint, 13, false));
        ScrollView scroll = new ScrollView(this);
        scroll.addView(fields);
        AlertDialog dialog = new AlertDialog.Builder(this)
                .setTitle(lock ? L10n.tr("修改锁屏密码") : L10n.tr("修改连接密码"))
                .setView(scroll).setNegativeButton(L10n.tr("取消"), null)
                .setPositiveButton(L10n.tr("保存"), null).create();
        dialog.setOnDismissListener(d -> password.setText(""));
        if (dialog.getWindow() != null) dialog.getWindow().addFlags(WindowManager.LayoutParams.FLAG_SECURE);
        dialog.show();
        dialog.getButton(AlertDialog.BUTTON_POSITIVE).setOnClickListener(button -> {
            if (!server.equals(serverKey())) { dialog.dismiss(); return; }
            boolean isPinMode = allowPinMode && RecentConnections.UNLOCK_MODE_PIN.equals(selectedMode[0]);
            String error = history.editPassword(server, id, lock, password.getText().toString(),
                    !isPinMode && blank.isChecked(), selectedMode[0]);
            if (!error.isEmpty()) { toast(error); return; }
            dialog.dismiss();
            renderRecentConnections();
        });
    }
    private CheckBox blankAccountOption(EditText password) {
        CheckBox blank = new CheckBox(this);
        blank.setText(L10n.tr("此账号未设置密码"));
        blank.setOnCheckedChangeListener((button, checked) -> {
            password.setEnabled(!checked);
            if (checked) password.setText("");
        });
        return blank;
    }
    private void editRecentDevice(String server, JSONObject item, boolean editGroups) {
        String id = item.optString("id");
        String title = RecentConnections.displayName(item);
        LinearLayout fields = column();
        fields.setPadding(dp(22), dp(12), dp(22), 0);
        fields.addView(text(editGroups ? title + " · ID " + id : "ID " + id, 13, false));
        EditText input = field(editGroups ? L10n.tr("新建分组（可选）") : item.optString("name", id), InputType.TYPE_CLASS_TEXT);
        Set<String> selected = RecentConnections.groups(item);
        if (editGroups) {
            addGroupChoices(fields, input, selected, RecentConnections.availableGroups(history.list(server)));
        } else {
            input.setText(title);
            input.setSelectAllOnFocus(true);
        }
        fields.addView(input, ui.size(-1, 48));
        ScrollView scroll = new ScrollView(this);
        scroll.addView(fields);
        new AlertDialog.Builder(this).setTitle(editGroups ? L10n.tr("修改分组") : L10n.tr("修改名称"))
            .setView(scroll).setNegativeButton(L10n.tr("取消"), null)
            .setPositiveButton(L10n.tr("保存"), (dialog, which) -> {
                String value = input.getText().toString().trim();
                if (editGroups) {
                    if (!value.isEmpty()) selected.add(value);
                    history.edit(server, id, null, selected);
                } else {
                    history.edit(server, id, value, null);
                }
                renderRecentConnections();
            }).show();
    }
    private void addGroupChoices(LinearLayout fields, EditText input, Set<String> selected, Set<String> groups) {
        CheckBox ungrouped = new CheckBox(this);
        ungrouped.setText(L10n.tr("未分组"));
        fields.addView(ungrouped);
        Runnable updateUngrouped = () -> ungrouped.setChecked(selected.isEmpty() && input.getText().toString().trim().isEmpty());
        List<CheckBox> choices = new ArrayList<>();
        for (String group : groups) {
            CheckBox choice = new CheckBox(this);
            choice.setText(group);
            choice.setChecked(selected.contains(group));
            choice.setOnClickListener(v -> {
                if (choice.isChecked()) selected.add(group);
                else selected.remove(group);
                updateUngrouped.run();
            });
            fields.addView(choice);
            choices.add(choice);
        }
        ungrouped.setOnClickListener(v -> {
            selected.clear();
            for (CheckBox choice : choices) choice.setChecked(false);
            input.setText("");
            updateUngrouped.run();
        });
        input.addTextChangedListener(new TextWatcher() {
            public void beforeTextChanged(CharSequence s, int start, int count, int after) {}
            public void onTextChanged(CharSequence s, int start, int before, int count) { updateUngrouped.run(); }
            public void afterTextChanged(Editable s) {}
        });
        updateUngrouped.run();
    }
    private void promptConnection(String id){
        promptConnection(id, connectViewOnly, false, false);
    }
    private void promptFileTransfer(String id){
        promptConnection(id, false, false, true);
    }
    private void promptPortForward(String id){
        promptConnection(id, false, true, false);
    }
    private void promptConnection(String id, boolean viewOnly, boolean tunnelOnly, boolean fileTransferOnly){
        promptConnection(id, viewOnly, tunnelOnly, fileTransferOnly, false, false);
    }
    private void promptConnection(String id, boolean viewOnly, boolean tunnelOnly, boolean fileTransferOnly,
                                  boolean remoteUpdateOnly, boolean extendedDisplayOnly){
        if (session != null || (passwordDialog != null && passwordDialog.isShowing()) ||
                (privacyDialog != null && privacyDialog.isShowing())) {
            if (remoteUpdateOnly && homeRemoteUpdate != null) homeRemoteUpdate.onPasswordSheetDismissedWithoutConnect();
            return;
        }
        hideKeyboard();
        final String target = id.matches("[0-9]{9}") ? id : NativeSession.directEndpoint(id);
        if (target.isEmpty()) {
            if (remote != null) { remote.setError(L10n.tr("请输入设备 ID、IP 或域名")); remote.requestFocus(); }
            if (remoteUpdateOnly && homeRemoteUpdate != null) homeRemoteUpdate.onPasswordSheetDismissedWithoutConnect();
            return;
        }
        if (remote != null && !remoteUpdateOnly && !target.equals(id())) remote.setText(formatId(target));
        if(!preferences.getBoolean("networkConsent",false)){
            consent(() -> connectOrPrompt(target, viewOnly, tunnelOnly, fileTransferOnly, remoteUpdateOnly, extendedDisplayOnly),
                    () -> { if (remoteUpdateOnly && homeRemoteUpdate != null) homeRemoteUpdate.onPasswordSheetDismissedWithoutConnect(); });
            return;
        }
        connectOrPrompt(target, viewOnly, tunnelOnly, fileTransferOnly, remoteUpdateOnly, extendedDisplayOnly);
    }
    static boolean isTemporaryPassword(String text) {
        if (text == null) return false;
        String value = text.trim();
        int len = value.length();
        if (len != 8 && len != 9) return false;
        if (len == 9 && value.charAt(4) != '-') return false;
        for (int i = 0; i < len; i++) {
            if (len == 9 && i == 4) continue;
            char ch = Character.toUpperCase(value.charAt(i));
            if ("23456789ABCDEFGHJKLMNPQRSTUVWXYZ".indexOf(ch) < 0) return false;
        }
        return true;
    }
    private void connectOrPrompt(String id, boolean viewOnly, boolean tunnelOnly, boolean fileTransferOnly,
                                 boolean remoteUpdateOnly, boolean extendedDisplayOnly){
        expectedHostKey=history.fingerprint(serverKey(),id);
        String stored;
        try{stored=history.password(serverKey(),id);}catch(Exception error){passwordSheet(id,L10n.tr("已保存密码无法读取，请重新输入"),true,viewOnly,tunnelOnly,fileTransferOnly,remoteUpdateOnly,extendedDisplayOnly);return;}
        if(!stored.isEmpty()){rememberPassword=true;begin(id,stored,true,viewOnly,tunnelOnly,fileTransferOnly,remoteUpdateOnly,extendedDisplayOnly);return;}
        boolean isFirstTime = history.find(serverKey(), id) == null;
        boolean remember = isFirstTime || history.remembersPassword(serverKey(), id);
        boolean hadSaved = !isFirstTime && history.remembersPassword(serverKey(), id);
        passwordSheet(id,hadSaved?L10n.tr("已保存的密码未能保留，请重新输入一次"):"",remember,viewOnly,tunnelOnly,fileTransferOnly,remoteUpdateOnly,extendedDisplayOnly);
    }
    private void consent(Runnable accepted){
        consent(accepted, null);
    }
    private void consent(Runnable accepted, Runnable cancelled){
        if(privacyDialog!=null&&privacyDialog.isShowing()){
            if (cancelled != null) cancelled.run();
            return;
        }
        final boolean[] didAccept = {false};
        Dialog dialog=new PrivacyConsentDialog(this,ui,()->{
            didAccept[0] = true;
            preferences.edit().putBoolean("networkConsent",true).apply();appUpdates.setEnabled(foreground);renderSignaling();ensureSignaling();syncLanDiscovery();accepted.run();
        });
        privacyDialog=dialog;
        dialog.setOnDismissListener(d->{
            if(privacyDialog==dialog)privacyDialog=null;
            if(!didAccept[0] && cancelled != null) cancelled.run();
        });
        dialog.show();
    }
    private void passwordSheet(String id,String error,boolean rememberDefault,boolean viewOnly,boolean tunnelOnly,boolean fileTransferOnly,boolean remoteUpdateOnly,boolean extendedDisplayOnly){
        Dialog dialog=new Dialog(this);passwordDialog=dialog;LinearLayout sheet=column();sheet.setPadding(dp(22),dp(10),dp(22),dp(22));sheet.setBackground(ui.background(ui.background,24));
        View handle=new View(this);handle.setBackground(ui.background(ui.mutedIcon,3));LinearLayout.LayoutParams hp=ui.size(36,5);hp.gravity=Gravity.CENTER;sheet.addView(handle,hp);ui.gap(sheet,20);
        String sheetTitle = tunnelOnly ? L10n.tr("端口转发")
                : fileTransferOnly ? L10n.tr("文件传输")
                : remoteUpdateOnly ? RemoteExtendedDisplay.bi("检查 / 远程升级", "Check / Remote Update")
                : extendedDisplayOnly ? RemoteExtendedDisplay.bi("作为拓展屏连接", "Connect as Extended Display")
                : L10n.tr("连接远程桌面");
        LinearLayout header=row(),titles=column();titles.addView(text(sheetTitle,22,true));ui.gap(titles,5);TextView subtitle=text(id.contains(":") ? id : L10n.format("对端 ID  {0}",id),15,false);subtitle.setTextColor(ui.secondary);titles.addView(subtitle);header.addView(titles,new LinearLayout.LayoutParams(0,-2,1));header.addView(ui.iconButton("close",L10n.tr("关闭"),dialog::dismiss),ui.size(36,36));sheet.addView(header);ui.gap(sheet,18);
        if(!error.isEmpty()&&!id.contains(":"))sheet.addView(ui.action(L10n.tr("复制最近故障信息"),ui.blue,()->copyDiagnostics(true)));
        LinearLayout passwordRow=row();ui.card(passwordRow,10);EditText password=field(L10n.tr(id.contains(":") ? "IP 直连密码" : "访问密码"),InputType.TYPE_CLASS_TEXT|InputType.TYPE_TEXT_VARIATION_PASSWORD);password.setBackgroundColor(Color.TRANSPARENT);password.setSaveEnabled(false);password.setImportantForAutofill(View.IMPORTANT_FOR_AUTOFILL_NO);passwordRow.addView(password,new LinearLayout.LayoutParams(0,dp(50),1));
        View eye=ui.iconButton("eye",L10n.tr("显示密码"),()->{boolean hidden=password.getTransformationMethod()!=null;password.setTransformationMethod(hidden?null:PasswordTransformationMethod.getInstance());password.setSelection(password.length());});passwordRow.addView(eye,ui.size(44,44));sheet.addView(passwordRow);ui.gap(sheet,18);
        LinearLayout save=row(),saveText=column();saveText.addView(text(L10n.tr("保存密码"),15,true));ui.gap(saveText,3);TextView security=text(L10n.tr("密码将加密保存在本机 Android Keystore 中"),11,false);security.setTextColor(ui.secondary);saveText.addView(security);save.addView(saveText,new LinearLayout.LayoutParams(0,-2,1));Switch remember=new Switch(this);remember.setContentDescription(L10n.tr("保存密码"));save.addView(remember);sheet.addView(save);
        remember.setChecked(rememberDefault);
        final boolean[] userRememberChoice = { rememberDefault };
        final boolean[] updatingRemember = { false };
        remember.setOnCheckedChangeListener((btn, checked) -> {
            if (!updatingRemember[0]) userRememberChoice[0] = checked;
        });
        password.addTextChangedListener(new TextWatcher() {
            public void beforeTextChanged(CharSequence s, int start, int count, int after) {}
            public void onTextChanged(CharSequence s, int start, int before, int count) {
                boolean temp = isTemporaryPassword(s.toString());
                updatingRemember[0] = true;
                if (temp) {
                    remember.setChecked(false);
                    remember.setEnabled(false);
                    security.setText(L10n.tr("此设备不会保存临时密码"));
                    security.setTextColor(ui.warning);
                } else {
                    remember.setEnabled(true);
                    remember.setChecked(userRememberChoice[0]);
                    security.setText(L10n.tr("密码将加密保存在本机 Android Keystore 中"));
                    security.setTextColor(ui.secondary);
                }
                updatingRemember[0] = false;
            }
            public void afterTextChanged(Editable s) {}
        });
        ui.gap(sheet,18);TextView connect=ui.primary(L10n.tr("连接"),()->{
            if (!dialog.isShowing() || session != null) return;
            String secret=password.getText().toString();if(secret.isEmpty()||secret.length()>128||secret.contains("@")||(id.contains(":")&&!secret.matches("[a-zA-Z0-9]{6}"))){password.setError(L10n.tr("请输入有效访问密码"));return;}
            rememberPassword = remember.isChecked() && !isTemporaryPassword(secret);password.setText("");dialog.dismiss();begin(id,secret,false,viewOnly,tunnelOnly,fileTransferOnly,remoteUpdateOnly,extendedDisplayOnly);
        });connect.setContentDescription(L10n.tr("确认连接"));sheet.addView(connect,ui.size(-1,48));
        ScrollView scroll=new ScrollView(this);scroll.addView(sheet);
        // This floating dialog uses window-managed IME resizing on all supported APIs.
        @SuppressWarnings("deprecation") int resizeMode=WindowManager.LayoutParams.SOFT_INPUT_ADJUST_RESIZE;
        dialog.setContentView(scroll);Window window=dialog.getWindow();if(window!=null){window.addFlags(WindowManager.LayoutParams.FLAG_SECURE);window.setBackgroundDrawableResource(android.R.color.transparent);window.setSoftInputMode(resizeMode);window.setDimAmount(.22f);}dialog.show();sizePasswordDialog();password.requestFocus();if(!error.isEmpty())password.setError(error);
        dialog.setOnDismissListener(d->{
            password.setText("");
            if(passwordDialog==dialog)passwordDialog=null;
            if(remoteUpdateOnly&&homeRemoteUpdate!=null)homeRemoteUpdate.onPasswordSheetDismissedWithoutConnect();
        });
    }
    private void sizePasswordDialog(){
        if(passwordDialog==null||passwordDialog.getWindow()==null)return;
        int width=getResources().getConfiguration().screenWidthDp;
        Window window=passwordDialog.getWindow();window.setLayout(width>=600?dp(Math.min(520,width-48)):-1,-2);
        window.setGravity(width>=600?Gravity.CENTER:Gravity.BOTTOM);
    }
    private String expectedHostKey = "";
    private void scrubActiveSessionSecret() {
        if (activeSessionSecret != null) {
            Arrays.fill(activeSessionSecret, '\0');
            activeSessionSecret = null;
        }
        activeSessionSavedCredential = false;
    }
    private void begin(String id,String secret,boolean saved,boolean viewOnly,boolean tunnelOnly,boolean fileTransferOnly,boolean remoteUpdateOnly,boolean extendedDisplayOnly){
        if (session != null) {
            if (remoteUpdateOnly && homeRemoteUpdate != null) homeRemoteUpdate.onPasswordSheetDismissedWithoutConnect();
            return;
        }
        userInitiatedDisconnect = false;
        cancelSessionAutoReconnect();
        if (lanDiscovery != null) lanDiscovery.stop();
        lastFailedRemote = "";
        if (remoteUpdateReconnect.isActive() && !remoteUpdateReconnect.matches(serverKey(), id)) {
            cancelRemoteUpdateReconnect();
        }
        boolean noScreen = tunnelOnly || fileTransferOnly || remoteUpdateOnly;
        boolean extDisplay = !noScreen && extendedDisplayOnly;
        videoWidth=videoHeight=0;enteredPictureInPicture=false;
        pictureInPicture.disconnect();updatePictureInPicture();
        remoteServiceAvailable=false;
        privacyRestoreTracker.resetSession();
        resetRemoteVersionCheck();
        sessionDefaults = defaultsForDevice(id);
        resetVideoSettings();
        scrubActiveSessionSecret();
        if (secret != null && !secret.isEmpty()) activeSessionSecret = secret.toCharArray();
        activeSessionSavedCredential = saved;
        previewCapture=(noScreen || extDisplay)?null:previews.begin(serverKey(),id);previewCopying=false;previewAttempts=0;
        connectedRemote=id;pendingPassword=rememberPassword?secret:"";ready=false;muted=false;selectedDisplay=0;hostPlatform="";keyboardProfile="";mappedKeys.clear();mappedShortcuts.clear();remoteClipboard="";displays=new JSONArray();
        if (!remoteUpdateOnly) preferences.edit().putString("lastRemote",id).apply();
        if (!id.contains(":")) {
            ensureSignaling();
            if(signaling==null){
                pendingPassword="";
                if (remoteUpdateOnly && homeRemoteUpdate != null) homeRemoteUpdate.dismissAndCleanup();
                toast(L10n.tr("请先完成联网授权"));
                return;
            }
        }
        if (extDisplay) {
            String extHostKey = extendedDisplayHostKey(id);
            if (extendedDisplayConfig == null || !extHostKey.equals(extendedDisplayConfigHostKey)) {
                extendedDisplayConfig = RemoteExtendedDisplay.Config.load(preferences, this, extHostKey);
                extendedDisplayConfigHostKey = extHostKey;
            }
            extendedDisplayStatus = null;
            extendedDisplayStartSent = false;
            extendedDisplayStopping = false;
            extendedDisplayInstallPending = false;
        }
        session=new NativeSession(this,host,port,id,secret,this);
        session.setTunnelOnly(tunnelOnly);
        session.setFileTransferOnly(fileTransferOnly);
        session.setRemoteUpdateOnly(remoteUpdateOnly);
        session.setExtendedDisplayOnly(extDisplay);
        session.setViewOnly(extDisplay ? !extendedDisplayConfig.allowInput : (!noScreen && viewOnly));
        session.windowsUnlockEnabled = rememberPassword && !noScreen && !extDisplay;
        session.setUnlockForeground(foreground && resumed && !noScreen && !extDisplay);
        session.expectedKey=expectedHostKey;session.savedCredential=saved;
        session.setAudioVolume(preferences.getInt(NativeSession.AUDIO_VOLUME_PREFERENCE, 100) / 100.0f);
        if (remoteUpdateOnly) {
            if (homeRemoteUpdate != null) homeRemoteUpdate.onHeadlessSessionStarted();
        } else {
            showProgress();
        }
        session.start();
        NativeSession.logDiagnosticEvent("session-start mode="
                + (extDisplay ? "ext-display" : tunnelOnly ? "tunnel" : fileTransferOnly ? "files"
                : remoteUpdateOnly ? "update" : viewOnly ? "view-only" : "desktop")
                + " direct=" + id.contains(":"));
        if(signalState==1)session.connectAs(localIdentity);
    }
    private void showProgress(){
        Dialog dialog=new Dialog(this);progressDialog=dialog;LinearLayout card=column();ui.card(card,24);card.setGravity(Gravity.CENTER_HORIZONTAL);LinearLayout body=column();body.setGravity(Gravity.CENTER);body.setPadding(dp(26),dp(24),dp(26),dp(20));
        ProgressBar spinner=new ProgressBar(this);spinner.setIndeterminateTintList(ColorStateList.valueOf(ui.blue));body.addView(spinner,ui.size(34,34));ui.gap(body,14);TextView title=text(L10n.tr("正在连接"),20,true);title.setGravity(Gravity.CENTER);body.addView(title);ui.gap(body,6);status=text(L10n.tr(connectedRemote.contains(":") ? "正在建立安全连接…" : "正在连接信令服务器…"),14,false);status.setGravity(Gravity.CENTER);status.setTextColor(ui.secondary);status.setMinHeight(dp(36));body.addView(status);card.addView(body,ui.size(-1,-2));ui.divider(card);card.addView(ui.action(L10n.tr("取消连接"),ui.red,()->{userInitiatedDisconnect=true;end("");}),ui.size(-1,46));
        dialog.setContentView(card);dialog.setCanceledOnTouchOutside(false);dialog.setOnCancelListener(d->{userInitiatedDisconnect=true;end("");});Window w=dialog.getWindow();if(w!=null){w.setBackgroundDrawableResource(android.R.color.transparent);w.setDimAmount(.08f);}dialog.show();if(w!=null)w.setLayout(dp(292),-2);
    }
    private void applySessionOrientation() {
        if (session != null && session.isExtendedDisplayOnly()) {
            if (!isInMultiWindowMode()) {
                int landscape = ActivityInfo.SCREEN_ORIENTATION_SENSOR_LANDSCAPE;
                if (getRequestedOrientation() != landscape) setRequestedOrientation(landscape);
            }
            return;
        }
        RemoteOrientation.apply(this, sessionDefaults, preferences, !isTablet() && !isInMultiWindowMode());
    }

    private String extendedDisplayHostKey(String remoteId) {
        return RemoteExtendedDisplay.hostStorageKey(serverKey(), remoteId);
    }

    private String nextExtendedDisplayRequestId() {
        extendedDisplayRequestSeq++;
        return "and-" + extendedDisplayRequestSeq;
    }

    private void cancelExtendedDisplayStopTimeout() {
        if (extendedDisplayStopTimeout != null) {
            mainHandler.removeCallbacks(extendedDisplayStopTimeout);
            extendedDisplayStopTimeout = null;
        }
    }

    private void dismissExtendedDisplayAlert() {
        if (extendedDisplayAlertDialog != null) {
            extendedDisplayAlertDialog.dismiss();
            extendedDisplayAlertDialog = null;
        }
    }

    private void extendedDisplayScreen() {
        String hostKey = extendedDisplayHostKey(connectedRemote);
        if (extendedDisplayConfig == null || !hostKey.equals(extendedDisplayConfigHostKey)) {
            extendedDisplayConfig = RemoteExtendedDisplay.Config.load(preferences, this, hostKey);
            extendedDisplayConfigHostKey = hostKey;
        }
        if (session != null && extendedDisplayConfig != null) {
            session.setViewOnly(!extendedDisplayConfig.allowInput);
        }
        installRoot("session", true);
        applySessionOrientation();
        video = new RemoteVideoView(this, session);
        cursorChanged(session.cursorShape, session.cursorBitmap, true);
        video.setSessionGestureExclusion(!isInMultiWindowMode() && !isInPictureInPictureMode());
        video.setRelative(false);
        video.setFixedPicture(true);
        if (extendedDisplayConfig != null && extendedDisplayConfig.refreshRate > 0) {
            video.setStreamFrameRate(extendedDisplayConfig.refreshRate);
        }
        FrameLayout videoParent = videoLayer != null ? videoLayer : safeArea;
        videoParent.addView(video, 0, new FrameLayout.LayoutParams(-1, -1));
        extendedDisplayOverlay = new ExtendedDisplayOverlayView(
                this, ui, extendedDisplayConfig, new ExtendedDisplayOverlayView.Callbacks() {
                    @Override public void onChangePlacement(int placement) {
                        if (extendedDisplayConfig == null) return;
                        extendedDisplayConfig.placement = placement;
                        extendedDisplayConfig.clearCustomPosition();
                        extendedDisplayConfig.save(preferences, extendedDisplayHostKey(connectedRemote));
                        sendExtendedDisplayLayoutUpdate();
                    }
                    @Override public void onToggleAllowInput(boolean allowInput) {
                        if (extendedDisplayConfig == null) return;
                        extendedDisplayConfig.allowInput = allowInput;
                        extendedDisplayConfig.save(preferences, extendedDisplayHostKey(connectedRemote));
                        if (session != null) session.setViewOnly(!allowInput);
                        if (!allowInput) {
                            releaseKeys();
                            if (video != null) video.releaseMouse();
                        }
                        if (video != null) video.refreshCursorVisibility();
                        syncKeyboardCapture();
                        sendExtendedDisplayLayoutUpdate();
                    }
                    @Override public void onDisconnect() {
                        disconnectExtendedDisplay();
                    }
                });
        root.addView(extendedDisplayOverlay, new LinearLayout.LayoutParams(-1, -1));
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        if (extendedDisplayStatus != null) {
            extendedDisplayOverlay.applyStatus(extendedDisplayStatus);
        }
        if (videoWidth > 0 && videoHeight > 0) {
            video.videoSize(videoWidth, videoHeight, 0);
            extendedDisplayOverlay.onVideoSize(videoWidth, videoHeight);
        }
        syncKeyboardCapture();
    }

    private void sendExtendedDisplayStart() {
        if (session == null || session.isClosed() || !ready || !session.isExtendedDisplayOnly()) return;
        String hostKey = extendedDisplayHostKey(connectedRemote);
        RemoteExtendedDisplay.Config cfg = (extendedDisplayConfig != null && hostKey.equals(extendedDisplayConfigHostKey))
                ? extendedDisplayConfig : RemoteExtendedDisplay.Config.load(preferences, this, hostKey);
        extendedDisplayConfig = cfg;
        extendedDisplayConfigHostKey = hostKey;
        session.setViewOnly(!cfg.allowInput);
        syncKeyboardCapture();
        if (extendedDisplayOverlay != null) {
            extendedDisplayOverlay.setLoadingMessage(RemoteExtendedDisplay.bi(
                    "正在创建 Windows 虚拟拓展屏…", "Creating Windows virtual extended display…"));
        }
        session.sendExtendedDisplayCommand(
                RemoteExtendedDisplay.ACTION_START, nextExtendedDisplayRequestId(),
                cfg.placement, cfg.width, cfg.height, cfg.refreshRate, cfg.dpiPercent,
                cfg.allowInput, cfg.hasCustomPosition, cfg.customLeft, cfg.customTop, null);
    }

    private void sendExtendedDisplayLayoutUpdate() {
        if (session == null || session.isClosed() || !ready || !session.isExtendedDisplayOnly()) return;
        RemoteExtendedDisplay.Config cfg = extendedDisplayConfig;
        if (cfg == null) return;
        session.sendExtendedDisplayCommand(
                RemoteExtendedDisplay.ACTION_UPDATE_LAYOUT, nextExtendedDisplayRequestId(),
                cfg.placement, cfg.width, cfg.height, cfg.refreshRate, cfg.dpiPercent,
                cfg.allowInput, cfg.hasCustomPosition, cfg.customLeft, cfg.customTop, null);
    }

    private void sendExtendedDisplayInstallDriver() {
        if (session == null || session.isClosed() || !ready || !session.isExtendedDisplayOnly()) return;
        String hostKey = extendedDisplayHostKey(connectedRemote);
        RemoteExtendedDisplay.Config cfg = extendedDisplayConfig != null
                ? extendedDisplayConfig : RemoteExtendedDisplay.Config.load(preferences, this, hostKey);
        extendedDisplayInstallPending = true;
        if (extendedDisplayOverlay != null) {
            extendedDisplayOverlay.setLoadingMessage(RemoteExtendedDisplay.bi(
                    "正在请求宿主机安装虚拟显示器驱动…", "Installing virtual display driver on host…"));
        }
        session.sendExtendedDisplayCommand(
                RemoteExtendedDisplay.ACTION_INSTALL_DRIVER, nextExtendedDisplayRequestId(),
                cfg.placement, 0, 0, 0, 0, false, null);
    }

    private void disconnectExtendedDisplay() {
        userInitiatedDisconnect = true;
        dismissExtendedDisplayAlert();
        NativeSession target = session;
        if (target == null || target.isClosed() || !ready || !target.isExtendedDisplayOnly()) {
            end("");
            return;
        }
        if (extendedDisplayStopping) {
            cancelExtendedDisplayStopTimeout();
            end("");
            return;
        }
        extendedDisplayStopping = true;
        if (extendedDisplayOverlay != null) {
            extendedDisplayOverlay.setLoadingMessage(RemoteExtendedDisplay.bi(
                    "正在退出拓展屏…", "Exiting extended display…"));
        }
        int placement = extendedDisplayConfig != null
                ? extendedDisplayConfig.placement : RemoteExtendedDisplay.PLACEMENT_RIGHT;
        target.sendExtendedDisplayCommand(
                RemoteExtendedDisplay.ACTION_STOP, nextExtendedDisplayRequestId(),
                placement, 0, 0, 0, 0, false, null);
        cancelExtendedDisplayStopTimeout();
        extendedDisplayStopTimeout = () -> {
            extendedDisplayStopTimeout = null;
            if (session == target) end("");
        };
        mainHandler.postDelayed(extendedDisplayStopTimeout, 250L);
    }

    private void showExtendedDisplayUnsupportedDialog() {
        dismissExtendedDisplayAlert();
        String message = "windows".equals(hostPlatform)
                ? RemoteExtendedDisplay.bi(
                        "远端 Windows 宿主机版本过低，请先升级被控端至最新版本后再使用拓展屏模式。",
                        "The remote Windows host version is too old. Please update the host first.")
                : RemoteExtendedDisplay.bi(
                        "当前拓展屏模式仅支持 Windows 宿主机。",
                        "Extended display mode currently supports Windows hosts only.");
        AlertDialog dialog = new AlertDialog.Builder(this)
                .setTitle(RemoteExtendedDisplay.bi("宿主机不支持拓展屏", "Extended Display Unsupported"))
                .setMessage(message)
                .setCancelable(false)
                .setPositiveButton(L10n.tr("确定"), (d, w) -> end(""))
                .create();
        extendedDisplayAlertDialog = dialog;
        dialog.setOnDismissListener(d -> { if (extendedDisplayAlertDialog == dialog) extendedDisplayAlertDialog = null; });
        dialog.show();
    }

    private void showExtendedDisplayDriverDialog(RemoteExtendedDisplay.Status status) {
        dismissExtendedDisplayAlert();
        String title = status.state == RemoteExtendedDisplay.State.DRIVER_MISSING
                ? RemoteExtendedDisplay.bi("宿主机缺少虚拟显示器驱动", "Virtual Display Driver Missing")
                : RemoteExtendedDisplay.bi("需要宿主机管理员权限", "Administrator Permission Required");
        String body = RemoteExtendedDisplay.statusReasonMessage(status) + "\n\n"
                + RemoteExtendedDisplay.bi(
                        "点击「一键安装驱动」将请求 Windows 宿主机自动安装虚拟显示器驱动（若未安装系统服务，宿主机端可能会弹出 UAC 授权提示）。",
                        "Tap Install Driver to ask the Windows host to install the virtual display driver automatically (a UAC prompt may appear on the host if the system service is not installed).");
        AlertDialog dialog = new AlertDialog.Builder(this)
                .setTitle(title)
                .setMessage(body)
                .setCancelable(false)
                .setNegativeButton(L10n.tr("断开连接"), (d, w) -> disconnectExtendedDisplay())
                .setPositiveButton(RemoteExtendedDisplay.bi("一键安装驱动", "Install Driver"),
                        (d, w) -> sendExtendedDisplayInstallDriver())
                .create();
        extendedDisplayAlertDialog = dialog;
        dialog.setOnDismissListener(d -> { if (extendedDisplayAlertDialog == dialog) extendedDisplayAlertDialog = null; });
        dialog.show();
    }

    private void showExtendedDisplayErrorDialog(String message) {
        dismissExtendedDisplayAlert();
        AlertDialog dialog = new AlertDialog.Builder(this)
                .setTitle(RemoteExtendedDisplay.bi("拓展屏启动失败", "Extended Display Failed"))
                .setMessage(message)
                .setCancelable(false)
                .setNegativeButton(L10n.tr("断开连接"), (d, w) -> disconnectExtendedDisplay())
                .setPositiveButton(L10n.tr("重试"), (d, w) -> sendExtendedDisplayStart())
                .create();
        extendedDisplayAlertDialog = dialog;
        dialog.setOnDismissListener(d -> { if (extendedDisplayAlertDialog == dialog) extendedDisplayAlertDialog = null; });
        dialog.show();
    }

    @Override public void onExtendedDisplayStatus(RemoteExtendedDisplay.Status status) {
        if (session == null || !session.isExtendedDisplayOnly() || status == null) return;
        extendedDisplayStatus = status;
        if (extendedDisplayStopping && status.state == RemoteExtendedDisplay.State.IDLE) {
            cancelExtendedDisplayStopTimeout();
            end("");
            return;
        }
        if (extendedDisplayInstallPending && status.state == RemoteExtendedDisplay.State.IDLE
                && (status.reason == null || status.reason.isEmpty())) {
            extendedDisplayInstallPending = false;
            sendExtendedDisplayStart();
            return;
        }
        if (status.state != RemoteExtendedDisplay.State.PROVISIONING) {
            extendedDisplayInstallPending = false;
        }
        if (extendedDisplayOverlay != null) {
            extendedDisplayOverlay.applyStatus(status);
        }
        if (status.state == RemoteExtendedDisplay.State.ACTIVE) {
            dismissExtendedDisplayAlert();
            String hostKey = extendedDisplayHostKey(connectedRemote);
            if (extendedDisplayConfig == null) {
                extendedDisplayConfig = RemoteExtendedDisplay.Config.load(preferences, this, hostKey);
                extendedDisplayConfigHostKey = hostKey;
            }
            extendedDisplayConfig.applyActiveStatus(status, this);
            extendedDisplayConfig.save(preferences, hostKey);
            session.setViewOnly(!status.allowInput);
            if (!status.allowInput) {
                releaseKeys();
                if (video != null) video.releaseMouse();
            }
            syncKeyboardCapture();
            if (video != null) {
                video.refreshCursorVisibility();
                if (status.refreshRate > 0) video.setStreamFrameRate(status.refreshRate);
            }
        } else if (status.state == RemoteExtendedDisplay.State.DRIVER_MISSING
                || status.state == RemoteExtendedDisplay.State.REQUIRES_ELEVATION) {
            showExtendedDisplayDriverDialog(status);
        } else if (status.state == RemoteExtendedDisplay.State.FAILED) {
            showExtendedDisplayErrorDialog(RemoteExtendedDisplay.statusReasonMessage(status));
        }
    }

    @Override public void extendedDisplayFailed(String requestId) {
        if (session == null || !session.isExtendedDisplayOnly() || extendedDisplayStopping) return;
        toast(L10n.tr("指令发送失败，请重试"));
    }

    private void sessionScreen(){
        installRoot("session",true);
        applySessionOrientation();
        final RemoteVideoView sessionVideo = new RemoteVideoView(this,videoSessionAdapter,HuaweiHonorInputCompat.isSupportedDevice());
        video = sessionVideo;
        if (session != null) cursorChanged(session.cursorShape, session.cursorBitmap, true);
        sessionVideo.setSessionGestureExclusion(!isInMultiWindowMode() && !isInPictureInPictureMode());
        sessionVideo.setRelative(sessionDefaults.getBoolean("relativeMouse",true));
        sessionVideo.setPointerSensitivity(sessionDefaults.getFloat(
                RemoteVideoView.POINTER_SENSITIVITY_KEY, RemoteVideoView.DEFAULT_POINTER_SENSITIVITY));
        sessionVideo.setTouchLoupeEnabled(sessionDefaults.getBoolean(RemoteVideoView.TOUCH_LOUPE_KEY, false));
        sessionVideo.setPointerFingerOffsetEnabled(sessionDefaults.getBoolean(RemoteVideoView.POINTER_FINGER_OFFSET_KEY, false));
        VirtualMousePreference virtualMousePreference = new VirtualMousePreference(sessionDefaults);
        sessionVideo.setMouseBarMode(virtualMousePreference.mode());
        sessionVideo.setInvertWheel(sessionDefaults.getBoolean(VirtualMousePreference.INVERT_WHEEL_KEY, false));
        sessionVideo.setFixedPicture(sessionDefaults.getBoolean(FIXED_PICTURE, false));
        // Video, GamePad and VirtualMouseBar share videoLayer (edge-to-edge full-bleed or
        // cutout-avoided), while controls live in safeArea inside the display cutout safe region.
        FrameLayout videoParent = videoLayer != null ? videoLayer : safeArea;
        videoParent.addView(sessionVideo, 0, new FrameLayout.LayoutParams(-1, -1));
        controls=new SessionControls(this,ui,inset -> {
            if (video != sessionVideo || sessionVideo == null) return;
            int extra = Math.max(0, (safeArea != null ? safeArea.getPaddingBottom() : 0)
                    - (videoLayer != null ? videoLayer.getPaddingBottom() : 0));
            sessionVideo.setKeyboardInset(inset > 0 ? inset + extra : 0);
        },new SessionControls.Actions(){
            public void disconnect(){confirmDisconnect();}
            public void display(){MainActivity.this.selectDisplay();}
            public void selectDisplay(int displayIndex){switchDisplayTo(displayIndex);}
            public List<String> displayNames(){return buildDisplayLabels();}
            public int selectedDisplayIndex(){return selectedDisplay;}
            public void applyVideoPreset(RemoteVideoSettings.Preset preset){
                updateVideoSettings(videoSettings.presetValues(preset),
                        RemoteVideoSettings.SAVE_QUALITY | RemoteVideoSettings.SAVE_FRAME_RATE | RemoteVideoSettings.SAVE_PREFERENCE);
            }
            public RemoteOrientation.Mode orientationMode(){return RemoteOrientation.mode(sessionDefaults, preferences);}
            public void setOrientationMode(RemoteOrientation.Mode mode){
                RemoteOrientation.setMode(sessionDefaults, mode);
                applySessionOrientation();
                if(controls!=null)controls.setOrientationMode(mode);
            }
            public boolean cutoutFullScreen(){return isCutoutFullScreen();}
            public void setCutoutFullScreen(boolean enabled){
                preferences.edit().putBoolean(CUTOUT_FULLSCREEN, enabled).apply();
                if(controls!=null)controls.setCutoutFullScreen(enabled);
                applySystemBars();
                if(safeArea!=null)safeArea.requestApplyInsets();
            }
            public float pointerSensitivity(){
                return sessionDefaults.getFloat(RemoteVideoView.POINTER_SENSITIVITY_KEY, RemoteVideoView.DEFAULT_POINTER_SENSITIVITY);
            }
            public void setPointerSensitivity(float value){
                sessionDefaults.edit().putFloat(RemoteVideoView.POINTER_SENSITIVITY_KEY, value).apply();
                if(video!=null)video.setPointerSensitivity(value);
            }
            public boolean touchLoupeEnabled(){
                return sessionDefaults.getBoolean(RemoteVideoView.TOUCH_LOUPE_KEY, false);
            }
            public void setTouchLoupeEnabled(boolean enabled){
                sessionDefaults.edit().putBoolean(RemoteVideoView.TOUCH_LOUPE_KEY, enabled).apply();
                if(video!=null)video.setTouchLoupeEnabled(enabled);
            }
            public boolean pointerFingerOffsetEnabled(){
                return sessionDefaults.getBoolean(RemoteVideoView.POINTER_FINGER_OFFSET_KEY, false);
            }
            public void setPointerFingerOffsetEnabled(boolean enabled){
                sessionDefaults.edit().putBoolean(RemoteVideoView.POINTER_FINGER_OFFSET_KEY, enabled).apply();
                if(video!=null)video.setPointerFingerOffsetEnabled(enabled);
            }
            public boolean clipboardAutoSync(){return preferences.getBoolean(CLIPBOARD_AUTO_SYNC, false);}
            public void setClipboardAutoSync(boolean enabled){
                preferences.edit().putBoolean(CLIPBOARD_AUTO_SYNC, enabled).apply();
                if(ready && session != null && !session.isClosed() && !session.isViewOnly()){
                    if(enabled)updateClipboardFocus();
                    session.clipboardSync.setEnabled(enabled);
                }
                if(controls!=null)controls.refreshSessionControls();
            }
            public int audioVolumePercent(){return preferences.getInt(NativeSession.AUDIO_VOLUME_PREFERENCE, 100);}
            public void setAudioVolumePercent(int percent){
                int clamped = Math.max(0, Math.min(100, percent));
                preferences.edit().putInt(NativeSession.AUDIO_VOLUME_PREFERENCE, clamped).apply();
                if(session!=null)session.setAudioVolume(clamped / 100.0f);
                if(clamped == 0 && !muted){
                    muted = true;
                    if(session!=null)session.control(2, 0);
                    if(controls!=null)controls.setMuted(true);
                }else if(clamped > 0 && muted){
                    muted = false;
                    if(session!=null)session.control(2, 1);
                    if(controls!=null)controls.setMuted(false);
                }
                if(controls!=null)controls.setAudioVolumePercent(clamped);
            }
            public void restartRemoteHost(){MainActivity.this.restartRemoteHost();}
            public void reconnectNow(){triggerManualSessionReconnect();}
            public void exitAfterDisconnect(){userInitiatedDisconnect=true;cancelSessionAutoReconnect();end("");}
            public void requestRemoteUnlock(){if(ready&&session!=null)session.requestManualRemoteUnlock();}
            public void clipboard(){MainActivity.this.clipboard();}
            public void sendFile(){chooseFile();}public void saveFile(java.io.File file){saveReceivedFile(file);}public void secureAttention(){MainActivity.this.secureAttention();}
            public boolean layoutTextEnabled(){
                return useLayoutText() && session != null && !session.prefersImeKeys() && !physicalKeyboard.hasShortcutModifier();
            }
            public void releasePhysicalKeys(){ releaseKeys(); }
            public void keyboardMapping() {
                if (controls == null) return;
                new KeyboardMappingDialog(MainActivity.this, preferences, mappingKey(false), mappingKey(true),
                        "macos".equals(hostPlatform), controls.swapMacCtrlCmd(), MainActivity.this::loadKeyboardMapping).show();
            }
            public boolean preImeKey(KeyEvent event){ return forwardRemoteKey(event, true); }
            public void toggleMicrophone(){MainActivity.this.toggleMicrophone();}
            public void toggleHostAudio(){if(ready&&session!=null)session.toggleHostAudioMute();}
            public void togglePrivacy(){
                if(!ready||session==null)return;
                boolean willEnable=!session.privacyScreen.active();
                if(session.togglePrivacy())privacyRestoreTracker.onUserAction(willEnable);
            }
            public void portForward(){showPortForwardDialog();}
            public void lockWorkstation(){MainActivity.this.lockWorkstation();}
            public void toggleGamepadPassthrough(boolean enabled){if(physicalGamepad!=null)physicalGamepad.setPassthroughEnabled(enabled);}
            public void toggleGamepadRumble(boolean enabled){if(physicalGamepad!=null)physicalGamepad.setRumbleEnabled(enabled);}
            public boolean isGamepadPassthroughEnabled(){return physicalGamepad!=null&&physicalGamepad.isPassthroughEnabled();}
            public boolean isGamepadRumbleEnabled(){return physicalGamepad!=null&&physicalGamepad.isRumbleEnabled();}
            public int connectedGamepadCount(){return physicalGamepad==null?0:physicalGamepad.connectedGamepadCount();}
            public List<String> connectedGamepadNames(){return physicalGamepad==null?java.util.Collections.emptyList():physicalGamepad.connectedGamepadNames();}
            public void displayDpi(int dpiPercent){updateDisplayDpi(dpiPercent);}
            public void triggerRemoteUpdate(){MainActivity.this.triggerRemoteUpdate();}
            public void cancelRemoteUpdateReconnect(){MainActivity.this.cancelRemoteUpdateReconnect();}
            public void dismissRemoteUpdateBanner(){MainActivity.this.dismissRemoteUpdateBanner();}
            public void toggleAutoMatchResolution(boolean enabled){MainActivity.this.toggleAutoMatchResolution(enabled);}
            public void key(int code){sendKeyChord(code);}
            public boolean textEdit(int count,String value){return sendTextEdit(count,value);}
            public void chord(int code,int[] modifiers){sendKeyChord(code,modifiers);}public void shortcut(int code){MainActivity.this.shortcut(code);}public void text(String value){sendText(value);}
            public void mute(){muted=!muted;if(session!=null)session.control(2,muted?0:1);if(controls!=null)controls.setMuted(muted);}
            public void mouse(){
                boolean currentRelative = workstationAutoSwitchedMode ? true : sessionDefaults.getBoolean("relativeMouse",true);
                boolean relative = !currentRelative;
                workstationAutoSwitchedMode = false;
                sessionDefaults.edit().putBoolean("relativeMouse",relative).apply();
                if(video!=null)video.setRelative(relative);
                if(controls!=null)controls.setRelative(relative);
            }
            public void virtualMouse(){if(controls!=null)controls.setVirtualMouseVisible(virtualMousePreference.toggle());}
            public boolean autoRotate() { return RemoteOrientation.enabled(sessionDefaults, preferences); }
            public void setAutoRotate(boolean enabled) {
                RemoteOrientation.setEnabled(MainActivity.this, sessionDefaults, enabled);
                applySessionOrientation();
            }
            public void displayResolution(RemoteDisplayResolutions.Mode mode){updateDisplayResolution(mode);}
            public void videoSettings(int field, int value) {
                RemoteVideoSettings.Values old = MainActivity.this.videoSettings.selection;
                RemoteVideoSettings.Values requested = new RemoteVideoSettings.Values(
                        field == 0 ? value : old.quality, field == 1 ? value : old.frameRate,
                        field == 2 ? value : old.preference);
                int saveFields = field == 0 ? RemoteVideoSettings.SAVE_QUALITY
                        : field == 1 ? RemoteVideoSettings.SAVE_FRAME_RATE : RemoteVideoSettings.SAVE_PREFERENCE;
                updateVideoSettings(requested, saveFields);
            }
            public void retryVideoSettings() {
                if (videoSettings.failed) updateVideoSettings(videoSettings.lastRequested, videoSettings.lastSaveFields);
            }
        });
        final SessionControls sessionControls = controls;
        sessionControls.setHostPlatform(hostPlatform);
        sessionControls.setRelative(sessionDefaults.getBoolean("relativeMouse",true));
        sessionControls.setMuted(muted);
        sessionControls.setAudioVolumePercent(preferences.getInt(NativeSession.AUDIO_VOLUME_PREFERENCE, 100));
        sessionControls.setCutoutFullScreen(isCutoutFullScreen());
        sessionControls.setOrientationMode(RemoteOrientation.mode(sessionDefaults, preferences));
        sessionControls.setDisplayList(buildDisplayLabels(), selectedDisplay);
        sessionControls.videoSettings(videoSettings);
        sessionControls.displayResolutions(displayResolutions,selectedDisplay);
        sessionControls.displayDpi(displayDpi,selectedDisplay);
        sessionControls.autoMatchResolution(autoMatchResolution);
        if (session != null) sessionControls.setScreenLockState(session.screenLockState());
        sessionControls.setUnlockDialogShowing(windowsUnlockDialog!=null);
        root.addView(sessionControls,new LinearLayout.LayoutParams(-1,-1));
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        sessionControls.setVirtualMouseVisible(virtualMousePreference.visible());
        sessionControls.attachGamePad(session,sessionVideo,sessionDefaults);
        workstationActive = false;
        workstationAutoSwitchedMode = false;
        updateExternalPeripherals(false);
        renderRemoteUpdateUi();
        sessionVideo.videoBottomChanged = bottom -> {
            if (controls == sessionControls && sessionControls != null) sessionControls.videoBottomChanged(bottom);
        };
        sessionVideo.onThreeFingerTap = () -> {
            if (controls == sessionControls && sessionControls != null) sessionControls.toggleShortcutBarOrKeyboard();
        };
        sessionVideo.externalMouseChanged = active -> {
            if (controls == sessionControls && sessionControls != null) {
                sessionControls.setExternalPeripherals(active || physicalMouseConnected, physicalKeyboardConnected);
            }
        };
        sessionControls.attachMouseBar(videoParent, videoParent.getChildCount(), new VirtualMouseBar(ui, sessionVideo.mouseInput));
        privacyChanged();
        sessionVideo.remoteFocusChanged = () -> {
            physicalKeyboard.resetTextContext();
            if (controls == sessionControls && sessionControls != null) sessionControls.resetKeyboardContext();
        };
        sessionControls.requestApplyInsets();
        sessionVideo.addOnLayoutChangeListener((view,left,top,right,bottom,oldLeft,oldTop,oldRight,oldBottom)->{
            if(video==sessionVideo&&!pictureInPictureUi&&!isInPictureInPictureMode())updatePictureInPicture();
        });
        pictureInPicture.connected();updatePictureInPicture();
        syncKeyboardCapture();
    }
    private String currentDeviceTitle() {
        JSONObject item = history.find(serverKey(), connectedRemote);
        return item != null ? RecentConnections.displayName(item) : connectedRemote;
    }

    private void copyLocalOnly(String value) {
        if (value == null || value.isEmpty()) return;
        try {
            if (session != null && !session.isClosed()) {
                session.clipboardSync.copy(value);
            } else {
                getSystemService(ClipboardManager.class)
                        .setPrimaryClip(ClipData.newPlainText("CrossDeck", value));
            }
        } catch (SecurityException error) {
            toast(L10n.tr("复制失败，请重试"));
        }
    }

    private void portForwardPage() {
        updateHomeOrientation();
        LinearLayout content = formPage("port-forward", L10n.tr("端口转发"), this::confirmTunnelDisconnect);
        PortForwardView view = new PortForwardView(
                ui, session, portForwardStore, serverKey(), connectedRemote, currentDeviceTitle(),
                true, new PortForwardView.Callbacks() {
                    @Override public void onPromoteToDesktop() { promoteNoScreenToDesktop(); }
                    @Override public void onCopyLocalOnly(String value) { copyLocalOnly(value); }
                    @Override public void onToast(String message) { toast(message); }
                });
        portForwardView = view;
        content.addView(view, ui.size(-1, -2));
        ui.gap(content, 16);
        TextView disconnect = ui.action(L10n.tr("断开连接"), Color.WHITE, this::confirmTunnelDisconnect);
        disconnect.setBackground(ui.background(DANGER_FILL, 12));
        content.addView(disconnect, ui.size(-1, 46));
        if (session != null) session.refreshPortForwardStatuses();
    }

    private void filesPage() {
        updateHomeOrientation();
        installRoot("files", false);
        backAction = this::confirmFilesDisconnect;
        StandaloneFileTransferView view = new StandaloneFileTransferView(
                ui, session, connectedRemote, currentDeviceTitle(),
                new StandaloneFileTransferView.Callbacks() {
                    @Override public void onBack() { confirmFilesDisconnect(); }
                    @Override public void onPromoteToDesktop() { promoteNoScreenToDesktop(); }
                    @Override public void onSendFile() { chooseFile(); }
                    @Override public void onSaveFile(java.io.File file) { saveReceivedFile(file); }
                });
        standaloneFilesView = view;
        root.addView(view, new LinearLayout.LayoutParams(-1, 0, 1));
    }

    private void confirmFilesDisconnect() {
        if (!ready || session == null) { end(""); return; }
        if (disconnectDialog != null) return;
        StringBuilder body = new StringBuilder();
        if (session.hasActiveFileTransfers()) {
            String activeSummary = session.files.activeSummary();
            body.append(activeSummary.isEmpty() ? L10n.tr("请等待当前文件发送完成") : activeSummary).append("\n");
        } else if (session.files.unsavedCount() > 0) {
            body.append(L10n.tr("保存收到的文件")).append(" (").append(session.files.unsavedCount()).append(")\n");
        }
        body.append(L10n.tr("断开后将返回首页"));
        disconnectDialog = new AlertDialog.Builder(this)
                .setTitle(L10n.tr("断开远程连接？"))
                .setMessage(body.toString())
                .setNegativeButton(L10n.tr("取消"), null)
                .setPositiveButton(L10n.tr("断开连接"), (dialog, which) -> { userInitiatedDisconnect = true; end(""); })
                .create();
        disconnectDialog.setOnDismissListener(d -> disconnectDialog = null);
        disconnectDialog.show();
    }

    private void confirmTunnelDisconnect() {
        if (!ready || session == null) { end(""); return; }
        if (disconnectDialog != null) return;
        disconnectDialog = new AlertDialog.Builder(this)
                .setTitle(L10n.tr("断开端口转发连接？"))
                .setMessage(L10n.tr("断开后将停止所有本地端口监听并返回首页"))
                .setNegativeButton(L10n.tr("取消"), null)
                .setPositiveButton(L10n.tr("断开连接"), (dialog, which) -> { userInitiatedDisconnect = true; end(""); })
                .create();
        disconnectDialog.setOnDismissListener(d -> disconnectDialog = null);
        disconnectDialog.show();
    }

    private void promoteNoScreenToDesktop() {
        NativeSession target = session;
        if (!ready || target == null || target.isClosed() || !target.isNoScreenOnly()) return;
        target.promoteToDesktop(() -> {
            if (session != target || !ready || target.isClosed()) return;
            if (standaloneFilesView != null) {
                standaloneFilesView.close();
                standaloneFilesView = null;
            }
            portForwardView = null;
            previewCapture = previews.begin(serverKey(), connectedRemote);
            previewCopying = false;
            previewAttempts = 0;
            if (backgroundSession != null) {
                backgroundSession.tunnelOnly = false;
                backgroundSession.fileTransferOnly = false;
                backgroundSession.remoteUpdateOnly = false;
                backgroundSession.extendedDisplayOnly = false;
                backgroundSession.activePortForwardCount = target.activePortForwardCount();
                backgroundSession.hasActiveFileTransfers = target.hasActiveFileTransfers();
                RemoteSessionService.refresh(backgroundSession);
            }
            sessionScreen();
            target.consumePendingUnlockOffer();
            windowsUnlockChanged();
            restoreMicrophoneIfReady();
            prepareBackgroundSession(!canUsePictureInPicture());
            if (videoSettings.supported && videoSettings.requestId == 0) updateVideoSettings(videoSettings.selection, 0);
            if (foreground && preferences.getBoolean("networkConsent", false)) remoteVersionCheck.connected();
        });
    }

    private void showPortForwardDialog() {
        if (!ready || session == null || session.isClosed() || session.isViewOnly() || portForwardDialog != null) return;
        releaseKeys();
        if (controls != null) { controls.closeKeyboard(); controls.cancelMouseInput(); }
        if (video != null) video.releaseMouse();

        Dialog dialog = new Dialog(this);
        portForwardDialog = dialog;
        LinearLayout sheet = column();
        sheet.setPadding(dp(16), dp(14), dp(16), dp(16));
        sheet.setBackground(ui.background(ui.background, 22));

        LinearLayout header = row();
        header.addView(ui.icon("tunnel", ui.blue), ui.size(20, 20));
        TextView title = text(L10n.tr("端口转发"), 18, true);
        title.setPaddingRelative(dp(8), 0, 0, 0);
        header.addView(title, new LinearLayout.LayoutParams(0, -2, 1));
        header.addView(ui.iconButton("close", L10n.tr("关闭"), dialog::dismiss), ui.size(36, 36));
        sheet.addView(header);
        ui.gap(sheet, 10);

        ScrollView scroll = new ScrollView(this);
        scroll.setFillViewport(true);
        PortForwardView view = new PortForwardView(
                ui, session, portForwardStore, serverKey(), connectedRemote, currentDeviceTitle(),
                false, new PortForwardView.Callbacks() {
                    @Override public void onPromoteToDesktop() { }
                    @Override public void onCopyLocalOnly(String value) { copyLocalOnly(value); }
                    @Override public void onToast(String message) { toast(message); }
                });
        portForwardView = view;
        scroll.addView(view, ui.size(-1, -2));
        sheet.addView(scroll, new LinearLayout.LayoutParams(-1, 0, 1));

        // Modal dialog manages its own IME resize while keeping RemoteVideoView's Surface intact.
        @SuppressWarnings("deprecation") int resizeMode = WindowManager.LayoutParams.SOFT_INPUT_ADJUST_RESIZE;
        dialog.setContentView(sheet);
        Window window = dialog.getWindow();
        if (window != null) {
            window.setBackgroundDrawableResource(android.R.color.transparent);
            window.setSoftInputMode(resizeMode);
            window.setDimAmount(.35f);
        }
        dialog.setOnDismissListener(d -> {
            if (portForwardDialog == dialog) {
                portForwardDialog = null;
                if (!"port-forward".equals(page)) portForwardView = null;
            }
            updateClipboardFocus();
            syncKeyboardCapture();
        });
        dialog.show();
        sizePortForwardDialog();
        updateClipboardFocus();
        syncKeyboardCapture();
        session.refreshPortForwardStatuses();
    }

    private void sizePortForwardDialog() {
        if (portForwardDialog == null || portForwardDialog.getWindow() == null) return;
        Configuration cfg = getResources().getConfiguration();
        int width = Math.min(dp(560), (int) (getResources().getDisplayMetrics().widthPixels * 0.94f));
        int height = (int) (getResources().getDisplayMetrics().heightPixels * (cfg.screenWidthDp >= 600 ? 0.86f : 0.88f));
        Window window = portForwardDialog.getWindow();
        window.setLayout(width, height);
        window.setGravity(Gravity.CENTER);
    }

    private void confirmDisconnect() {
        if (!ready || session == null || disconnectDialog != null) return;
        session.disconnectLockFailed = false;
        LinearLayout body = ui.column();
        body.setPadding(dp(24), dp(12), dp(24), dp(8));
        disconnectMessage = ui.text("", 15, false);
        disconnectMessage.setTextColor(ui.secondary);
        disconnectMessage.setAccessibilityLiveRegion(View.ACCESSIBILITY_LIVE_REGION_POLITE);
        body.addView(disconnectMessage);
        ui.gap(body, 12);
        disconnectAction = ui.action(L10n.tr("断开连接"), ui.red, () -> { userInitiatedDisconnect = true; end(""); });
        lockAction = ui.action(L10n.tr("锁屏并断开"), ui.blue, () -> { if (session != null) session.requestDisconnectLock(); });
        cancelDisconnect = ui.action(L10n.tr("取消"), ui.blue, () -> { if (disconnectDialog != null) disconnectDialog.dismiss(); });
        body.addView(disconnectAction);
        body.addView(lockAction);
        ui.divider(body);
        body.addView(cancelDisconnect);
        ScrollView scroll = new ScrollView(this);
        scroll.addView(body);
        disconnectDialog = new AlertDialog.Builder(this)
                .setTitle(L10n.tr("断开远程连接？")).setView(scroll).create();
        disconnectDialog.setOnDismissListener(d -> {
            disconnectDialog = null;
            disconnectMessage = lockAction = disconnectAction = cancelDisconnect = null;
        });
        disconnectLockChanged();
        disconnectDialog.show();
    }
    @Override public void disconnectLockChanged() {
        if (disconnectDialog == null || disconnectMessage == null || session == null) return;
        boolean pending = session.lockPending();
        boolean manual = Boolean.FALSE.equals(session.lockOnDisconnect) && !session.isViewOnly();
        disconnectMessage.setText(pending ? L10n.tr("正在请求锁屏…")
                : session.disconnectLockFailed ? L10n.tr("锁屏未成功，请手动锁屏后再断开连接。")
                : Boolean.TRUE.equals(session.lockOnDisconnect) ? L10n.tr("所有控制端断开后锁屏")
                : manual && session.otherControllersConnected ? L10n.tr("其他控制端正在使用此设备")
                : L10n.tr("断开后将返回首页"));
        lockAction.setVisibility(manual ? View.VISIBLE : View.GONE);
        lockAction.setEnabled(!pending && !session.otherControllersConnected);
        lockAction.setAlpha(lockAction.isEnabled() ? 1f : .45f);
        disconnectAction.setEnabled(!pending);
        cancelDisconnect.setEnabled(!pending);
        disconnectAction.setAlpha(pending ? .45f : 1f);
        cancelDisconnect.setAlpha(pending ? .45f : 1f);
        disconnectDialog.setCancelable(!pending);
    }
    private void end(String reason){
        endInternal(reason, false);
    }
    private void endInternal(String reason, boolean preserveReconnect){
        NativeSession.logDiagnosticEvent("end-internal preserve_reconnect=" + preserveReconnect
                + " had_session=" + (session != null) + " had_video=" + (video != null)
                + " had_controls=" + (controls != null) + " has_reason=" + (reason != null && !reason.isEmpty()));
        mainHandler.removeCallbacks(autoMatchRotationDebounce);
        cancelSessionAutoReconnect();
        boolean wasRemoteUpdateOnly = session != null && session.isRemoteUpdateOnly();
        boolean wasBorrowed = homeRemoteUpdate != null && homeRemoteUpdate.isBorrowedSession();
        if (!preserveReconnect && remoteUpdateReconnect.isActive()) {
            cancelRemoteUpdateReconnect();
        }
        cancelExtendedDisplayStopTimeout();
        dismissExtendedDisplayAlert();
        if (extendedDisplayOverlay != null) { extendedDisplayOverlay.release(); extendedDisplayOverlay = null; }
        extendedDisplayStatus = null;
        extendedDisplayStartSent = false;
        extendedDisplayStopping = false;
        extendedDisplayInstallPending = false;
        scrubActiveSessionSecret();
        if (remoteUpdateConfirmDialog != null) { remoteUpdateConfirmDialog.dismiss(); remoteUpdateConfirmDialog = null; }
        if (disconnectDialog != null) disconnectDialog.dismiss();
        if (displayDialog != null) { displayDialog.dismiss(); displayDialog = null; }
        if (portForwardDialog != null) { portForwardDialog.dismiss(); portForwardDialog = null; }
        portForwardView = null;
        if (standaloneFilesView != null) { standaloneFilesView.close(); standaloneFilesView = null; }
        releaseKeys();
        resetPhysicalGamepad(true);
        dismissWindowsUnlock();
        dismissPrivacyUnlockDialog();
        if (clipboardDialog != null) clipboardDialog.dismiss();
        if(backgroundSession!=null){BackgroundSession retained=backgroundSession;backgroundSession=null;retained.detach(this);retained.finish(reason);}
        boolean closeWindow=isInPictureInPictureMode();
        pictureInPicture.disconnect();updatePictureInPicture();
        if(controls!=null){controls.dismissDialogs();controls.cancelMouseInput();}if(video!=null)video.releaseMouse();
        mainHandler.removeCallbacks(documentTimeout);documentSession=null;documentToSave=null;remoteServiceAvailable=false;
        privacyRestoreTracker.resetSession();
        resetRemoteVersionCheck();
        sessionDefaults = preferences;
        resetVideoSettings();
        previewCapture=null;previewCopying=false;
        if(progressDialog!=null){progressDialog.dismiss();progressDialog=null;}
        if(session!=null){session.close();session=null;}
        if(!foreground)stopSignaling();
        pendingPassword="";remoteClipboard="";hostPlatform="";displays=new JSONArray();ready=false;video=null;controls=null;workstationActive=false;workstationAutoSwitchedMode=false;getWindow().clearFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        if (!preserveReconnect && wasBorrowed && homeRemoteUpdate != null) {
            homeRemoteUpdate.onSessionEnded(reason);
        }
        if(closeWindow){finish();return;}
        if(themeChanged()&&!isFinishing()){
            pendingConnectionMessage=reason;
            recreateForTheme();
            return;
        }
        if (wasRemoteUpdateOnly && "home".equals(page) && reason.isEmpty()) {
            renderRemoteUpdateUi();
            appUpdates.checkNow();
            return;
        }
        home(reason);
        appUpdates.checkNow();
    }
    private SharedPreferences defaultsForDevice(String id) {
        SharedPreferences profile = history.deviceProfile(serverKey(), id);
        return profile.getBoolean("enabled", false) ? profile : preferences;
    }

    private void showProfileSelector(LinearLayout content, JSONObject device) {
        JSONArray recent = history.list(serverKey());
        if (recent.length() == 0) return;
        LinearLayout section = section(content, L10n.tr("会话设置"), MobileUi.SETTINGS_CARD_RADIUS);
        String global = L10n.tr("全局默认设置");
        String label = device == null ? global : RecentConnections.displayName(device);
        section.addView(ui.action(label, ui.blue, () -> {
            List<String> labels = new ArrayList<>();
            List<JSONObject> devices = new ArrayList<>();
            labels.add(global);
            devices.add(null);
            for (int index = 0; index < recent.length(); index++) {
                JSONObject item = recent.optJSONObject(index);
                if (item == null || item.optString("id").isEmpty()) continue;
                String id = item.optString("id"), name = RecentConnections.displayName(item);
                labels.add(name.equals(id) ? id : name + " · " + id);
                devices.add(item);
            }
            new AlertDialog.Builder(this).setTitle(L10n.tr("会话设置"))
                    .setItems(labels.toArray(new String[0]), (dialog, index) -> {
                        if (index == 0) advancedSettings(false); else deviceSettings(devices.get(index));
                    }).show();
        }));
        ui.gap(content, 12);
    }

    private void deviceSettings(JSONObject device) {
        LinearLayout content = formPage("device-settings", L10n.tr("会话设置"), () -> advancedSettings(false));
        showProfileSelector(content, device);
        settingsDeviceId = device.optString("id");
        SharedPreferences profile = history.deviceProfile(serverKey(), settingsDeviceId);
        Switch custom = new Switch(this);
        custom.setText(L10n.tr("使用设备专属设置"));
        custom.setTextSize(16);
        custom.setTextColor(ui.ink);
        custom.setSwitchPadding(dp(12));
        custom.setPadding(dp(16), dp(10), dp(16), dp(10));
        custom.setMinimumHeight(dp(48));
        custom.setChecked(profile.getBoolean("enabled", false));
        section(content, "", MobileUi.SETTINGS_CARD_RADIUS).addView(custom, ui.size(-1, -2));
        if (custom.isChecked()) sessionSettings(content, profile);
        custom.setOnCheckedChangeListener((button, enabled) -> {
            SharedPreferences.Editor edit = profile.edit().clear();
            if (enabled) {
                edit.putBoolean("enabled", true);
                RemoteOrientation.copyDefaults(preferences, edit);
                for (String key : new String[]{"relativeMouse", VirtualMousePreference.KEY, VirtualMousePreference.FIXED_POINTER_KEY,
                        VirtualMousePreference.GAME_KEY, VirtualMousePreference.FOLLOW_POINTER_KEY, VirtualMousePreference.INVERT_WHEEL_KEY,
                        SessionControls.SWAP_MAC_CTRL_CMD_KEY, "gameMode", "nativeTouch", FIXED_PICTURE,
                        RemoteAutoMatchResolution.PREF_ENABLED}) {
                    if (preferences.contains(key)) edit.putBoolean(key, preferences.getBoolean(key, false));
                }
                RemoteVideoSettings.migrateLegacyDefaults(preferences);
                for (String key : new String[]{RemoteVideoSettings.VIDEO_PREFERENCE, RemoteVideoSettings.DEFAULT_QUALITY,
                        RemoteVideoSettings.DEFAULT_FRAME_RATE}) {
                    if (preferences.contains(key)) edit.putInt(key, preferences.getInt(key, 0));
                }
                if (preferences.contains(RemoteVideoView.POINTER_SENSITIVITY_KEY)) {
                    edit.putFloat(RemoteVideoView.POINTER_SENSITIVITY_KEY, preferences.getFloat(
                            RemoteVideoView.POINTER_SENSITIVITY_KEY, RemoteVideoView.DEFAULT_POINTER_SENSITIVITY));
                }
            }
            edit.apply();
            deviceSettings(device);
        });
    }

    private Switch addModeSwitch(LinearLayout section, String label, boolean checked) {
        Switch toggle = new Switch(this);
        toggle.setText(label);
        toggle.setChecked(checked);
        section.addView(toggle, ui.size(-1, 44));
        return toggle;
    }

    private void addModeSwitch(LinearLayout section, String label, SharedPreferences defaults, String key, boolean defaultValue) {
        addModeSwitch(section, label, defaults.getBoolean(key, defaultValue))
                .setOnCheckedChangeListener((button, checked) -> defaults.edit().putBoolean(key, checked).apply());
    }

    private void sessionSettings(LinearLayout content, SharedPreferences defaults) {
        VirtualMousePreference virtualMousePreference = new VirtualMousePreference(defaults);
        LinearLayout mouse=section(content,L10n.tr("鼠标控制"),MobileUi.SETTINGS_CARD_RADIUS);mouse.setPadding(dp(12),dp(12),dp(12),dp(12));boolean relative=defaults.getBoolean("relativeMouse",true);
        mouse.addView(text(L10n.tr("控制模式"),14,false));
        ui.gap(mouse,5);
        mouse.addView(segments(new String[]{L10n.tr("指针模式"),L10n.tr("触控模式")},relative?0:1,true,index->defaults.edit().putBoolean("relativeMouse",index==0).apply()));
        mouse.addView(text(L10n.tr("单指轻点左击，滑动移动光标，长按 320ms 或双击按住拖动。双指轻点右击，滑动惯性滚动，捏合缩放并平移，三指轻点呼出快捷条。"), 12, false));
        ui.gap(mouse, 10);
        addPointerSensitivityRow(mouse, defaults);
        ui.gap(mouse,12);
        mouse.addView(text(L10n.tr("虚拟鼠标"),14,false));
        ui.gap(mouse,5);
        mouse.addView(segments(new String[]{L10n.tr("显示"),L10n.tr("隐藏")},virtualMousePreference.visible()?0:1,true,
                index->virtualMousePreference.setVisible(index==0)));
        Mode mode = virtualMousePreference.mode();
        Switch pin = addModeSwitch(mouse, L10n.tr("固定虚拟鼠标指针"), mode == Mode.PINNED);
        Switch follow = addModeSwitch(mouse, L10n.tr("虚拟鼠标按键跟随指针"), mode == Mode.FOLLOW);
        CompoundButton.OnCheckedChangeListener changeMode = (button, checked) -> {
            Switch other = button == pin ? follow : pin;
            if (!checked && other.isChecked()) return;
            if (checked) other.setChecked(false);
            virtualMousePreference.setMode(!checked ? Mode.MANUAL : button == pin ? Mode.PINNED : Mode.FOLLOW);
        };
        pin.setOnCheckedChangeListener(changeMode);
        follow.setOnCheckedChangeListener(changeMode);
        addModeSwitch(mouse, L10n.tr("翻转滚轮方向"), defaults, VirtualMousePreference.INVERT_WHEEL_KEY, false);
        addModeSwitch(mouse, L10n.tr("游戏模式"), defaults, "gameMode", false);
        addModeSwitch(mouse, L10n.tr("原生触控"), defaults, "nativeTouch", false);
        LinearLayout panning = section(content, L10n.tr("光标贴边时画面行为"), MobileUi.SETTINGS_CARD_RADIUS,
                L10n.tr("放大后可用双指捏合平移，触控模式下可单指平移画面。"));
        panning.setPadding(dp(12), dp(12), dp(12), dp(12));
        SegmentedControl edgeMode = segments(new String[]{L10n.tr("自动平移"), L10n.tr("保持原位")},
                defaults.getBoolean(FIXED_PICTURE, false) ? 1 : 0, true,
                index -> defaults.edit().putBoolean(FIXED_PICTURE, index == 1).apply());
        edgeMode.enableSliding();
        panning.addView(edgeMode);
        RemoteVideoSettings videoDefaults = loadVideoDefaults(defaults);
        LinearLayout picture=section(content,L10n.tr("画面偏好"),MobileUi.SETTINGS_CARD_RADIUS);picture.setPadding(dp(12),dp(12),dp(12),dp(12));int preference=Math.max(0,Math.min(2,videoDefaults.selection.preference));
        picture.addView(text(L10n.tr("偏好模式"),14,false));
        picture.addView(segments(RemoteVideoSettings.preferences(),preference,true,index->defaults.edit().putInt(RemoteVideoSettings.VIDEO_PREFERENCE,index).apply()));
        ui.gap(picture, 12);
        picture.addView(text(L10n.tr("画面质量"), 14, false));
        ui.gap(picture, 6);
        String[] qualities = RemoteVideoSettings.qualityLabels();
        final int[] selectedQuality = {videoDefaults.selection.quality};
        TextView[] qualityPills = new TextView[qualities.length];
        Runnable refreshQualityPills = () -> {
            for (int i = 0; i < qualityPills.length; i++) {
                boolean isSelected = i == selectedQuality[0];
                qualityPills[i].setSelected(isSelected);
                qualityPills[i].setBackground(ui.background(
                        isSelected ? ui.primaryFill : (ui.dark ? ui.control : 0xFFF0F0F2), 10));
                qualityPills[i].setTextColor(isSelected ? Color.WHITE : ui.ink);
            }
        };
        LinearLayout qualityRow1 = row();
        LinearLayout qualityRow2 = row();
        for (int i = 0; i < qualities.length; i++) {
            final int tier = i;
            TextView pill = ui.action(qualities[i], ui.ink, () -> {
                selectedQuality[0] = tier;
                defaults.edit().putInt(RemoteVideoSettings.DEFAULT_QUALITY, tier).apply();
                refreshQualityPills.run();
            });
            pill.setTextSize(13);
            pill.setSingleLine();
            pill.setAutoSizeTextTypeUniformWithConfiguration(10, 13, 1, android.util.TypedValue.COMPLEX_UNIT_SP);
            pill.setMinHeight(dp(36));
            pill.setPadding(dp(8), 0, dp(8), 0);
            pill.setContentDescription(L10n.tr("画面质量") + "，" + qualities[i]);
            LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(0, dp(36), 1);
            if (i < 3) {
                if (i > 0) lp.leftMargin = dp(6);
                qualityRow1.addView(pill, lp);
            } else {
                if (i > 3) lp.leftMargin = dp(6);
                qualityRow2.addView(pill, lp);
            }
            qualityPills[i] = pill;
        }
        refreshQualityPills.run();
        picture.addView(qualityRow1);
        ui.gap(picture, 6);
        picture.addView(qualityRow2);
        ui.gap(picture, 6);
        TextView qualityHint = text(RemoteVideoSettings.settingsQualityHint(), 12, false);
        qualityHint.setTextColor(ui.secondary);
        picture.addView(qualityHint);
        ui.gap(picture, 12);
        picture.addView(text(L10n.tr("画面采集帧率"), 14, false));
        List<Integer> rates = Arrays.asList(30, 60, 120, 144);
        picture.addView(segments(new String[]{"30 fps", "60 fps", "120 fps", "144 fps"},
                rates.indexOf(videoDefaults.selection.frameRate), true,
                index -> defaults.edit().putInt(RemoteVideoSettings.DEFAULT_FRAME_RATE, rates.get(index)).apply()));
        ui.gap(content, 20);
        LinearLayout direction = section(content, L10n.tr("屏幕方向"), MobileUi.SETTINGS_CARD_RADIUS);
        direction.setPadding(dp(12), dp(10), dp(12), dp(10));
        direction.addView(segments(RemoteOrientation.modeLabels(),
                RemoteOrientation.mode(defaults, preferences).ordinal(), true, index ->
                        RemoteOrientation.setMode(defaults, RemoteOrientation.Mode.values()[index])));
        ui.gap(content, 20);
    }

    private void addPointerSensitivityRow(LinearLayout parent, SharedPreferences defaults) {
        float current = defaults.getFloat(RemoteVideoView.POINTER_SENSITIVITY_KEY, RemoteVideoView.DEFAULT_POINTER_SENSITIVITY);
        LinearLayout header = row();
        header.addView(text(L10n.tr("指针灵敏度"), 14, false), new LinearLayout.LayoutParams(0, -2, 1));
        TextView valueLabel = text(String.format(java.util.Locale.US, "%.2fx", current), 13, true);
        valueLabel.setTextColor(ui.blue);
        header.addView(valueLabel);
        parent.addView(header);
        ui.gap(parent, 4);
        SeekBar seek = new SeekBar(this);
        seek.setMax(50); // 0.50x .. 3.00x in 0.05x steps
        int initialProgress = Math.round((Math.max(RemoteVideoView.MIN_POINTER_SENSITIVITY,
                Math.min(RemoteVideoView.MAX_POINTER_SENSITIVITY, current)) - RemoteVideoView.MIN_POINTER_SENSITIVITY) / 0.05f);
        seek.setProgress(Math.max(0, Math.min(50, initialProgress)));
        seek.setOnSeekBarChangeListener(new SeekBar.OnSeekBarChangeListener() {
            @Override public void onProgressChanged(SeekBar bar, int progress, boolean fromUser) {
                float sens = RemoteVideoView.MIN_POINTER_SENSITIVITY + progress * 0.05f;
                valueLabel.setText(String.format(java.util.Locale.US, "%.2fx", sens));
                if (fromUser) defaults.edit().putFloat(RemoteVideoView.POINTER_SENSITIVITY_KEY, sens).apply();
            }
            @Override public void onStartTrackingTouch(SeekBar bar) {}
            @Override public void onStopTrackingTouch(SeekBar bar) {}
        });
        parent.addView(seek, ui.size(-1, 36));
    }

    private void settings(){
        LinearLayout content=formPage("settings",L10n.tr("设置"),()->home(""));

        // 1. 外观与体验
        LinearLayout experience=section(content,L10n.tr("外观与体验"),MobileUi.SETTINGS_CARD_RADIUS);
        LinearLayout expPad = column();
        expPad.setPadding(dp(12), dp(12), dp(12), dp(8));
        expPad.addView(text(L10n.tr("主题模式"), 14, false));
        ui.gap(expPad, 6);
        expPad.addView(segments(ThemeMode.labels(),themeMode.ordinal(),true,index->{
            themeMode=ThemeMode.CHOICES[index];
            ThemeMode.save(preferences,themeMode);
            ThemeMode.applyToSystem(this,themeMode);
            if(themeChanged())recreateForTheme();
        }));
        ui.gap(expPad, 12);
        expPad.addView(text(L10n.tr("默认屏幕方向"), 14, false));
        ui.gap(expPad, 6);
        expPad.addView(segments(RemoteOrientation.modeLabels(),
                RemoteOrientation.mode(preferences, preferences).ordinal(), true,
                index -> RemoteOrientation.setMode(preferences, RemoteOrientation.Mode.values()[index])));
        experience.addView(expPad);
        ui.divider(experience);
        preferenceSwitch(experience, L10n.tr("切换应用时进入画中画"), AUTO_PICTURE_IN_PICTURE, true,
                checked -> updatePictureInPicture());

        // 2. 默认画面模式（4 场景预设 + 可折叠自定义参数）
        ui.gap(content, 12);
        LinearLayout picture = section(content, L10n.tr("默认画面模式"), MobileUi.SETTINGS_CARD_RADIUS);
        LinearLayout picPad = column();
        picPad.setPadding(dp(12), dp(12), dp(12), dp(12));
        RemoteVideoSettings videoDefaults = loadVideoDefaults(preferences);
        RemoteVideoSettings.Preset[] allPresets = RemoteVideoSettings.Preset.values();
        final RemoteVideoSettings.Values[] curVals = { videoDefaults.selection };
        TextView[] presetPills = new TextView[allPresets.length];
        TextView presetDesc = text("", 12, false);
        presetDesc.setTextColor(ui.secondary);
        TextView[] qualityPills = new TextView[RemoteVideoSettings.qualityLabels().length];
        final SegmentedControl[] prefControlRef = { null };
        final SegmentedControl[] fpsControlRef = { null };
        List<Integer> rates = Arrays.asList(30, 60, 120, 144);
        Runnable refreshPictureCard = () -> {
            RemoteVideoSettings.Preset active = RemoteVideoSettings.matchingPreset(
                    curVals[0], videoDefaults.recommendedQuality, true, true);
            for (int i = 0; i < presetPills.length; i++) {
                boolean selected = allPresets[i] == active;
                presetPills[i].setSelected(selected);
                presetPills[i].setBackground(ui.background(selected ? ui.primaryFill : (ui.dark ? ui.control : 0xFFF0F0F2), 10));
                presetPills[i].setTextColor(selected ? Color.WHITE : ui.ink);
            }
            presetDesc.setText(active != null ? active.subtitle() : L10n.tr("当前使用自定义视频参数"));
            for (int i = 0; i < qualityPills.length; i++) {
                boolean selected = i == curVals[0].quality;
                qualityPills[i].setSelected(selected);
                qualityPills[i].setBackground(ui.background(selected ? ui.primaryFill : (ui.dark ? ui.control : 0xFFF0F0F2), 10));
                qualityPills[i].setTextColor(selected ? Color.WHITE : ui.ink);
            }
            if (prefControlRef[0] != null) prefControlRef[0].setSelection(Math.max(0, Math.min(2, curVals[0].preference)));
            int rateIdx = rates.indexOf(curVals[0].frameRate);
            if (fpsControlRef[0] != null && rateIdx >= 0) fpsControlRef[0].setSelection(rateIdx);
        };
        LinearLayout pRow1 = row(), pRow2 = row();
        for (int i = 0; i < allPresets.length; i++) {
            final RemoteVideoSettings.Preset preset = allPresets[i];
            TextView pill = ui.action(preset.title(), ui.ink, () -> {
                RemoteVideoSettings.Values v = RemoteVideoSettings.valuesForPreset(
                        preset, videoDefaults.recommendedQuality, true, true);
                curVals[0] = v;
                preferences.edit()
                        .putInt(RemoteVideoSettings.DEFAULT_QUALITY, v.quality)
                        .putInt(RemoteVideoSettings.DEFAULT_FRAME_RATE, v.frameRate)
                        .putInt("videoPreference", v.preference)
                        .apply();
                refreshPictureCard.run();
            });
            pill.setTextSize(13);
            pill.setSingleLine();
            pill.setAutoSizeTextTypeUniformWithConfiguration(10, 13, 1, android.util.TypedValue.COMPLEX_UNIT_SP);
            pill.setMinHeight(dp(36));
            pill.setPadding(dp(8), 0, dp(8), 0);
            LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(0, dp(36), 1);
            if (i < 2) {
                if (i > 0) lp.leftMargin = dp(6);
                pRow1.addView(pill, lp);
            } else {
                if (i > 2) lp.leftMargin = dp(6);
                pRow2.addView(pill, lp);
            }
            presetPills[i] = pill;
        }
        picPad.addView(pRow1);
        ui.gap(picPad, 6);
        picPad.addView(pRow2);
        ui.gap(picPad, 6);
        picPad.addView(presetDesc);
        ui.gap(picPad, 10);
        boolean startCustomOpen = RemoteVideoSettings.matchingPreset(
                curVals[0], videoDefaults.recommendedQuality, true, true) == null;
        LinearLayout customToggle = row();
        customToggle.setClickable(true);
        customToggle.setFocusable(true);
        customToggle.setMinimumHeight(dp(34));
        customToggle.setPadding(0, dp(4), 0, dp(4));
        TextView customLabel = text(L10n.tr("自定义视频参数"), 13, true);
        customLabel.setTextColor(ui.blue);
        TextView customChevron = text(startCustomOpen ? "▾" : "▸", 14, false);
        customChevron.setTextColor(ui.blue);
        LinearLayout.LayoutParams customLabelLp = new LinearLayout.LayoutParams(0, -2, 1);
        customLabelLp.setMarginEnd(dp(8));
        customToggle.addView(customLabel, customLabelLp);
        customToggle.addView(customChevron);
        picPad.addView(customToggle, ui.size(-1, -2));
        LinearLayout customBody = column();
        customBody.setVisibility(startCustomOpen ? View.VISIBLE : View.GONE);
        customToggle.setOnClickListener(v -> {
            boolean show = customBody.getVisibility() != View.VISIBLE;
            customBody.setVisibility(show ? View.VISIBLE : View.GONE);
            customChevron.setText(show ? "▾" : "▸");
        });
        ui.gap(customBody, 6);
        customBody.addView(text(L10n.tr("偏好模式"), 13, false));
        ui.gap(customBody, 4);
        prefControlRef[0] = segments(RemoteVideoSettings.preferences(), curVals[0].preference, true, index -> {
            curVals[0] = new RemoteVideoSettings.Values(curVals[0].quality, curVals[0].frameRate, index);
            preferences.edit().putInt("videoPreference", index).apply();
            refreshPictureCard.run();
        });
        customBody.addView(prefControlRef[0]);
        ui.gap(customBody, 10);
        customBody.addView(text(L10n.tr("画面质量"), 13, false));
        ui.gap(customBody, 5);
        String[] qualities = RemoteVideoSettings.qualityLabels();
        LinearLayout qRow1 = row(), qRow2 = row();
        for (int i = 0; i < qualities.length; i++) {
            final int tier = i;
            TextView pill = ui.action(qualities[i], ui.ink, () -> {
                curVals[0] = new RemoteVideoSettings.Values(tier, curVals[0].frameRate, curVals[0].preference);
                preferences.edit().putInt(RemoteVideoSettings.DEFAULT_QUALITY, tier).apply();
                refreshPictureCard.run();
            });
            pill.setTextSize(12);
            pill.setSingleLine();
            pill.setAutoSizeTextTypeUniformWithConfiguration(9, 12, 1, android.util.TypedValue.COMPLEX_UNIT_SP);
            pill.setMinHeight(dp(34));
            pill.setPadding(dp(6), 0, dp(6), 0);
            LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(0, dp(34), 1);
            if (i < 3) {
                if (i > 0) lp.leftMargin = dp(6);
                qRow1.addView(pill, lp);
            } else {
                if (i > 3) lp.leftMargin = dp(6);
                qRow2.addView(pill, lp);
            }
            qualityPills[i] = pill;
        }
        customBody.addView(qRow1);
        ui.gap(customBody, 6);
        customBody.addView(qRow2);
        ui.gap(customBody, 5);
        TextView qHint = text(RemoteVideoSettings.settingsQualityHint(), 11, false);
        qHint.setTextColor(ui.secondary);
        customBody.addView(qHint);
        ui.gap(customBody, 10);
        customBody.addView(text(L10n.tr("画面采集帧率"), 13, false));
        ui.gap(customBody, 4);
        fpsControlRef[0] = segments(new String[]{"30 fps", "60 fps", "120 fps", "144 fps"},
                Math.max(0, rates.indexOf(curVals[0].frameRate)), true, index -> {
                    int fps = rates.get(index);
                    curVals[0] = new RemoteVideoSettings.Values(curVals[0].quality, fps, curVals[0].preference);
                    preferences.edit().putInt(RemoteVideoSettings.DEFAULT_FRAME_RATE, fps).apply();
                    refreshPictureCard.run();
                });
        customBody.addView(fpsControlRef[0]);
        picPad.addView(customBody);
        picture.addView(picPad);
        refreshPictureCard.run();

        // 3. 操控习惯
        ui.gap(content, 12);
        LinearLayout input = section(content, L10n.tr("操控习惯"), MobileUi.SETTINGS_CARD_RADIUS);
        LinearLayout inputPad = column();
        inputPad.setPadding(dp(12), dp(12), dp(12), dp(10));
        inputPad.addView(text(L10n.tr("默认操控模式"), 14, false));
        ui.gap(inputPad, 6);
        boolean relative = preferences.getBoolean("relativeMouse", true);
        inputPad.addView(segments(new String[]{L10n.tr("指针模式"), L10n.tr("触控模式")}, relative ? 0 : 1, true,
                index -> preferences.edit().putBoolean("relativeMouse", index == 0).apply()));
        ui.gap(inputPad, 6);
        TextView inputTip = text(L10n.tr("单指轻点左击，长按 320ms 或双击按住拖动；双指右键与惯性滚轮；三指轻点呼出快捷条。"), 12, false);
        inputTip.setTextColor(ui.secondary);
        inputPad.addView(inputTip);
        ui.gap(inputPad, 12);
        addPointerSensitivityRow(inputPad, preferences);
        input.addView(inputPad);
        ui.divider(input);
        VirtualMousePreference vmPref = new VirtualMousePreference(preferences);
        LinearLayout vmRow = row();
        vmRow.setGravity(Gravity.CENTER_VERTICAL);
        vmRow.setMinimumHeight(dp(48));
        vmRow.setPadding(dp(16), dp(10), dp(16), dp(10));
        LinearLayout.LayoutParams vmLabelLp = new LinearLayout.LayoutParams(0, -2, 1);
        vmLabelLp.setMarginEnd(dp(12));
        vmRow.addView(text(L10n.tr("显示虚拟鼠标条"), 16, false), vmLabelLp);
        Switch vmSwitch = new Switch(this);
        vmSwitch.setContentDescription(L10n.tr("显示虚拟鼠标条"));
        vmSwitch.setChecked(vmPref.visible());
        vmSwitch.setOnCheckedChangeListener((b, checked) -> vmPref.setVisible(checked));
        vmRow.addView(vmSwitch);
        input.addView(vmRow);

        // 4. 隐私与关于
        ui.gap(content, 12);
        LinearLayout privacyAbout = section(content, L10n.tr("隐私与关于"), MobileUi.SETTINGS_CARD_RADIUS);
        link(privacyAbout, L10n.tr("隐私与授权"), preferences.getBoolean("networkConsent", false) ? L10n.tr("已授权") : L10n.tr("未授权"), this::privacyPage);
        ui.divider(privacyAbout);
        LinearLayout preview = row();
        preview.setMinimumHeight(dp(48));
        preview.setPadding(dp(16), dp(10), dp(16), dp(10));
        LinearLayout.LayoutParams previewLabelLp = new LinearLayout.LayoutParams(0, -2, 1);
        previewLabelLp.setMarginEnd(dp(12));
        preview.addView(text(L10n.tr("保存远程画面预览"), 16, false), previewLabelLp);
        previewSwitch = new Switch(this);
        previewSwitch.setContentDescription(L10n.tr("保存远程画面预览"));
        preview.addView(previewSwitch);
        privacyAbout.addView(preview);
        previewSwitch.setOnCheckedChangeListener((button, checked) -> {
            if (updatingPreviewSwitch) return;
            if (checked) { renderPreviews(); confirmPreviewSaving(); }
            else previews.setEnabled(false);
        });
        ui.divider(privacyAbout);
        clearPreviewsButton = ui.action(L10n.tr("清除预览图"), ui.red, this::confirmClearPreviews);
        clearPreviewsButton.setGravity(Gravity.START | Gravity.CENTER_VERTICAL);
        clearPreviewsButton.setTypeface(Typeface.DEFAULT);
        clearPreviewsButton.setPadding(dp(16), 0, dp(16), 0);
        privacyAbout.addView(clearPreviewsButton, ui.size(-1, 48));
        previewCleanupError = text("", 12, false);
        previewCleanupError.setTextColor(ui.red);
        previewCleanupError.setPadding(dp(16), dp(6), dp(16), dp(10));
        privacyAbout.addView(previewCleanupError);
        renderPreviews();
        ui.divider(privacyAbout);

        // 在线升级（检查更新 / 应用内下载安装）
        LinearLayout updateBlock = column();
        updateBlock.setPadding(dp(16), dp(12), dp(16), dp(14));
        LinearLayout updateHeader = row();
        LinearLayout.LayoutParams updateTitleLp = new LinearLayout.LayoutParams(0, -2, 1);
        updateTitleLp.setMarginEnd(dp(8));
        updateHeader.addView(text(L10n.tr("检查更新"), 16, false), updateTitleLp);
        settingsInlineUpdateDot = updateDot();
        LinearLayout.LayoutParams inlineDotLp = new LinearLayout.LayoutParams(dp(8), dp(8));
        inlineDotLp.setMarginEnd(dp(6));
        updateHeader.addView(settingsInlineUpdateDot, inlineDotLp);
        settingsInlineUpdateBadge = text(L10n.tr("新版本"), 10, true);
        settingsInlineUpdateBadge.setTextColor(Color.WHITE);
        settingsInlineUpdateBadge.setBackground(ui.background(ui.primaryFill, 8));
        settingsInlineUpdateBadge.setPadding(dp(7), dp(2), dp(7), dp(2));
        settingsInlineUpdateBadge.setSingleLine();
        updateHeader.addView(settingsInlineUpdateBadge);
        updateBlock.addView(updateHeader);

        String appVersion = applicationVersion();
        settingsUpdateVersionLabel = text(appVersion.isEmpty() ? "" : L10n.format("当前版本：v{0}", appVersion), 13, false);
        settingsUpdateVersionLabel.setTextColor(ui.secondary);
        settingsUpdateVersionLabel.setFontFeatureSettings("tnum");
        settingsUpdateVersionLabel.setPadding(0, dp(4), 0, 0);
        settingsUpdateVersionLabel.setVisibility(appVersion.isEmpty() ? View.GONE : View.VISIBLE);
        updateBlock.addView(settingsUpdateVersionLabel);

        settingsUpdateAvailableLink = ui.action("", ui.blue,
                () -> openExternalUrl("https://github.com/Dawnnnnnn/crossdeck/releases"));
        settingsUpdateAvailableLink.setTextSize(13);
        settingsUpdateAvailableLink.setGravity(Gravity.START | Gravity.CENTER_VERTICAL);
        settingsUpdateAvailableLink.setMinHeight(dp(28));
        settingsUpdateAvailableLink.setPadding(0, dp(6), 0, dp(2));
        updateBlock.addView(settingsUpdateAvailableLink, ui.size(-1, -2));

        settingsUpdateStatusLabel = text("", 12, false);
        settingsUpdateStatusLabel.setLineSpacing(dp(2), 1);
        settingsUpdateStatusLabel.setPadding(0, dp(6), 0, 0);
        updateBlock.addView(settingsUpdateStatusLabel);

        settingsUpdateProgress = new ProgressBar(this, null, android.R.attr.progressBarStyleHorizontal);
        settingsUpdateProgress.setMax(100);
        LinearLayout.LayoutParams progLp = new LinearLayout.LayoutParams(-1, dp(12));
        progLp.topMargin = dp(8);
        updateBlock.addView(settingsUpdateProgress, progLp);

        settingsDownloadUpdateBtn = ui.action(L10n.tr("下载并安装更新"), Color.WHITE, this::downloadAppUpdate);
        settingsDownloadUpdateBtn.setTextSize(14);
        settingsDownloadUpdateBtn.setMinHeight(dp(40));
        settingsDownloadUpdateBtn.setPadding(dp(14), dp(8), dp(14), dp(8));
        settingsDownloadUpdateBtn.setBackground(ui.background(ui.primaryFill, 10));
        LinearLayout.LayoutParams dlBtnLp = new LinearLayout.LayoutParams(-1, -2);
        dlBtnLp.topMargin = dp(10);
        updateBlock.addView(settingsDownloadUpdateBtn, dlBtnLp);

        settingsCancelDownloadBtn = ui.action(L10n.tr("取消"), ui.blue, appUpdateInstaller::cancelDownload);
        settingsCancelDownloadBtn.setTextSize(14);
        settingsCancelDownloadBtn.setMinHeight(dp(40));
        settingsCancelDownloadBtn.setPadding(dp(14), dp(8), dp(14), dp(8));
        settingsCancelDownloadBtn.setBackground(ui.background(ui.accentSurface, 10));
        LinearLayout.LayoutParams cancelBtnLp = new LinearLayout.LayoutParams(-1, -2);
        cancelBtnLp.topMargin = dp(8);
        updateBlock.addView(settingsCancelDownloadBtn, cancelBtnLp);

        settingsCheckUpdateBtn = ui.action(L10n.tr("检查更新"), ui.blue, this::checkAppUpdates);
        settingsCheckUpdateBtn.setTextSize(14);
        settingsCheckUpdateBtn.setMinHeight(dp(40));
        settingsCheckUpdateBtn.setPadding(dp(14), dp(8), dp(14), dp(8));
        settingsCheckUpdateBtn.setBackground(ui.background(ui.accentSurface, 10));
        LinearLayout.LayoutParams checkBtnLp = new LinearLayout.LayoutParams(-1, -2);
        checkBtnLp.topMargin = dp(10);
        updateBlock.addView(settingsCheckUpdateBtn, checkBtnLp);
        privacyAbout.addView(updateBlock);

        ui.divider(privacyAbout);
        LinearLayout aboutLink = link(privacyAbout, L10n.tr("关于"), L10n.tr("新版本"), this::about);
        aboutUpdateRow = aboutLink;
        aboutUpdateLabel = (TextView) aboutLink.getChildAt(1);
        aboutUpdateLabel.setPadding(0, 0, dp(8), 0);
        aboutUpdateDot = updateDot();
        LinearLayout.LayoutParams dotPosition = new LinearLayout.LayoutParams(dp(8), dp(8));
        dotPosition.setMarginEnd(dp(8));
        aboutLink.addView(aboutUpdateDot, 2, dotPosition);
        renderAppUpdates();

        // 二级入口：高级设置（主副标题双行布局，避免右侧长说明挤压标题换行错位）
        ui.gap(content, 16);
        LinearLayout advCard = section(content, "", MobileUi.SETTINGS_CARD_RADIUS);
        subtitleLink(advCard, L10n.tr("高级设置"), L10n.tr("编码器、服务器、外设与设备配置"), () -> advancedSettings(false));
    }

    private void advancedSettings(boolean serverExpanded) {
        LinearLayout content = formPage("advanced-settings", L10n.tr("高级设置"), this::settings);
        showProfileSelector(content, null);

        // 操控进阶
        LinearLayout inputAdv = section(content, L10n.tr("操控进阶"), MobileUi.SETTINGS_CARD_RADIUS);
        LinearLayout inputAdvPad = column();
        inputAdvPad.setPadding(dp(12), dp(12), dp(12), dp(8));
        VirtualMousePreference vmPref = new VirtualMousePreference(preferences);
        Mode currentVmMode = vmPref.mode();
        inputAdvPad.addView(text(L10n.tr("虚拟鼠标条位置"), 14, false));
        ui.gap(inputAdvPad, 6);
        int vmModeIdx = currentVmMode == Mode.PINNED ? 1 : currentVmMode == Mode.FOLLOW ? 2 : 0;
        inputAdvPad.addView(segments(new String[]{L10n.tr("手动拖动"), L10n.tr("固定指针"), L10n.tr("跟随指针")},
                vmModeIdx, true, index -> vmPref.setMode(index == 1 ? Mode.PINNED : index == 2 ? Mode.FOLLOW : Mode.MANUAL)));
        ui.gap(inputAdvPad, 12);
        inputAdvPad.addView(text(L10n.tr("光标贴边时画面行为"), 14, false));
        ui.gap(inputAdvPad, 6);
        SegmentedControl edgeMode = segments(new String[]{L10n.tr("自动平移"), L10n.tr("保持原位")},
                preferences.getBoolean(FIXED_PICTURE, false) ? 1 : 0, true,
                index -> preferences.edit().putBoolean(FIXED_PICTURE, index == 1).apply());
        edgeMode.enableSliding();
        inputAdvPad.addView(edgeMode);
        inputAdv.addView(inputAdvPad);
        ui.divider(inputAdv);
        preferenceSwitch(inputAdv, L10n.tr("原生触控"), "nativeTouch", false, checked -> {});
        ui.divider(inputAdv);
        preferenceSwitch(inputAdv, L10n.tr("翻转滚轮方向"), VirtualMousePreference.INVERT_WHEEL_KEY, false, checked -> {});
        ui.divider(inputAdv);
        preferenceSwitch(inputAdv, L10n.tr("默认开启游戏模式"), "gameMode", false, checked -> {});
        ui.divider(inputAdv);
        preferenceSwitch(inputAdv, L10n.tr("剪贴板默认双向自动同步"), CLIPBOARD_AUTO_SYNC, false, checked -> {});

        // 外接键盘与手柄
        ui.gap(content, 12);
        LinearLayout hardwareKeys = section(content, L10n.tr("实体按键与手柄"), MobileUi.SETTINGS_CARD_RADIUS);
        preferenceSwitch(hardwareKeys, L10n.tr("右 Ctrl → 远端 Win"), RIGHT_CTRL_AS_WIN, false, physicalKeyboard::setRightCtrlAsWin);
        ui.divider(hardwareKeys);
        preferenceSwitch(hardwareKeys, L10n.tr("Alt+Caps Lock → 远端 Alt+Tab"), ALT_CAPS_AS_ALT_TAB, false, physicalKeyboard::setAltCapsAsAltTab);
        ui.divider(hardwareKeys);
        preferenceSwitch(hardwareKeys, L10n.tr("游戏手柄透传"), PhysicalGamepadBridge.PREF_PASSTHROUGH_ENABLED, true, checked -> {
            if (physicalGamepad != null) physicalGamepad.setPassthroughEnabled(checked);
            refreshSettingsGamepadCount();
        });
        ui.divider(hardwareKeys);
        preferenceSwitch(hardwareKeys, L10n.tr("手柄震动反馈"), PhysicalGamepadBridge.PREF_RUMBLE_ENABLED, true, checked -> {
            if (physicalGamepad != null) physicalGamepad.setRumbleEnabled(checked);
        });
        gamepadSettingsCount = text("", 12, false);
        gamepadSettingsCount.setTextColor(ui.secondary);
        gamepadSettingsCount.setPadding(dp(16), dp(8), dp(16), dp(4));
        content.addView(gamepadSettingsCount);
        refreshSettingsGamepadCount();
        footer(content, L10n.tr("仅在前台远控时替代应用收到的实体按键，不拦截系统保留键。本机 Caps Lock 状态仍可能改变。"));

        // 编码与网络
        LinearLayout codecCard = section(content, L10n.tr("视频编码与网络"), MobileUi.SETTINGS_CARD_RADIUS);
        LinearLayout codecPad = column();
        codecPad.setPadding(dp(12), dp(10), dp(12), dp(10));
        codecPad.addView(text(L10n.tr("视频编码格式"), 14, false));
        ui.gap(codecPad, 6);
        int codecIndex = Math.max(0, Math.min(3, preferences.getInt(NativeSession.PREFERRED_VIDEO_CODEC_PREFERENCE, 0)));
        codecPad.addView(segments(new String[]{L10n.tr("自动"), "H.264", "H.265", "AV1"}, codecIndex, true,
                index -> preferences.edit().putInt(NativeSession.PREFERRED_VIDEO_CODEC_PREFERENCE, index).apply()));
        codecCard.addView(codecPad);
        ui.divider(codecCard);
        preferenceSwitch(codecCard, L10n.tr("强制中继连接"), NativeSession.FORCE_RELAY_PREFERENCE, false, checked -> {});
        ui.gap(content, 12);
        serverSettings(content, serverExpanded);

        // 本机身份与配对指纹
        identitySummary=text("",12,false);identitySummary.setTextColor(ui.secondary);identitySummary.setGravity(Gravity.CENTER);identitySummary.setPadding(dp(16),dp(12),dp(16),0);identitySummary.setTextIsSelectable(true);content.addView(identitySummary);renderSignaling();
        TextView accessHint = text(L10n.tr("本设备仅作为控制端使用，无访问密码"), 12, false);
        accessHint.setTextColor(ui.secondary);
        accessHint.setGravity(Gravity.CENTER);
        accessHint.setPadding(dp(16), dp(4), dp(16), dp(16));
        content.addView(accessHint);
        LinearLayout trust=section(content,L10n.tr("本机配对信息"),MobileUi.SETTINGS_CARD_RADIUS);
        link(trust,L10n.tr("查看指纹"),"",this::showPairingInfo);
    }
    private void refreshSettingsGamepadCount() {
        if (gamepadSettingsCount == null) return;
        int count = physicalGamepad == null ? 0 : physicalGamepad.connectedGamepadCount();
        boolean passthrough = physicalGamepad != null && physicalGamepad.isPassthroughEnabled();
        String label = count > 0 ? L10n.format("已连接 {0} 个手柄", count)
                : passthrough ? L10n.tr("未检测到本地手柄") : "";
        gamepadSettingsCount.setText(label);
        gamepadSettingsCount.setVisibility(label.isEmpty() ? View.GONE : View.VISIBLE);
    }
    private EditText serverField(LinearLayout parent, int id, String title, String hint, int inputType) {
        TextView label = text(title, 14, false);
        parent.addView(label);
        ui.gap(parent, 6);
        EditText input = field(hint, inputType);
        input.setId(id);
        label.setLabelFor(input.getId());
        input.setContentDescription(title);
        input.setPaddingRelative(dp(14), dp(8), dp(14), dp(8));
        input.setMinHeight(dp(48));
        parent.addView(input, ui.size(-1, -2));
        return input;
    }

    private void serverSettings(LinearLayout content, boolean expanded) {
        boolean custom = !host.equals("api.crossdesk.cn") || port != 9099;
        LinearLayout card = section(content, "", MobileUi.SETTINGS_CARD_RADIUS);
        String title = L10n.tr("服务器");
        LinearLayout header = linkRow(card, title, custom ? L10n.tr("自定义") : L10n.tr("默认"));
        TextView detail = (TextView) header.getChildAt(1);
        TextView arrow = (TextView) header.getChildAt(2);
        arrow.setText("›");
        arrow.setGravity(Gravity.CENTER);
        arrow.setMinWidth(dp(16));
        LinearLayout.LayoutParams arrowLp = (LinearLayout.LayoutParams) arrow.getLayoutParams();
        if (arrowLp != null) {
            arrowLp.setMarginStart(dp(4));
            arrow.setLayoutParams(arrowLp);
        }

        LinearLayout fields = column();
        fields.setId(R.id.server_fields);
        fields.setVisibility(expanded ? View.VISIBLE : View.GONE);
        arrow.setRotation(expanded ? 90 : 0);
        card.addView(fields);
        ui.divider(fields);
        LinearLayout form = column();
        form.setPaddingRelative(dp(16), 0, dp(16), dp(12));
        fields.addView(form);
        Switch toggle = new Switch(this);
        toggle.setId(R.id.custom_server);
        toggle.setText(L10n.tr("使用自定义服务器"));
        toggle.setTextSize(16);
        toggle.setTextColor(ui.ink);
        toggle.setSwitchPadding(dp(12));
        toggle.setMinimumHeight(dp(48));
        toggle.setChecked(custom);
        form.addView(toggle, ui.size(-1, -2));

        LinearLayout endpoint = column();
        form.addView(endpoint);
        int addressType = InputType.TYPE_CLASS_TEXT | InputType.TYPE_TEXT_VARIATION_URI;
        EditText address = serverField(endpoint, R.id.server_address, L10n.tr("服务器地址"), "server.example.com", addressType);
        address.setText(custom ? host : "");
        ui.gap(endpoint, 12);
        EditText number = serverField(endpoint, R.id.server_port, L10n.tr("服务器端口"), "9099", InputType.TYPE_CLASS_NUMBER);
        number.setText(custom ? String.valueOf(port) : "");
        ui.gap(endpoint, 12);
        endpoint.setVisibility(custom ? View.VISIBLE : View.GONE);
        toggle.setOnCheckedChangeListener((button, checked) -> {
            endpoint.setVisibility(checked ? View.VISIBLE : View.GONE);
            String value = checked ? L10n.tr("自定义") : L10n.tr("默认");
            detail.setText(value);
            header.setContentDescription(title + "，" + value);
        });

        EditText proxy = serverField(form, R.id.network_proxy, L10n.tr("网络代理"), "proxy:8080", addressType);
        proxy.setText(preferences.getString(NativeSession.PROXY_PREFERENCE, ""));
        ui.gap(form, 6);
        TextView hint = text(L10n.tr("留空时直接连接。"), 13, false);
        hint.setTextColor(ui.secondary);
        form.addView(hint);

        Switch sessionProxy = new Switch(this);
        sessionProxy.setId(R.id.session_proxy);
        sessionProxy.setText(L10n.tr("远控数据也使用代理"));
        sessionProxy.setTextSize(16);
        sessionProxy.setTextColor(ui.ink);
        sessionProxy.setSwitchPadding(dp(12));
        sessionProxy.setMinimumHeight(dp(48));
        sessionProxy.setChecked(preferences.getBoolean(NativeSession.SESSION_PROXY_PREFERENCE, false));
        form.addView(sessionProxy, ui.size(-1, -2));
        Runnable saveAndCollapse = () -> {
            if (!saveNetworkSettings(toggle.isChecked(), address, number, proxy, sessionProxy.isChecked())) return;
            hideKeyboard();
            fields.setVisibility(View.GONE);
            arrow.setRotation(0);
            boolean savedCustom = !host.equals("api.crossdesk.cn") || port != 9099;
            toggle.setChecked(savedCustom);
            address.setText(savedCustom ? host : "");
            number.setText(savedCustom ? String.valueOf(port) : "");
            proxy.setText(preferences.getString(NativeSession.PROXY_PREFERENCE, ""));
        };
        ui.divider(fields);
        fields.addView(ui.action(L10n.tr("完成"), ui.blue, saveAndCollapse));
        header.setOnClickListener(v -> {
            if (fields.getVisibility() == View.VISIBLE) saveAndCollapse.run();
            else {
                fields.setVisibility(View.VISIBLE);
                arrow.setRotation(90);
            }
        });
        backAction = () -> {
            if (fields.getVisibility() != View.VISIBLE || saveNetworkSettings(toggle.isChecked(), address, number, proxy, sessionProxy.isChecked())) {
                hideKeyboard();
                if ("advanced-settings".equals(page)) settings(); else home("");
            }
        };
    }
    private void preferenceSwitch(LinearLayout card, String label, String preference, boolean defaultValue,
                                  java.util.function.Consumer<Boolean> update) {
        LinearLayout item = row();
        item.setGravity(Gravity.CENTER_VERTICAL);
        item.setMinimumHeight(dp(48));
        item.setPadding(dp(16), dp(10), dp(16), dp(10));
        LinearLayout.LayoutParams labelLp = new LinearLayout.LayoutParams(0, -2, 1);
        labelLp.setMarginEnd(dp(12));
        item.addView(text(label, 16, false), labelLp);
        Switch toggle = new Switch(this);
        toggle.setContentDescription(label);
        toggle.setChecked(preferences.getBoolean(preference, defaultValue));
        toggle.setOnCheckedChangeListener((button, checked) -> {
            preferences.edit().putBoolean(preference, checked).apply();
            update.accept(checked);
        });
        item.addView(toggle);
        card.addView(item);
    }
    private void showPairingInfo(){
        NativeSession.pairingInfo(this,localIdentity,info->{
            if(isFinishing()||isDestroyed()||(!page.equals("settings")&&!page.equals("advanced-settings")))return;
            if(info==null){toast(L10n.tr("安全存储不可用，请解锁设备后重试"));return;}
            TextView fingerprint=text(info.optString("fingerprint").replaceAll("(.{4})(?!$)","$1 "),14,false);
            fingerprint.setTypeface(android.graphics.Typeface.MONOSPACE);fingerprint.setTextIsSelectable(true);fingerprint.setPadding(dp(24),dp(16),dp(24),dp(16));
            new AlertDialog.Builder(this).setTitle(L10n.tr("本机配对信息"))
                .setMessage(L10n.tr("将配对信息添加到被控端的可信设备列表，并核对指纹。"))
                .setView(fingerprint).setNegativeButton(L10n.tr("取消"),null)
                .setPositiveButton(L10n.tr("复制配对信息"),(dialog,which)->{
                    try{((ClipboardManager)getSystemService(CLIPBOARD_SERVICE)).setPrimaryClip(ClipData.newPlainText("CrossDeck",info.getString("pairing")));toast(L10n.tr("配对信息已复制。"));}
                    catch(Exception error){toast(L10n.tr("无法复制配对信息，请重试。"));}
                }).show();
        });
    }
    private void confirmPreviewSaving(){
        previewDialog=new AlertDialog.Builder(this).setTitle(L10n.tr("保存远程画面预览？"))
            .setMessage(L10n.tr("预览可能包含远程电脑上的个人或工作信息。开启后，每次连接会自动将一张画面保存在本机并显示在最近连接中。你可以随时关闭并清除。"))
            .setNegativeButton(L10n.tr("取消"),null).setPositiveButton(L10n.tr("开启保存"),(d,w)->previews.setEnabled(true)).show();
        previewDialog.setOnDismissListener(d->{previewDialog=null;renderPreviews();});
    }
    private void confirmClearPreviews(){
        previewDialog=new AlertDialog.Builder(this).setTitle(L10n.tr("清除预览图？"))
            .setMessage(L10n.tr("将删除本机保存的所有远程预览图，保留连接记录和密码。")+(previews.enabled()?L10n.tr("后续连接仍会保存新的预览图。"):""))
            .setNegativeButton(L10n.tr("取消"),null).setPositiveButton(L10n.tr("清除"),(d,w)->previews.clear()).show();
        previewDialog.setOnDismissListener(d->previewDialog=null);
    }
    private void renderPreviews(){
        if(previews==null)return;
        if(!previews.enabled()||previews.cleaning)previewCapture=null;
        if(previewSwitch!=null){updatingPreviewSwitch=true;previewSwitch.setChecked(previews.enabled());previewSwitch.setEnabled(preferences.getBoolean("networkConsent",false)&&!previews.cleaning);updatingPreviewSwitch=false;}
        if(clearPreviewsButton!=null){clearPreviewsButton.setText(previews.cleaning?L10n.tr("正在清除…"):L10n.tr("清除预览图"));clearPreviewsButton.setEnabled(!previews.cleaning);}
        if(previewCleanupError!=null){previewCleanupError.setText(previews.cleanupError);previewCleanupError.setVisibility(previews.cleanupError.isEmpty()?View.GONE:View.VISIBLE);}
        for(Runnable card:previewCards)card.run();
    }
    private void capturePreviewIfNeeded(){
        if(!ready||video==null||previewCapture==null||previewCopying||!previews.current(previewCapture))return;
        if(!history.contains(serverKey(),connectedRemote)){previewCapture=null;return;}
        RemotePreviewStore.Capture capture=previewCapture;NativeSession source=session;previewCopying=true;
        video.capturePreview(bitmap->{
            if(session!=source||previewCapture!=capture||!previews.current(capture)){if(bitmap!=null)bitmap.recycle();return;}
            previewCopying=false;
            if(bitmap!=null){previewCapture=null;previews.save(capture,bitmap);}
            else if(++previewAttempts>=3)previewCapture=null;
        });
    }
    private SegmentedControl segments(String[] titles,int selected,boolean enabled,java.util.function.IntConsumer changed){
        return new SegmentedControl(ui,titles,selected,enabled,changed);
    }
    private boolean saveNetworkSettings(boolean custom, EditText address, EditText number, EditText proxy, boolean full) {
        String name = "api.crossdesk.cn";
        int value = 9099;
        if (custom) {
            name = address.getText().toString().trim();
            if (name.length() > 253 || !name.matches("[A-Za-z0-9.-]+") || name.startsWith(".") || name.endsWith(".")) {
                address.setError(L10n.tr("填写主机名或 IPv4 地址，不含协议和路径"));
                return false;
            }
            try { value = Integer.parseInt(number.getText().toString()); }
            catch (NumberFormatException e) { number.setError(L10n.tr("请输入 1–65535 范围内的端口")); return false; }
            if (value < 1 || value > 65535) { number.setError(L10n.tr("端口范围为 1–65535")); return false; }
        }
        String normalized = NativeSession.normalizeProxy(proxy.getText().toString(), full);
        if (normalized == null) {
            proxy.setError(L10n.tr("请检查代理地址和账号设置。"));
            return false;
        }
        host = name;
        port = value;
        preferences.edit().putString("host", host).putInt("port", port)
                .putString(NativeSession.PROXY_PREFERENCE, normalized)
                .putBoolean(NativeSession.SESSION_PROXY_PREFERENCE, full && !normalized.isEmpty()).apply();
        ensureSignaling();
        return true;
    }
    private void announcements(){
        installRoot("announcements",false);LinearLayout bar=navigation(L10n.tr("通知公告"),()->home(""));
        bar.removeViewAt(bar.getChildCount()-1);announcementRefresh=ui.iconButton("refresh",L10n.tr("刷新公告"),announcementInbox::refresh);bar.addView(announcementRefresh,ui.size(44,44));
        announcementView=new AnnouncementView(ui,announcementInbox,null,this::announcementDetail,this::connectAnnouncements);
        root.addView(announcementView,new LinearLayout.LayoutParams(-1,0,1));announcementInbox.refresh();renderAnnouncements();
    }
    private void announcementDetail(AnnouncementInbox.Item item){
        installRoot("announcement-detail",false);navigation(L10n.tr("公告详情"),this::announcements);
        announcementView=new AnnouncementView(ui,announcementInbox,item,this::announcementDetail,this::connectAnnouncements);
        root.addView(announcementView,new LinearLayout.LayoutParams(-1,0,1));announcementInbox.markRead(item);
    }
    private void connectAnnouncements(){
        if(!preferences.getBoolean("networkConsent",false))consent(()->{ensureSignaling();renderAnnouncements();});
        else{stopSignaling();ensureSignaling();}
    }
    private void renderAnnouncements(){
        if(announcementBadge!=null){int unread=announcementInbox.unread;announcementBadge.setText(unread>99?"99+":String.valueOf(unread));announcementBadge.setVisibility(unread>0?View.VISIBLE:View.GONE);
            if(android.os.Build.VERSION.SDK_INT>=30)((View)announcementBadge.getParent()).setStateDescription(unread>0?L10n.format("{0} 条未读",unread):L10n.tr("无未读公告"));}
        if(announcementRefresh!=null){boolean enabled=announcementInbox.isConnected()&&!announcementInbox.loading;announcementRefresh.setEnabled(enabled);announcementRefresh.setAlpha(enabled?1:.4f);}
        if(announcementView!=null)announcementView.render();
    }
    @Override public void announcement(JSONObject message){
        if(!preferences.getBoolean("networkConsent",false)||signalState!=1)return;
        if("announcements_changed".equals(message.optString("type")))announcementInbox.catalogChanged(message.optBoolean("reset_pages"));else announcementInbox.receive(message);
    }
    @Override public void announcementFailed(String requestId){announcementInbox.failed(requestId);}
    private void privacyPage(){
        LinearLayout content=formPage("privacy",L10n.tr("隐私与授权"),this::settings);LinearLayout card=section(content,"");boolean consent=preferences.getBoolean("networkConsent",false);link(card,L10n.tr("授权状态"),consent?L10n.tr("已授权"):L10n.tr("未授权"),()->{});ui.divider(card);link(card,L10n.tr("隐私政策"),"",this::privacyPolicyPage);
        footer(content,L10n.tr("设备身份及选择保存的访问密码使用 Android Keystore 加密。连接记录仅保存在本机，不纳入设备备份。会话结束时清除应用内缓存的远端剪贴板文本。离开应用后通过画中画或连接通知保持会话，可在应用或通知中断开。"));
        if(consent)content.addView(ui.action(L10n.tr("撤回联网授权"),ui.red,()->new AlertDialog.Builder(this).setTitle(L10n.tr("撤回联网授权？")).setMessage(L10n.tr("撤回后将停止远程连接、关闭画面预览保存并清除已有预览。连接记录和密码会保留，重新连接前需再次授权。")).setNegativeButton(L10n.tr("取消"),null).setPositiveButton(L10n.tr("撤回"),(d,w)->{preferences.edit().putBoolean("networkConsent",false).apply();appUpdateInstaller.stop();appUpdates.setEnabled(false);previews.setEnabled(false);stopSignaling();announcementInbox.reset();privacyPage();}).show()));else content.addView(ui.primary(L10n.tr("阅读并授权"),()->consent(this::privacyPage)));
    }
    private void privacyPolicyPage(){
        installRoot("privacy-policy",false);navigation(L10n.tr("隐私政策"),this::privacyPage);
        root.addView(new PrivacyPolicyDocument(this).view(ui),new LinearLayout.LayoutParams(-1,0,1));
    }
    String applicationVersion(){
        try{return getPackageManager().getPackageInfo(getPackageName(),0).versionName;}catch(android.content.pm.PackageManager.NameNotFoundException error){return "";}
    }
    View updateDot(){View dot=new View(this);dot.setBackground(ui.background(DANGER_FILL,4));dot.setImportantForAccessibility(View.IMPORTANT_FOR_ACCESSIBILITY_NO);return dot;}
    boolean hasNetworkConsent(){return preferences.getBoolean("networkConsent",false);}
    void checkAppUpdates(){
        appUpdateInstaller.resetFailure();
        if(hasNetworkConsent())appUpdates.checkNow();
        else consent(appUpdates::checkNow);
    }
    void downloadAppUpdate(){
        if(foreground&&hasNetworkConsent())appUpdateInstaller.start(appUpdates.updatePackage);
    }
    private void openExternalUrl(String url) {
        Uri uri = Uri.parse(url);
        if (!"https".equals(uri.getScheme()) && !"http".equals(uri.getScheme())) return;
        try {
            startActivity(new Intent(Intent.ACTION_VIEW, uri).addCategory(Intent.CATEGORY_BROWSABLE));
        } catch (ActivityNotFoundException error) {
            toast(L10n.tr("未找到可打开链接的浏览器"));
        }
    }
    private void renderAppUpdates(){
        boolean available=appUpdates.updateAvailable();
        if(settingsUpdateDot!=null)settingsUpdateDot.setVisibility(available?View.VISIBLE:View.GONE);
        if(aboutUpdateDot!=null)aboutUpdateDot.setVisibility(available?View.VISIBLE:View.GONE);
        if(aboutUpdateLabel!=null)aboutUpdateLabel.setVisibility(available?View.VISIBLE:View.GONE);
        if(settingsUpdateButton!=null)settingsUpdateButton.setContentDescription(available?L10n.tr("设置，有新版本"):L10n.tr("设置"));
        if(aboutUpdateRow!=null)aboutUpdateRow.setContentDescription(available?L10n.tr("关于，有新版本"):L10n.tr("关于"));
        if(settingsCheckUpdateBtn!=null){
            boolean consent=hasNetworkConsent();
            boolean downloading=appUpdateInstaller.status==AppUpdateInstaller.Status.DOWNLOADING;
            boolean busy=downloading||appUpdateInstaller.status==AppUpdateInstaller.Status.INSTALLING;
            boolean canDownload=consent&&!busy&&appUpdates.updatePackage!=null;
            if(settingsInlineUpdateDot!=null)settingsInlineUpdateDot.setVisibility(available?View.VISIBLE:View.GONE);
            if(settingsInlineUpdateBadge!=null)settingsInlineUpdateBadge.setVisibility(available?View.VISIBLE:View.GONE);
            if(settingsUpdateAvailableLink!=null){
                settingsUpdateAvailableLink.setText(available?L10n.format("新版本可用：v{0}",appUpdates.availableVersion):"");
                settingsUpdateAvailableLink.setVisibility(available?View.VISIBLE:View.GONE);
            }
            if(settingsUpdateProgress!=null){
                settingsUpdateProgress.setVisibility(downloading?View.VISIBLE:View.GONE);
                settingsUpdateProgress.setProgress(appUpdateInstaller.progress);
            }
            if(settingsDownloadUpdateBtn!=null){
                settingsDownloadUpdateBtn.setVisibility(canDownload?View.VISIBLE:View.GONE);
            }
            if(settingsCancelDownloadBtn!=null){
                settingsCancelDownloadBtn.setVisibility(downloading?View.VISIBLE:View.GONE);
            }
            settingsCheckUpdateBtn.setVisibility(!downloading&&!canDownload?View.VISIBLE:View.GONE);
            boolean checkEnabled=!busy&&appUpdates.status!=AppUpdateChecker.Status.CHECKING;
            settingsCheckUpdateBtn.setEnabled(checkEnabled);
            settingsCheckUpdateBtn.setAlpha(checkEnabled?1f:.5f);
            if(settingsUpdateStatusLabel!=null){
                String checkStatus=switch(appUpdates.status){
                    case CHECKING -> L10n.tr("正在检查更新…");
                    case UP_TO_DATE -> L10n.tr("当前已是最新版本");
                    case FAILED -> L10n.tr("检查失败，请稍后重试");
                    default -> "";
                };
                String updateMessage=!consent?L10n.tr("完成隐私授权后可检查更新"):switch(appUpdateInstaller.status){
                    case DOWNLOADING -> appUpdateInstaller.progress<100
                            ? L10n.tr("正在下载更新…")+" "+appUpdateInstaller.progress+"%"
                            : L10n.tr("正在准备安装…");
                    case INSTALLING -> L10n.tr("正在准备安装…");
                    case DOWNLOAD_FAILED -> L10n.tr("下载失败，请重试");
                    case INVALID_PACKAGE -> L10n.tr("更新包校验失败。请从官网下载安装。");
                    case INSTALL_FAILED -> L10n.tr("更新未完成，可重试或手动安装。");
                    case IDLE -> checkStatus;
                };
                settingsUpdateStatusLabel.setText(updateMessage);
                settingsUpdateStatusLabel.setVisibility(updateMessage.isEmpty()?View.GONE:View.VISIBLE);
                boolean error=switch(appUpdateInstaller.status){
                    case DOWNLOAD_FAILED, INVALID_PACKAGE, INSTALL_FAILED -> true;
                    case IDLE -> appUpdates.status==AppUpdateChecker.Status.FAILED;
                    default -> false;
                };
                boolean upToDate=consent&&appUpdateInstaller.status==AppUpdateInstaller.Status.IDLE
                        &&appUpdates.status==AppUpdateChecker.Status.UP_TO_DATE;
                settingsUpdateStatusLabel.setTextColor(consent&&error?ui.red:upToDate?ui.green:ui.secondary);
            }
        }
        if(aboutPages!=null&&page.equals("about"))aboutPages.renderUpdates();
    }
    private AboutPages aboutPages(){
        if(aboutPages==null)aboutPages=new AboutPages(this,ui,this::settings,appUpdates,appUpdateInstaller);
        return aboutPages;
    }
    private void about(){ aboutPages().show(); }
    private void sendText(String value){sendTextEdit(0,value);}
    private boolean sendTextEdit(int count,String value){
        if(session==null)return false;
        if(session.textEdit(count,value))return true;
        toast(L10n.tr("当前远端不支持直接输入此文本，请使用支持文本输入的被控端版本，或通过剪贴板发送"));return false;
    }
    private void sendKeyChord(int code, int... modifiers) {
        if (!ready || session == null) return;
        // Capture ownership on the input thread before queuing the chord on RTC.
        int[] addedModifiers = Arrays.stream(RemoteShortcuts.normalize(modifiers))
                .filter(modifier -> !physicalKeyboard.isHeld(modifier)).toArray();
        session.chord(code, addedModifiers, !physicalKeyboard.isHeld(code));
    }
    private void shortcut(int code){sendKeyChord(code, hostPlatform.equals("macos") ? 0x5B : 0x11);}
    private List<String> buildDisplayLabels() {
        List<String> labels = new ArrayList<>();
        int count = Math.min(displays.length(), 8);
        for (int i = 0; i < count; i++) {
            JSONObject display = displays.optJSONObject(i);
            String name = display == null ? "" : display.optString("name", "");
            labels.add(name.isEmpty() ? L10n.format("屏幕 {0}", i + 1) : (i + 1) + " · " + name);
        }
        return labels;
    }
    private void switchDisplayTo(int index) {
        if (!ready || session == null) return;
        int count = Math.min(displays.length(), 8);
        if (index < 0 || index >= count) return;
        if (index != selectedDisplay && video != null) video.resetViewport();
        selectedDisplay = index;
        session.control(4, index);
        if (controls != null) {
            controls.setDisplayList(buildDisplayLabels(), selectedDisplay);
            controls.displayResolutions(displayResolutions, selectedDisplay);
            controls.displayDpi(displayDpi, selectedDisplay);
            controls.resetVideoStatistics();
        }
        if (displayDpi.needsQuery(selectedDisplay)) queryDisplayDpi(selectedDisplay);
    }
    private void selectDisplay(){
        if(!ready)return;List<String> list=buildDisplayLabels();if(list.isEmpty()){toast(L10n.tr("等待远端屏幕信息"));return;}
        String[] labels=list.toArray(new String[0]);
        if(displayDialog!=null)displayDialog.dismiss();
        AlertDialog dialog=new AlertDialog.Builder(this).setTitle(L10n.tr("显示器")).setItems(labels,(d,w)->switchDisplayTo(w)).create();
        displayDialog=dialog;
        dialog.setOnDismissListener(d->{if(displayDialog==dialog)displayDialog=null;});
        dialog.show();
    }
    private void secureAttention(){
        if(!ready||session==null||!hostPlatform.equals("windows"))return;
        if(!remoteServiceAvailable){controlFeedback(L10n.tr("请在远端启用 CrossDesk 系统服务后重试"));return;}
        session.secureAttention();
    }
    private void lockWorkstation(){
        if(!ready||session==null||session.isViewOnly())return;
        if ("windows".equals(hostPlatform)) {
            session.lockWorkstation();
        } else if ("macos".equals(hostPlatform)) {
            sendKeyChord(81, 17, 91); // Ctrl+Cmd+Q
            toast(L10n.tr("已发送锁屏指令"));
        } else {
            sendKeyChord(76, 91); // Super+L
            toast(L10n.tr("已发送锁屏指令"));
        }
    }
    private void restartRemoteHost() {
        if (!ready || session == null || session.isViewOnly()) return;
        if ("windows".equals(hostPlatform)) {
            if (remoteServiceAvailable) {
                session.secureAttention();
                toast(L10n.tr("已唤起远端系统安全界面，请在电源选项中选择重启"));
            } else {
                sendKeyChord(88, 91); // Win+X quick link menu
                toast(L10n.tr("已打开远端快捷菜单，请在关机或注销中选择重启"));
            }
        } else if ("macos".equals(hostPlatform)) {
            toast(L10n.tr("请在远端左上角系统菜单中选择重新启动"));
        } else {
            toast(L10n.tr("请在远端系统菜单中选择重新启动"));
        }
    }
    private void chooseFile(){
        if(!ready||session==null)return;
        openDocument(new Intent(Intent.ACTION_OPEN_DOCUMENT).addCategory(Intent.CATEGORY_OPENABLE)
                .setType("*/*").putExtra(Intent.EXTRA_ALLOW_MULTIPLE,true),null);
    }
    private void saveReceivedFile(java.io.File file){
        if(session==null||!session.files.canSave(file))return;
        openDocument(new Intent(Intent.ACTION_CREATE_DOCUMENT).addCategory(Intent.CATEGORY_OPENABLE)
                .setType("application/octet-stream").putExtra(Intent.EXTRA_TITLE,file.getName()),file);
    }
    private void openDocument(Intent intent,java.io.File toSave){
        if(!ready||session==null||documentSession!=null)return;
        documentSession=session;documentToSave=toSave;releaseKeys();
        // 使用独立请求号，防止旧会话的迟到结果覆盖当前正在选择的文件。
        documentRequest=nextDocumentRequest++;
        if (nextDocumentRequest > 0xffff) nextDocumentRequest = 1000;
        pictureInPicture.choosingDocument(true);updatePictureInPicture();
        try{startActivityForResult(intent,documentRequest);mainHandler.postDelayed(documentTimeout,5*60*1000);}
        catch(android.content.ActivityNotFoundException error){documentSession=null;documentToSave=null;pictureInPicture.choosingDocument(false);updatePictureInPicture();controlFeedback(L10n.tr("此设备没有可用的文件选择器"));}
    }
    void exportDiagnostics() {
        if (isFinishing() || isDestroyed()) return;
        int requestCode = nextDocumentRequest++;
        if (nextDocumentRequest > 0xffff) nextDocumentRequest = 1000;
        diagnosticsExportRequest = requestCode;
        Intent intent = new Intent(Intent.ACTION_CREATE_DOCUMENT)
                .addCategory(Intent.CATEGORY_OPENABLE)
                .setType("application/zip")
                .putExtra(Intent.EXTRA_TITLE, DiagnosticsExporter.suggestedFileName());
        try {
            startActivityForResult(intent, requestCode);
        } catch (android.content.ActivityNotFoundException error) {
            diagnosticsExportRequest = -1;
            toast(L10n.tr("此设备没有可用的文件选择器"));
        }
    }
    @Override protected void onActivityResult(int request,int result,Intent data){
        super.onActivityResult(request,result,data);
        if(appUpdateInstaller.onActivityResult(request,data))return;
        if (request == diagnosticsExportRequest && diagnosticsExportRequest != -1) {
            diagnosticsExportRequest = -1;
            if (result != RESULT_OK || data == null || !isDocumentUri(data.getData())) return;
            toast(L10n.tr("正在导出…"));
            DiagnosticsExporter.exportToUri(this, data.getData(), applicationVersion(), host, port, status -> {
                if (isFinishing() || isDestroyed()) return;
                String msg = switch (status) {
                    case OK -> L10n.tr("诊断日志已导出，请将 ZIP 附到 GitHub Issue。");
                    case EMPTY -> L10n.tr("没有找到可导出的日志。");
                    case TOO_LARGE -> L10n.tr("日志文件过大，无法导出。");
                    case FAILED -> L10n.tr("文件保存失败，请重试");
                };
                toast(msg);
            });
            return;
        }
        if(documentSession==null||request!=documentRequest)return;
        NativeSession source=documentSession;java.io.File saved=documentToSave;
        documentSession=null;documentToSave=null;mainHandler.removeCallbacks(documentTimeout);
        pictureInPicture.choosingDocument(false);updatePictureInPicture();
        if(source!=session||!ready||result!=RESULT_OK||data==null)return;
        if(saved==null)source.sendFiles(pickedFiles(data));
        else if(isDocumentUri(data.getData()))source.saveFile(saved,data.getData());
    }
    static Set<Uri> pickedFiles(Intent data){
        Set<Uri> uris=new LinkedHashSet<>();
        ClipData clip=data.getClipData();
        if(clip!=null)for(int i=0;i<clip.getItemCount();i++){
            Uri uri=clip.getItemAt(i).getUri();
            if(isDocumentUri(uri))uris.add(uri);
        }
        // 单选提供者可能只返回 data，多选时也有提供者在两处返回同一个 URI。
        if(isDocumentUri(data.getData()))uris.add(data.getData());
        return uris;
    }
    private static boolean isDocumentUri(Uri uri){
        // 只接受系统文档提供者返回的授权 URI，避免读取或覆盖任意本地路径。
        return uri!=null&&"content".equals(uri.getScheme())&&!TextUtils.isEmpty(uri.getAuthority());
    }
    @Override public void fileBrowserChanged(JSONObject event) {
        if (!ready) return;
        if (standaloneFilesView != null) standaloneFilesView.fileBrowserChanged(event);
        if (controls != null) controls.fileBrowserChanged(event);
    }
    @Override public void filesChanged(String feedback){
        if(!ready||session==null)return;
        if (standaloneFilesView != null) standaloneFilesView.filesChanged();
        if (controls != null) controls.filesChanged();
        if(!feedback.isEmpty())toast(feedback);
    }
    @Override public void controlFeedback(String message){
        toast(message);
    }
    private void updateClipboardFocus() {
        if (session == null) return;
        boolean focused = hasWindowFocus() || (clipboardDialog != null &&
                clipboardDialog.isShowing() && clipboardDialog.getWindow().getDecorView().hasWindowFocus());
        session.clipboardSync.setFocused(focused && foreground && resumed && ready && hasNetworkConsent() &&
                "session".equals(page) && !pictureInPictureUi && !isInPictureInPictureMode() &&
                !session.isClosed() && !session.isViewOnly());
    }

    private void clipboard() {
        NativeSession target = session;
        if (!ready || target == null || target.isViewOnly()) return;
        if (clipboardDialog != null) clipboardDialog.dismiss();
        java.util.function.BooleanSupplier active = () -> ready && session == target && !target.isClosed() && !target.isViewOnly();
        Dialog dialog = new Dialog(this);
        clipboardDialog = dialog;
        LinearLayout sheet = column();
        sheet.setPadding(dp(20), dp(10), dp(20), dp(20));
        sheet.setBackground(ui.background(ui.background, 24));

        View handle = new View(this);
        handle.setBackground(ui.background(ui.mutedIcon, 3));
        LinearLayout.LayoutParams hp = ui.size(36, 5);
        hp.gravity = Gravity.CENTER_HORIZONTAL;
        sheet.addView(handle, hp);
        ui.gap(sheet, 14);

        LinearLayout header = row();
        header.addView(text(L10n.tr("剪贴板"), 20, true), new LinearLayout.LayoutParams(0, -2, 1));
        header.addView(ui.iconButton("close", L10n.tr("关闭"), dialog::dismiss), ui.size(36, 36));
        sheet.addView(header);
        ui.gap(sheet, 12);

        LinearLayout syncCard = column();
        ui.card(syncCard, 14);
        syncCard.setPadding(dp(14), dp(10), dp(14), dp(10));
        LinearLayout syncRow = row();
        syncRow.setGravity(Gravity.CENTER_VERTICAL);
        TextView syncLabel = text(L10n.tr("双向自动同步文本剪贴板"), 14, true);
        syncRow.addView(syncLabel, new LinearLayout.LayoutParams(0, -2, 1));
        Switch sync = new Switch(this);
        sync.setContentDescription(L10n.tr("双向自动同步文本剪贴板"));
        sync.setChecked(preferences.getBoolean(CLIPBOARD_AUTO_SYNC, false) || target.clipboardSync.enabled());
        sync.setOnCheckedChangeListener((button, checked) -> {
            preferences.edit().putBoolean(CLIPBOARD_AUTO_SYNC, checked).apply();
            if (!active.getAsBoolean()) return;
            if (checked) updateClipboardFocus();
            target.clipboardSync.setEnabled(checked);
            if (controls != null) controls.refreshSessionControls();
        });
        syncRow.addView(sync);
        syncCard.addView(syncRow);
        ui.gap(syncCard, 4);
        TextView hint = text(L10n.tr("开启后将跨会话保持同步。返回前台时发送新复制的文本，远端复制的文本会同步到本机剪贴板。"), 11, false);
        hint.setTextColor(ui.secondary);
        syncCard.addView(hint);
        sheet.addView(syncCard);
        ui.gap(sheet, 12);

        EditText input = field(L10n.tr("要发送到远端的文本"),
                InputType.TYPE_CLASS_TEXT | InputType.TYPE_TEXT_FLAG_MULTI_LINE);
        input.setSingleLine(false);
        input.setMinLines(3);
        input.setMaxLines(5);
        input.setGravity(Gravity.TOP | Gravity.START);
        input.setPadding(dp(14), dp(10), dp(14), dp(10));
        sheet.addView(input, ui.size(-1, -2));
        ui.gap(sheet, 10);

        TextView feedback = text("", 12, false);
        feedback.setTextColor(ui.secondary);
        feedback.setAccessibilityLiveRegion(View.ACCESSIBILITY_LIVE_REGION_POLITE);
        LinearLayout first = row(), second = row();
        clipboardAction(first, L10n.tr("从本机粘贴"), false, false, () -> {
            if (!active.getAsBoolean()) return;
            try {
                String value = ClipboardSync.text(getSystemService(ClipboardManager.class).getPrimaryClip());
                if (!value.isEmpty()) {
                    input.setText(value);
                    feedback.setText("");
                } else {
                    feedback.setText(L10n.tr("剪贴板中没有文本"));
                }
            } catch (SecurityException denied) {
                feedback.setText(L10n.tr("无法访问剪贴板，请重试。"));
            }
        });
        clipboardAction(first, L10n.tr("发送文本"), true, true, () -> {
            if (!active.getAsBoolean()) return;
            target.sendClipboard(input.getText().toString(), error -> {
                if (active.getAsBoolean()) feedback.setText(error.isEmpty() ? L10n.tr("已发送，请在远端粘贴") : error);
            });
        });
        clipboardAction(second, L10n.tr("粘贴到远端"), false, false, () -> { if (active.getAsBoolean()) shortcut(86); });
        clipboardAction(second, L10n.tr("复制到本机"), false, true, () -> {
            if (!active.getAsBoolean()) return;
            if (remoteClipboard.isEmpty()) { feedback.setText(L10n.tr("尚未收到远端文本")); return; }
            try {
                target.clipboardSync.copy(remoteClipboard);
                feedback.setText(L10n.tr("已复制远端文本"));
            } catch (SecurityException denied) {
                feedback.setText(L10n.tr("复制失败，请重试"));
            }
        });
        sheet.addView(first);
        ui.gap(sheet, 8);
        sheet.addView(second);
        ui.gap(sheet, 8);
        sheet.addView(feedback);

        ScrollView scroll = new ScrollView(this);
        scroll.addView(sheet, new FrameLayout.LayoutParams(-1, -2));
        @SuppressWarnings("deprecation") int resizeMode = WindowManager.LayoutParams.SOFT_INPUT_ADJUST_RESIZE;
        dialog.setContentView(scroll);
        Window window = dialog.getWindow();
        if (window != null) {
            window.setBackgroundDrawableResource(android.R.color.transparent);
            window.setSoftInputMode(resizeMode);
            window.setDimAmount(.28f);
        }
        scroll.getViewTreeObserver().addOnWindowFocusChangeListener(focused -> updateClipboardFocus());
        dialog.setOnDismissListener(d -> {
            if (clipboardDialog == dialog) clipboardDialog = null;
            updateClipboardFocus();
        });
        dialog.show();
        sizeClipboardDialog();
    }

    private void sizeClipboardDialog() {
        if (clipboardDialog == null || clipboardDialog.getWindow() == null) return;
        int width = getResources().getConfiguration().screenWidthDp;
        Window window = clipboardDialog.getWindow();
        window.setLayout(width >= 600 ? dp(Math.min(520, width - 48)) : -1, -2);
        window.setGravity(width >= 600 ? Gravity.CENTER : Gravity.BOTTOM);
    }

    private void clipboardAction(LinearLayout row, String label, boolean primary, boolean leftMargin, Runnable action) {
        TextView btn = ui.action(label, primary ? Color.WHITE : ui.ink, action);
        btn.setTextSize(14);
        btn.setMinHeight(dp(42));
        btn.setBackground(ui.background(primary ? ui.primaryFill : (ui.dark ? ui.control : 0xFFEFF1F5), 11));
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(0, dp(42), 1);
        if (leftMargin) lp.leftMargin = dp(8);
        row.addView(btn, lp);
    }
    void licenseDocument(String route,String title,String value,Runnable back){
        installRoot(route,false);navigation(title,back);
        // Bound each selectable accessibility node while keeping every character of long notices.
        java.util.List<String> chunks=new java.util.ArrayList<>();
        for(int start=0;start<value.length();){int end=Math.min(start+4000,value.length());if(end<value.length()){int newline=value.lastIndexOf('\n',end-1);if(newline>start)end=newline+1;else if(Character.isHighSurrogate(value.charAt(end-1)))end--;}chunks.add(value.substring(start,end));start=end;}
        ListView paragraphs=new ListView(this);paragraphs.setId(R.id.page_scroll);paragraphs.setBackgroundColor(ui.surface);paragraphs.setDivider(null);paragraphs.setClipToPadding(false);paragraphs.setPadding(0,dp(8),0,dp(8));
        paragraphs.setAdapter(new ArrayAdapter<String>(this,android.R.layout.simple_list_item_1,chunks){
            @Override public View getView(int position,View reuse,ViewGroup parent){
                TextView item=(TextView)super.getView(position,reuse,parent);item.setTextColor(ui.ink);item.setTextSize(16);item.setAutoLinkMask(android.text.util.Linkify.WEB_URLS);item.setText(getItem(position));item.setTextIsSelectable(true);item.setLinksClickable(true);item.setLinkTextColor(ui.blue);item.setPadding(dp(16),dp(8),dp(16),dp(8));return item;
            }
        });root.addView(paragraphs,new LinearLayout.LayoutParams(-1,0,1));
    }
    private void ensureSignaling(){
        if(!foreground||!preferences.getBoolean("networkConsent",false))return;
        if(signaling!=null&&!signaling.isClosed()&&signalingServer.equals(serverKey())
                && signaling.proxyRemoteSession == preferences.getBoolean(NativeSession.SESSION_PROXY_PREFERENCE, false)
                && signaling.signalingProxy.equals(preferences.getString(NativeSession.PROXY_PREFERENCE, ""))) return;
        if(!announcementServer.equals(serverKey())){announcementInbox.reset();announcementServer=serverKey();}
        stopSignaling();signalState=0;signalError="";signalingServer=serverKey();
        signaling=new NativeSession(this,host,port,"","",this);
        renderSignaling();signaling.start();
    }
    private void stopSignaling(){
        mainHandler.removeCallbacks(presenceTick);recentPresence.setConnected(false,android.os.SystemClock.elapsedRealtime());
        announcementInbox.setConnected(false);
        if(signaling!=null)signaling.close();
        signaling=null;signalingServer="";localIdentity="";signalState=-1;signalError="";renderSignaling();
    }
    private void renderSignaling(){
        boolean consent=preferences.getBoolean("networkConsent",false);
        boolean connected=consent&&signalError.isEmpty()&&signalState==1;
        String label;int tint=ui.warning,background=ui.warningSurface;
        if(!consent)label=L10n.tr("等待隐私授权");
        else if(!signalError.isEmpty()){label=signalError.contains("TLS")?L10n.tr("证书校验失败 · 点击重试"):L10n.tr("连接失败 · 点击重试");tint=ui.red;background=ui.errorSurface;}
        else if(connected){label=L10n.tr("已连接服务器");tint=ui.green;background=ui.successSurface;}
        else if(signalState==7)label=L10n.tr("服务器升级中");
        else label=signalState==0?L10n.tr("正在连接服务器…"):signalState==4?L10n.tr("正在重连服务器…"):L10n.tr("未连接服务器 · 点击重试");
        if(signalBadge!=null){
            android.graphics.drawable.Drawable icon=connected?getDrawable(R.drawable.ic_check_circle):null;
            if(icon!=null){int size=dp(14);icon.setBounds(0,0,size,size);icon.setTint(tint);}
            signalBadge.setCompoundDrawablesRelative(icon,null,null,null);signalBadge.setCompoundDrawablePadding(dp(6));
            signalBadge.setText(label);signalBadge.setTextColor(tint);signalBadge.setBackground(ui.background(background,20));signalBadge.setContentDescription(signalError.isEmpty()?label:signalError+L10n.tr("，点击重试"));
        }
        if(identitySummary!=null)identitySummary.setText(!consent?L10n.tr("完成隐私授权后登记本机身份"):!localIdentity.isEmpty()?L10n.format("本机 ID  {0}",localIdentity):!signalError.isEmpty()?signalError:L10n.tr("正在获取本机 ID…"));
    }
    @Override public void signaling(int state,String deviceId){
        signalState=state;localIdentity=deviceId;signalError="";renderSignaling();
        if(state==1&&session!=null&&!ready)session.connectAs(deviceId);
        if (state == 1 && session == null && remoteUpdateReconnect.isActive()) tickRemoteUpdateReconnect();
        long now=android.os.SystemClock.elapsedRealtime();recentPresence.watch(history.list(serverKey()),now);
        recentPresence.setConnected(foreground&&preferences.getBoolean("networkConsent",false)&&state==1&&!deviceId.isEmpty(),now);
        mainHandler.removeCallbacks(presenceTick);if(recentPresence.isConnected())mainHandler.postDelayed(presenceTick,1000);
        if(preferences.getBoolean("networkConsent",false)){announcementInbox.configure(host,port,deviceId);announcementInbox.setConnected(state==1);}
    }
    @Override public void presence(JSONObject message){recentPresence.receive(message,android.os.SystemClock.elapsedRealtime());}
    @Override public void status(String value){
        if (session != null && status != null) status.setText(value);
        if (session != null && session.isRemoteUpdateOnly() && homeRemoteUpdate != null) {
            homeRemoteUpdate.onConnectionStatus(value);
        }
    }
    private static boolean isNonRetryableDisconnect(String reason) {
        if (reason == null || reason.isEmpty()) return true;
        return reason.equals(L10n.tr("远端已关闭连接"))
                || reason.equals(L10n.tr("远端密码错误"))
                || reason.equals(L10n.tr("找不到该设备 ID"))
                || reason.equals(L10n.tr("直连证书无效"))
                || reason.equals(L10n.tr("当前设备已拒绝连接"))
                || reason.contains(L10n.tr("密码错误"));
    }

    private void cancelSessionAutoReconnect() {
        mainHandler.removeCallbacks(sessionReconnectRunnable);
        sessionAutoReconnectActive = false;
        sessionReconnectAttempt = 0;
        reconnectTargetId = "";
        reconnectExpectedKey = "";
        if (controls != null) {
            controls.showReconnectOverlay(false, false, 0, MAX_SESSION_RECONNECT_ATTEMPTS, "");
        }
    }

    private void enterSessionAutoReconnect(String reason) {
        reconnectTargetId = connectedRemote;
        reconnectExpectedKey = session != null && !session.verifiedKey.isEmpty() ? session.verifiedKey : expectedHostKey;
        reconnectViewOnly = session != null && session.isViewOnly();
        reconnectRememberPassword = rememberPassword;
        reconnectSavedCredential = activeSessionSavedCredential;

        if (remoteUpdateConfirmDialog != null) { remoteUpdateConfirmDialog.dismiss(); remoteUpdateConfirmDialog = null; }
        if (disconnectDialog != null) disconnectDialog.dismiss();
        if (displayDialog != null) { displayDialog.dismiss(); displayDialog = null; }
        if (portForwardDialog != null) { portForwardDialog.dismiss(); portForwardDialog = null; }
        if (clipboardDialog != null) clipboardDialog.dismiss();
        releaseKeys();
        resetPhysicalGamepad(true);
        dismissWindowsUnlock();
        dismissPrivacyUnlockDialog();
        if (backgroundSession != null) {
            BackgroundSession retained = backgroundSession;
            backgroundSession = null;
            retained.detach(this);
            retained.finish("");
        }
        cancelVideoSettingsTimeout();
        cancelDisplayResolutionTimeout();
        cancelDisplayDpiTimeout();
        cancelAutoMatchResolutionTimeout();
        mainHandler.removeCallbacks(autoMatchRotationDebounce);
        if (session != null) {
            if (session.privacyScreen.unlockNotice) {
                privacyRestoreTracker.onLocalUnlock();
            } else if (session.privacyScreen.enabled(android.os.SystemClock.elapsedRealtime())
                    && !session.privacyScreen.isDisableRequested()
                    && session.privacyScreen.failure.isEmpty()) {
                privacyRestoreTracker.setDesiredEnabled(true);
            }
            session.close();
            session = null;
        }
        ready = false;
        sessionAutoReconnectActive = true;
        sessionReconnectAttempt = 0;
        scheduleNextSessionReconnect(reason);
    }

    private void scheduleNextSessionReconnect(String lastReason) {
        mainHandler.removeCallbacks(sessionReconnectRunnable);
        if (!sessionAutoReconnectActive || !foreground || isFinishing() || controls == null) return;
        if (sessionReconnectAttempt >= MAX_SESSION_RECONNECT_ATTEMPTS) {
            controls.showReconnectOverlay(true, false, sessionReconnectAttempt, MAX_SESSION_RECONNECT_ATTEMPTS, lastReason);
            return;
        }
        int delayMs = SESSION_RECONNECT_BACKOFF_MS[Math.min(sessionReconnectAttempt, SESSION_RECONNECT_BACKOFF_MS.length - 1)];
        int nextDisplay = sessionReconnectAttempt + 1;
        controls.showReconnectOverlay(true, true, nextDisplay, MAX_SESSION_RECONNECT_ATTEMPTS, lastReason);
        mainHandler.postDelayed(sessionReconnectRunnable, delayMs);
    }

    private void performSessionReconnectAttempt() {
        if (!sessionAutoReconnectActive || session != null || !foreground || isFinishing()) return;
        if (activeSessionSecret == null || activeSessionSecret.length == 0 || reconnectTargetId.isEmpty()) {
            cancelSessionAutoReconnect();
            end(L10n.tr("连接已中断，请重新连接"));
            return;
        }
        sessionReconnectAttempt++;
        if (controls != null) {
            controls.showReconnectOverlay(true, true, sessionReconnectAttempt, MAX_SESSION_RECONNECT_ATTEMPTS,
                    L10n.tr("正在重新建立连接…"));
        }
        if (!reconnectTargetId.contains(":")) ensureSignaling();
        session = new NativeSession(this, host, port, reconnectTargetId, new String(activeSessionSecret), this);
        session.setViewOnly(reconnectViewOnly);
        session.windowsUnlockEnabled = reconnectRememberPassword;
        session.setUnlockForeground(foreground && resumed);
        session.expectedKey = reconnectExpectedKey;
        session.savedCredential = reconnectSavedCredential;
        session.setAudioVolume(preferences.getInt(NativeSession.AUDIO_VOLUME_PREFERENCE, 100) / 100.0f);
        session.start();
        if (signalState == 1) session.connectAs(localIdentity);
    }

    private void triggerManualSessionReconnect() {
        if (!sessionAutoReconnectActive) return;
        mainHandler.removeCallbacks(sessionReconnectRunnable);
        if (session != null) {
            if (session.privacyScreen.unlockNotice) {
                privacyRestoreTracker.onLocalUnlock();
            } else if (session.privacyScreen.enabled(android.os.SystemClock.elapsedRealtime())
                    && !session.privacyScreen.isDisableRequested()
                    && session.privacyScreen.failure.isEmpty()) {
                privacyRestoreTracker.setDesiredEnabled(true);
            }
            session.close();
            session = null;
        }
        ready = false;
        sessionReconnectAttempt = 0;
        performSessionReconnectAttempt();
    }

    @Override public void connected(){
        // Transport readiness can be reported again after ICE changes its selected path.
        // The first success consumes pendingPassword; a duplicate must not save it again.
        if(session==null||ready)return;ready=true;if(progressDialog!=null){progressDialog.dismiss();progressDialog=null;}
        NativeSession.logDiagnosticEvent("connected reconnect=" + sessionAutoReconnectActive
                + " no_screen=" + session.isNoScreenOnly() + " ext_display=" + session.isExtendedDisplayOnly()
                + " view_only=" + session.isViewOnly());
        session.setAudioVolume(preferences.getInt(NativeSession.AUDIO_VOLUME_PREFERENCE, 100) / 100.0f);
        if (sessionAutoReconnectActive) {
            sessionAutoReconnectActive = false;
            sessionReconnectAttempt = 0;
            mainHandler.removeCallbacks(sessionReconnectRunnable);
            if (muted) session.control(2, 0);
            if (selectedDisplay > 0) session.control(4, selectedDisplay);
            if (video != null) {
                video.attachSurfaceIfValid();
                cursorChanged(session.cursorShape, session.cursorBitmap, true);
                video.refreshCursorVisibility();
            }
            if (controls != null) {
                controls.attachGamePad(session, video, sessionDefaults);
                controls.showReconnectOverlay(false, false, 0, MAX_SESSION_RECONNECT_ATTEMPTS, "");
                controls.setMuted(muted);
                controls.setScreenLockState(session.screenLockState());
                controls.refreshSessionControls();
            }
            if (!session.isViewOnly() && preferences.getBoolean(CLIPBOARD_AUTO_SYNC, false)) {
                updateClipboardFocus();
                session.clipboardSync.setEnabled(true);
            }
            privacyRestoreTracker.onAutoReconnected(session.isViewOnly());
            session.queryPrivacyScreen(true);
            privacyChanged();
            session.consumePendingUnlockOffer();
            windowsUnlockChanged();
            restoreMicrophoneIfReady();
            prepareBackgroundSession(!canUsePictureInPicture());
            if (videoSettings.supported && videoSettings.requestId == 0) updateVideoSettings(videoSettings.selection, 0);
            toast(L10n.tr("已恢复远程连接"));
            return;
        }
        if (session.isRemoteUpdateOnly()) {
            // Avoid mutating recent connection order/thumbnails for headless update checks unless saving a newly typed password.
            if (!activeSessionSavedCredential && rememberPassword && !pendingPassword.isEmpty()) {
                try { history.save(serverKey(), connectedRemote, connectedRemote, hostPlatform, true, pendingPassword, session.verifiedKey); }
                catch (Exception error) { toast(L10n.tr("密码保存失败，本次连接仍可使用")); }
            }
            pendingPassword = "";
            if (homeRemoteUpdate != null) homeRemoteUpdate.onSessionConnected();
            if (foreground && preferences.getBoolean("networkConsent", false)) remoteVersionCheck.connected();
            return;
        }
        try{history.save(serverKey(),connectedRemote,connectedRemote,hostPlatform,rememberPassword,pendingPassword,session.verifiedKey);}catch(Exception error){toast(L10n.tr("密码保存失败，本次连接仍可使用"));}pendingPassword="";
        if (session.isTunnelOnly()) {
            portForwardPage();
            prepareBackgroundSession(true);
            return;
        }
        if (session.isFileTransferOnly()) {
            filesPage();
            prepareBackgroundSession(true);
            return;
        }
        if (session.isExtendedDisplayOnly()) {
            extendedDisplayScreen();
            prepareBackgroundSession(true);
            return;
        }
        sessionScreen();
        if (!session.isViewOnly() && preferences.getBoolean(CLIPBOARD_AUTO_SYNC, false)) {
            updateClipboardFocus();
            session.clipboardSync.setEnabled(true);
            if (controls != null) controls.refreshSessionControls();
        }
        session.consumePendingUnlockOffer();
        windowsUnlockChanged();
        if (session.isViewOnly() && controls != null) controls.showViewOnlyNotice();
        restoreMicrophoneIfReady();
        // Pre-warm the foreground service while still in the foreground so lock screen
        // or incoming calls cannot trigger ForegroundServiceStartNotAllowedException in onStop().
        prepareBackgroundSession(!canUsePictureInPicture());
        if(videoSettings.supported&&videoSettings.requestId==0)updateVideoSettings(videoSettings.selection, 0);
        if(displayDpi.needsQuery(selectedDisplay))queryDisplayDpi(selectedDisplay);
        if(!session.isViewOnly()&&autoMatchResolution.shouldSendInitial())sendAutoMatchResolution(true);
        if(foreground&&preferences.getBoolean("networkConsent",false))remoteVersionCheck.connected();
    }
    @Override public void ended(String reason){
        if (session == null) return;
        if (remoteUpdateReconnect.isActive() && remoteUpdateReconnect.matches(serverKey(), connectedRemote)) {
            long now = android.os.SystemClock.elapsedRealtime();
            if (remoteUpdateReconnect.isAttemptInFlight()) {
                remoteUpdateReconnect.onAttemptFailed(now);
            } else {
                remoteUpdateReconnect.onDisconnected(now);
            }
            endInternal("", true);
            scheduleRemoteUpdateReconnectTick();
            renderRemoteUpdateUi();
            if (homeRemoteUpdate != null) homeRemoteUpdate.onReconnectTick();
            return;
        }
        if (session.isRemoteUpdateOnly() && homeRemoteUpdate != null && homeRemoteUpdate.isActive()) {
            homeRemoteUpdate.onSessionEnded(reason);
            endInternal("", false);
            return;
        }
        if (sessionAutoReconnectActive) {
            session.close();
            session = null;
            ready = false;
            scheduleNextSessionReconnect(reason);
            return;
        }
        boolean canAutoReconnect = ready && !userInitiatedDisconnect
                && !session.isNoScreenOnly() && !session.isExtendedDisplayOnly()
                && foreground && !isInPictureInPictureMode()
                && controls != null && video != null && "session".equals(page)
                && activeSessionSecret != null && activeSessionSecret.length > 0
                && !isNonRetryableDisconnect(reason);
        if (canAutoReconnect) {
            enterSessionAutoReconnect(reason);
            return;
        }
        if (!reason.isEmpty() && !userInitiatedDisconnect && !connectedRemote.isEmpty()
                && !session.isRemoteUpdateOnly()) {
            lastFailedRemote = connectedRemote;
            lastFailedViewOnly = session.isViewOnly();
            lastFailedTunnelOnly = session.isTunnelOnly();
            lastFailedFileOnly = session.isFileTransferOnly();
            lastFailedExtDisplayOnly = session.isExtendedDisplayOnly();
        }
        end(reason);
    }
    void copyDiagnostics(boolean failure) {
        String directory = new java.io.File(getNoBackupFilesDir(), "diagnostics").getAbsolutePath();
        String report = NativeSession.diagnosticReport(directory, host, port, failure);
        if (report.isEmpty()) { toast(L10n.tr("复制失败，请重试")); return; }
        getSystemService(ClipboardManager.class).setPrimaryClip(ClipData.newPlainText("CrossDeck",
                "CrossDeck " + applicationVersion() + " (Android)\n" + report));
        toast(L10n.tr("已复制到剪贴板"));
    }

    @Override public void signalingEnded(String reason){
        stopSignaling();signalError=reason;renderSignaling();
        if (sessionAutoReconnectActive) {
            if (session != null) { session.close(); session = null; }
            ready = false;
            scheduleNextSessionReconnect(reason);
            return;
        }
        if(session!=null&&!ready&&!connectedRemote.contains(":"))end(reason);
    }
    @Override public void hostKeyChanged(String oldKey,String newKey){
        if(session==null)return;
        cancelSessionAutoReconnect();
        boolean viewOnly=session.isViewOnly();
        boolean tunnelOnly=session.isTunnelOnly();
        boolean fileTransferOnly=session.isFileTransferOnly();
        boolean remoteUpdateOnly=session.isRemoteUpdateOnly();
        boolean extendedDisplayOnly=session.isExtendedDisplayOnly();
        String id=connectedRemote;
        if (remoteUpdateOnly && homeRemoteUpdate != null) homeRemoteUpdate.onPasswordRejectedForRetry();
        end("");
        if(!foreground || !newKey.matches("[0-9a-f]{64}")){
            if (remoteUpdateOnly && homeRemoteUpdate != null) homeRemoteUpdate.dismissAndCleanup();
            return;
        }
        String keys=oldKey+"\n↓\n"+newKey;
        final boolean[] handedOffToPasswordSheet = {false};
        AlertDialog hostKeyDialog = new AlertDialog.Builder(this)
            .setMessage(L10n.tr("设备身份已变化。核对以下公钥指纹后，重新输入密码。")+"\n"+keys)
            .setNegativeButton(L10n.tr("取消"),null)
            .setNeutralButton(L10n.tr("复制指纹"),(d,w)->getSystemService(ClipboardManager.class).setPrimaryClip(ClipData.newPlainText("CrossDeck",keys)))
            .setPositiveButton(L10n.tr("连接新设备"),(d,w)->{
                handedOffToPasswordSheet[0] = true;
                expectedHostKey=newKey;
                passwordSheet(id,"",true,viewOnly,tunnelOnly,fileTransferOnly,remoteUpdateOnly,extendedDisplayOnly);
            }).create();
        hostKeyDialog.setOnDismissListener(d->{
            if (!handedOffToPasswordSheet[0] && remoteUpdateOnly && homeRemoteUpdate != null) {
                homeRemoteUpdate.dismissAndCleanup();
            }
        });
        hostKeyDialog.show();
    }
    @Override public void passwordRejected(){
        if(session==null)return;
        cancelSessionAutoReconnect();
        String id=connectedRemote;boolean remember=rememberPassword;
        boolean viewOnly=session.isViewOnly();
        boolean tunnelOnly=session.isTunnelOnly();
        boolean fileTransferOnly=session.isFileTransferOnly();
        boolean remoteUpdateOnly=session.isRemoteUpdateOnly();
        boolean extendedDisplayOnly=session.isExtendedDisplayOnly();
        if (remoteUpdateOnly && homeRemoteUpdate != null) homeRemoteUpdate.onPasswordRejectedForRetry();
        end("");
        // Let the user replace an expired credential; never retry it automatically.
        if(foreground){
            passwordSheet(id,L10n.tr("访问密码错误，请重新输入"),remember,viewOnly,tunnelOnly,fileTransferOnly,remoteUpdateOnly,extendedDisplayOnly);
        } else if (remoteUpdateOnly && homeRemoteUpdate != null) {
            homeRemoteUpdate.dismissAndCleanup();
        }
    }
    private void cancelVideoSettingsTimeout(){if(videoSettingsTimeout!=null)mainHandler.removeCallbacks(videoSettingsTimeout);videoSettingsTimeout=null;}
    private void showRemoteUpdate(){
        renderRemoteUpdateUi();
        if (homeRemoteUpdate != null && homeRemoteUpdate.isActive()) return;
        if(!ready||session==null||session.isRemoteUpdateOnly()||session.isExtendedDisplayOnly()||!foreground||pictureInPictureUi||isInPictureInPictureMode()||isFinishing()||!preferences.getBoolean("networkConsent",false))return;
        AlertDialog.Builder builder = new AlertDialog.Builder(this)
                .setTitle(L10n.tr("升级提示"))
                .setMessage(L10n.tr(RemoteVersionCheck.NOTICE));
        if (hostUpdater.isSupported() && !session.isViewOnly()) {
            builder.setNegativeButton(L10n.tr("知道了"), null)
                    .setPositiveButton(L10n.tr("立即远程升级"), (d, w) -> confirmStartRemoteUpdate());
        } else {
            builder.setPositiveButton(L10n.tr("知道了"), null);
        }
        remoteUpdateDialog = builder.create();
        remoteUpdateDialog.setOnDismissListener(dialog->remoteUpdateDialog=null);
        remoteUpdateDialog.setCanceledOnTouchOutside(false);
        remoteUpdateDialog.show();
    }
    private void triggerRemoteUpdate() {
        if (!ready || session == null || session.isViewOnly() || !hostUpdater.isSupported() || hostUpdater.isBusy()) return;
        if (hostUpdater.isKnownOutdated(remoteVersionCheck.latestVersion(), remoteVersionCheck.isUpdateAvailable())) {
            confirmStartRemoteUpdate();
            return;
        }
        sendRemoteUpdateCommand(RemoteHostUpdater.ACTION_CHECK_ONLY);
    }
    private void confirmStartRemoteUpdate() {
        if (!ready || session == null || session.isViewOnly() || !hostUpdater.isSupported() || hostUpdater.isBusy()) return;
        if (remoteUpdateConfirmDialog != null) remoteUpdateConfirmDialog.dismiss();
        remoteUpdateConfirmDialog = new AlertDialog.Builder(this)
                .setTitle(L10n.tr("确认远程升级被控端"))
                .setMessage(hostUpdater.confirmMessage(remoteVersionCheck.latestVersion()))
                .setNegativeButton(L10n.tr("取消"), null)
                .setPositiveButton(L10n.tr("开始升级"), (d, w) -> sendRemoteUpdateCommand(RemoteHostUpdater.ACTION_START_UPGRADE))
                .create();
        remoteUpdateConfirmDialog.setOnDismissListener(d -> remoteUpdateConfirmDialog = null);
        remoteUpdateConfirmDialog.show();
    }
    private void sendRemoteUpdateCommand(int action) {
        if (!ready || session == null || session.isViewOnly() || !hostUpdater.isSupported()) return;
        long reqId = hostUpdater.nextRequestId();
        hostUpdater.markRequestStarted(action);
        session.remoteUpdate(action, reqId);
        renderRemoteUpdateUi();
    }
    @Override public void remoteUpdateFailed() {
        hostUpdater.markRequestFailed();
        if (homeRemoteUpdate != null && homeRemoteUpdate.isActive()) {
            homeRemoteUpdate.onRemoteUpdateSendFailed();
        }
        renderRemoteUpdateUi();
    }
    private void cancelRemoteUpdateReconnect() {
        mainHandler.removeCallbacks(remoteUpdateReconnectTick);
        remoteUpdateReconnect.cancel();
        renderRemoteUpdateUi();
    }
    private void dismissRemoteUpdateBanner() {
        hostUpdater.dismissBanner();
        if (connectedRemote.equals(remoteUpdateCompletedRemoteId)) {
            remoteUpdateCompletedRemoteId = "";
            remoteUpdateCompletedMessage = "";
            remoteUpdateCompletedUntilMs = 0;
        }
        renderRemoteUpdateUi();
    }
    private void scheduleRemoteUpdateReconnectTick() {
        mainHandler.removeCallbacks(remoteUpdateReconnectTick);
        if (remoteUpdateReconnect.isActive()) {
            mainHandler.postDelayed(remoteUpdateReconnectTick, 1000);
        }
    }
    private void tickRemoteUpdateReconnect() {
        if (!remoteUpdateReconnect.isActive()) return;
        long now = android.os.SystemClock.elapsedRealtime();
        if (session == null && foreground && hasNetworkConsent()) {
            if (remoteUpdateReconnect.pollShouldAttempt(now)) {
                String targetId = remoteUpdateReconnect.remoteId();
                String pwd = remoteUpdateReconnect.copyPasswordForAttempt();
                if (pwd.isEmpty()) {
                    try { pwd = history.password(serverKey(), targetId); }
                    catch (Exception ignored) { pwd = ""; }
                }
                if (!pwd.isEmpty() && (targetId.contains(":") || signalState == 1)) {
                    expectedHostKey = remoteUpdateReconnect.expectedHostKey();
                    rememberPassword = remoteUpdateReconnect.rememberPassword();
                    begin(targetId, pwd, remoteUpdateReconnect.savedCredential(), false, false, false,
                            remoteUpdateReconnect.isRemoteUpdateOnly(), false);
                } else {
                    remoteUpdateReconnect.onAttemptFailed(now);
                }
            }
        }
        if (remoteUpdateReconnect.phase() == RemoteHostUpdater.ReconnectTracker.Phase.TIMED_OUT) {
            String msg = remoteUpdateReconnect.bannerMessage(now);
            String timedOutTarget = remoteUpdateReconnect.remoteId();
            remoteUpdateReconnect.cancel();
            renderRemoteUpdateUi();
            if (homeRemoteUpdate != null && homeRemoteUpdate.isActive()
                    && timedOutTarget.equals(homeRemoteUpdate.targetId())) {
                homeRemoteUpdate.onReconnectTimedOut(msg);
            } else if (!msg.isEmpty()) {
                toast(msg);
            }
            return;
        }
        renderRemoteUpdateUi();
        if (homeRemoteUpdate != null) homeRemoteUpdate.onReconnectTick();
        scheduleRemoteUpdateReconnectTick();
    }
    private void renderRemoteUpdateUi() {
        long now = android.os.SystemClock.elapsedRealtime();
        if (!remoteUpdateCompletedMessage.isEmpty() && remoteUpdateCompletedUntilMs > 0 && now >= remoteUpdateCompletedUntilMs) {
            remoteUpdateCompletedRemoteId = "";
            remoteUpdateCompletedMessage = "";
            remoteUpdateCompletedUntilMs = 0;
        }
        if (homeReconnectBanner != null && homeReconnectText != null) {
            boolean showHome = remoteUpdateReconnect.isActive();
            homeReconnectBanner.setVisibility(showHome ? View.VISIBLE : View.GONE);
            if (showHome) homeReconnectText.setText(remoteUpdateReconnect.bannerMessage(now));
        }
        if (controls == null) return;
        controls.remoteHostUpdater(hostUpdater, remoteVersionCheck.latestVersion(), remoteVersionCheck.isUpdateAvailable());
        boolean reconnectingHere = remoteUpdateReconnect.isActive()
                && remoteUpdateReconnect.matches(serverKey(), connectedRemote);
        if (reconnectingHere) {
            controls.updateRemoteUpdateBanner(remoteUpdateReconnect.bannerMessage(now), -1, true, false);
        } else if (connectedRemote.equals(remoteUpdateCompletedRemoteId) && !remoteUpdateCompletedMessage.isEmpty()) {
            controls.updateRemoteUpdateBanner(remoteUpdateCompletedMessage, -1, false, true);
        } else if (hostUpdater.isSupported() && hostUpdater.shouldShowStageBanner()) {
            controls.updateRemoteUpdateBanner(
                    hostUpdater.statusText(remoteVersionCheck.latestVersion()),
                    hostUpdater.progressBarPercent(),
                    false,
                    hostUpdater.stage() != RemoteHostUpdater.Stage.RESTARTING);
        } else {
            controls.updateRemoteUpdateBanner("", -1, false, true);
        }
    }
    private void resetRemoteVersionCheck(){
        remoteVersionCheck.reset();
        if(remoteUpdateDialog!=null){remoteUpdateDialog.dismiss();remoteUpdateDialog=null;}
        if(remoteUpdateConfirmDialog!=null){remoteUpdateConfirmDialog.dismiss();remoteUpdateConfirmDialog=null;}
    }
    private void cancelDisplayDpiTimeout() {
        if (displayDpiTimeout != null) mainHandler.removeCallbacks(displayDpiTimeout);
        displayDpiTimeout = null;
    }
    private void queryDisplayDpi(int displayId) {
        if (!ready || session == null || !hasNetworkConsent() || session.isNoScreenOnly()) return;
        RemoteDisplayResolutions.Display resDisplay = displayResolutions.display(displayId);
        String displayKey = resDisplay != null ? resDisplay.key : "";
        RemoteDisplayDpi.Request request = displayDpi.beginQuery(displayId, displayKey, android.os.SystemClock.elapsedRealtime());
        if (request == null) return;
        session.displayDpi(request);
        if (controls != null) controls.displayDpi(displayDpi, selectedDisplay);
    }
    private void updateDisplayDpi(int dpiPercent) {
        if (!ready || session == null || session.isViewOnly() || !hasNetworkConsent()) return;
        RemoteDisplayDpi.Request request = displayDpi.beginSet(selectedDisplay, dpiPercent, android.os.SystemClock.elapsedRealtime());
        if (request == null) return;
        cancelDisplayDpiTimeout();
        session.displayDpi(request);
        if (controls != null) controls.displayDpi(displayDpi, selectedDisplay);
        displayDpiTimeout = () -> {
            if (displayDpi.expire(request.id) && controls != null) {
                controls.displayDpi(displayDpi, selectedDisplay);
            }
        };
        mainHandler.postDelayed(displayDpiTimeout, RemoteDisplayDpi.REQUEST_TIMEOUT_MS);
    }
    @Override public void displayDpiFailed(long requestId) {
        if (displayDpi.expire(requestId)) {
            cancelDisplayDpiTimeout();
            if (controls != null) controls.displayDpi(displayDpi, selectedDisplay);
        }
    }
    private void cancelAutoMatchResolutionTimeout() {
        if (autoMatchResolutionTimeout != null) mainHandler.removeCallbacks(autoMatchResolutionTimeout);
        autoMatchResolutionTimeout = null;
    }
    private void toggleAutoMatchResolution(boolean enabled) {
        if (!ready || session == null || session.isViewOnly() || !hasNetworkConsent()) return;
        sessionDefaults.edit().putBoolean(RemoteAutoMatchResolution.PREF_ENABLED, enabled).apply();
        sendAutoMatchResolution(enabled);
    }
    private void sendAutoMatchResolution(boolean enabled) {
        if (!ready || session == null || session.isViewOnly() || session.isNoScreenOnly()) return;
        int w = 0, h = 0;
        if (enabled) {
            int rawW = video != null && video.getWidth() > 0 ? video.getWidth() : getResources().getDisplayMetrics().widthPixels;
            int rawH = video != null && video.getHeight() > 0 ? video.getHeight() : getResources().getDisplayMetrics().heightPixels;
            int[] size = RemoteAutoMatchResolution.sanitizeViewport(rawW, rawH);
            if (size == null) {
                autoMatchResolution.failed = true;
                if (controls != null) controls.autoMatchResolution(autoMatchResolution);
                return;
            }
            w = size[0];
            h = size[1];
        }
        long reqId = autoMatchResolution.begin(enabled, android.os.SystemClock.elapsedRealtime());
        if (reqId < 0) {
            if (controls != null) controls.autoMatchResolution(autoMatchResolution);
            return;
        }
        cancelAutoMatchResolutionTimeout();
        session.autoMatchResolution(enabled, w, h, true, reqId);
        if (controls != null) controls.autoMatchResolution(autoMatchResolution);
        autoMatchResolutionTimeout = () -> {
            if (autoMatchResolution.expire(reqId) && controls != null) {
                controls.autoMatchResolution(autoMatchResolution);
            }
        };
        mainHandler.postDelayed(autoMatchResolutionTimeout, RemoteAutoMatchResolution.REQUEST_TIMEOUT_MS);
    }
    @Override public void autoMatchResolutionFailed(long requestId) {
        if (autoMatchResolution.expire(requestId)) {
            cancelAutoMatchResolutionTimeout();
            if (controls != null) controls.autoMatchResolution(autoMatchResolution);
        }
    }
    private void cancelDisplayResolutionTimeout(){if(displayResolutionTimeout!=null)mainHandler.removeCallbacks(displayResolutionTimeout);displayResolutionTimeout=null;}
    private void updateDisplayResolution(RemoteDisplayResolutions.Mode mode){
        if(!ready||session==null||!hasNetworkConsent())return;
        RemoteDisplayResolutions.Display display=displayResolutions.display(selectedDisplay);
        if(!displayResolutions.pending&&display!=null&&display.supports(mode)&&display.current.same(mode)){
            session.rememberDisplayResolution(display);return;
        }
        RemoteDisplayResolutions.Request request=displayResolutions.begin(selectedDisplay,mode);if(request==null)return;
        cancelDisplayResolutionTimeout();session.displayResolution(request);
        if(controls!=null)controls.displayResolutions(displayResolutions,selectedDisplay);
        displayResolutionTimeout=()->{displayResolutions.expire(request.id);if(controls!=null)controls.displayResolutions(displayResolutions,selectedDisplay);};
        mainHandler.postDelayed(displayResolutionTimeout,10000);
    }
    @Override public void displayResolutionFailed(long requestId){
        displayResolutions.expire(requestId);
        if(!displayResolutions.pending)cancelDisplayResolutionTimeout();
        if(controls!=null)controls.displayResolutions(displayResolutions,selectedDisplay);
    }
    private RemoteVideoSettings loadVideoDefaults(SharedPreferences defaults) {
        android.util.DisplayMetrics metrics = getResources().getDisplayMetrics();
        return new RemoteVideoSettings(defaults, Math.max(metrics.widthPixels, metrics.heightPixels));
    }
    private void resetVideoSettings(){
        cancelDisplayResolutionTimeout();displayResolutions=new RemoteDisplayResolutions();
        cancelDisplayDpiTimeout();displayDpi.reset();
        cancelAutoMatchResolutionTimeout();autoMatchResolution.reset(sessionDefaults.getBoolean(RemoteAutoMatchResolution.PREF_ENABLED, false));
        hostUpdater.reset();
        cancelVideoSettingsTimeout();
        videoSettings = loadVideoDefaults(sessionDefaults);
    }
    private void updateVideoSettings(RemoteVideoSettings.Values value, int saveFields){
        if(!ready||session==null||!hasNetworkConsent())return;
        boolean legacyNegotiated = videoSettings.isLegacyQualityHost()
                && value.quality > RemoteVideoSettings.LEGACY_MAX_QUALITY;
        long request=videoSettings.begin(value, saveFields);if(request<0)return;
        if (legacyNegotiated) toast(RemoteVideoSettings.legacyQualityNegotiatedToast());
        cancelVideoSettingsTimeout();if(controls!=null)controls.videoSettings(videoSettings);
        session.videoSettings(videoSettings.lastRequested,request);
        videoSettingsTimeout=()->{videoSettings.expire(request);if(controls!=null)controls.videoSettings(videoSettings);};mainHandler.postDelayed(videoSettingsTimeout,5000);
    }
    @Override public void cursorChanged(int shape, RemoteCursorBitmap bitmap, boolean positionUpdate) {
        if (video == null || session == null) return;
        video.setCursor(shape, bitmap);
        if (positionUpdate) video.setHostCursor(session.cursorDisplay, session.cursorX, session.cursorY);
    }
    @Override public void data(JSONObject message){
        if(session==null)return;
        if(message.optInt("type",-1)==3||message.optInt("type",-1)==16){
            RemoteDisplayResolutions.Display confirmed=displayResolutions.receive(message);
            if(confirmed!=null&&session!=null)session.rememberDisplayResolution(confirmed);
            if(!displayResolutions.pending)cancelDisplayResolutionTimeout();
            if(controls!=null)controls.displayResolutions(displayResolutions,selectedDisplay);
            if(message.optInt("type",-1)==16)return;
        }
        if (message.optInt("type", -1) == 29 || message.optInt("type", -1) == 3) {
            if (displayDpi.receive(message)) {
                RemoteDisplayDpi.Entry dpiEntry = displayDpi.entry(selectedDisplay);
                if (dpiEntry == null || !dpiEntry.isPending()) cancelDisplayDpiTimeout();
                if (controls != null) controls.displayDpi(displayDpi, selectedDisplay);
            }
            if (message.optInt("type", -1) == 29) return;
        }
        if (message.optInt("type", -1) == 27 || message.optInt("type", -1) == 3) {
            if (autoMatchResolution.receive(message)) {
                if (!autoMatchResolution.pending) cancelAutoMatchResolutionTimeout();
                if (controls != null) controls.autoMatchResolution(autoMatchResolution);
            }
            if (message.optInt("type", -1) == 27) return;
        }
        if (message.optInt("type", -1) == 31 || message.optInt("type", -1) == 3) {
            if (hostUpdater.receive(message)) {
                if (message.optInt("type", -1) == 31 && homeRemoteUpdate != null && homeRemoteUpdate.isActive()) {
                    if (homeRemoteUpdate.onRemoteUpdateStatus()) return;
                }
                if (hostUpdater.consumeRestartingTrigger() && !session.isViewOnly()) {
                    long now = android.os.SystemClock.elapsedRealtime();
                    String prevVer = !hostUpdater.currentVersion().isEmpty()
                            ? hostUpdater.currentVersion() : remoteVersionCheck.hostVersion();
                    String secret = activeSessionSecret == null ? "" : new String(activeSessionSecret);
                    boolean headlessUpdate = session.isRemoteUpdateOnly();
                    remoteUpdateReconnect.begin(serverKey(), connectedRemote, secret, rememberPassword,
                            activeSessionSavedCredential, session.verifiedKey.isEmpty() ? expectedHostKey : session.verifiedKey,
                            prevVer, hostUpdater.latestVersion(), hostUpdater.estimatedRestartSeconds(), now,
                            headlessUpdate);
                    scheduleRemoteUpdateReconnectTick();
                    if (homeRemoteUpdate != null && homeRemoteUpdate.isActive()
                            && connectedRemote.equals(homeRemoteUpdate.targetId())) {
                        homeRemoteUpdate.onEnteringRestartingReconnect();
                    }
                    if (headlessUpdate) {
                        remoteUpdateReconnect.onDisconnected(now);
                        endInternal("", true);
                        scheduleRemoteUpdateReconnectTick();
                        renderRemoteUpdateUi();
                        return;
                    }
                }
                renderRemoteUpdateUi();
            }
            if (message.optInt("type", -1) == 31) return;
        }
        if(message.optInt("type",-1)==5){JSONObject service=message.optJSONObject("service_status");remoteServiceAvailable=service!=null&&service.optBoolean("available",false);return;}
        if(message.optInt("type",-1)==12){if(!ready)return;videoSettings.receive(message);if(!videoSettings.pending)cancelVideoSettingsTimeout();if(controls!=null)controls.videoSettings(videoSettings);return;}
        JSONObject info=message.optJSONObject("host_info");
        if(info!=null){
            hostPlatform=info.optString("platform","");loadKeyboardMapping();JSONArray list=info.optJSONArray("displays");if(list!=null)displays=list;history.metadata(serverKey(),connectedRemote,info.optString("host_name"),hostPlatform);
            if(controls!=null){controls.setHostPlatform(hostPlatform);controls.setDisplayList(buildDisplayLabels(),selectedDisplay);controls.onHostInfo();}
            if(standaloneFilesView!=null){standaloneFilesView.updateDeviceTitle(currentDeviceTitle());standaloneFilesView.onHostInfo();}
            syncKeyboardCapture();
            if(video!=null)video.refreshCursorVisibility();
            if(controls!=null)controls.refreshTouchCapability();
            boolean wasSupported=videoSettings.supported;
            videoSettings.setSupported(
                    info.optBoolean("supports_video_settings", false),
                    info.optBoolean("supports_high_frame_rate", false),
                    info.optBoolean("supports_extended_video_quality", false));
            if(!videoSettings.supported)cancelVideoSettingsTimeout();
            if(controls!=null)controls.videoSettings(videoSettings);
            if (session.isRemoteUpdateOnly()) {
                if (foreground && preferences.getBoolean("networkConsent", false)) {
                    remoteVersionCheck.hostInfo(info);
                }
            } else if (session.isExtendedDisplayOnly()) {
                if (!extendedDisplayStartSent) {
                    extendedDisplayStartSent = true;
                    if (!session.supportsExtendedDisplay()) {
                        showExtendedDisplayUnsupportedDialog();
                    } else {
                        sendExtendedDisplayStart();
                    }
                }
            } else if(!session.isNoScreenOnly()){
                if(videoSettings.supported&&!wasSupported)updateVideoSettings(videoSettings.selection, 0);
                if(foreground&&preferences.getBoolean("networkConsent",false))remoteVersionCheck.hostInfo(info);
                restoreMicrophoneIfReady();
                if (ready && displayDpi.needsQuery(selectedDisplay)) queryDisplayDpi(selectedDisplay);
                if (ready && !session.isViewOnly() && autoMatchResolution.shouldSendInitial()) {
                    sendAutoMatchResolution(true);
                }
            }
            boolean homeMatches = homeRemoteUpdate != null && homeRemoteUpdate.isActive()
                    && connectedRemote.equals(homeRemoteUpdate.targetId());
            if (remoteUpdateReconnect.isActive() && remoteUpdateReconnect.matches(serverKey(), connectedRemote)
                    && remoteUpdateReconnect.attempts() > 0) {
                String currentVer = !hostUpdater.currentVersion().isEmpty()
                        ? hostUpdater.currentVersion() : info.optString("app_version", "");
                boolean wasHeadlessReconnect = remoteUpdateReconnect.isRemoteUpdateOnly()
                        || session.isRemoteUpdateOnly();
                RemoteHostUpdater.ReconnectTracker.Phase verifiedPhase =
                        remoteUpdateReconnect.onReconnectedWithVersion(currentVer);
                long now = android.os.SystemClock.elapsedRealtime();
                String msg = remoteUpdateReconnect.bannerMessage(now);
                remoteUpdateCompletedRemoteId = connectedRemote;
                remoteUpdateCompletedMessage = msg;
                remoteUpdateCompletedUntilMs = now + 12_000L;
                mainHandler.removeCallbacks(remoteUpdateReconnectTick);
                remoteUpdateReconnect.cancel();
                renderRemoteUpdateUi();
                if (homeMatches) {
                    homeRemoteUpdate.onReconnectVerified(verifiedPhase, currentVer, msg);
                } else if (wasHeadlessReconnect && !msg.isEmpty()) {
                    toast(msg);
                }
                if (wasHeadlessReconnect) {
                    NativeSession verifiedSession = session;
                    mainHandler.post(() -> {
                        if (session == verifiedSession && session != null && session.isRemoteUpdateOnly()) {
                            endInternal("", false);
                        }
                    });
                }
            } else if (homeMatches) {
                homeRemoteUpdate.onHostInfo(info);
            }
        }
    }
    private void dismissWindowsUnlock() {
        if (windowsUnlockDialog != null) windowsUnlockDialog.dismiss();
        windowsUnlockDialog = null;
        if (controls != null) controls.setUnlockDialogShowing(false);
    }
    @Override public void screenLockChanged() {
        if (controls != null && session != null) {
            controls.setScreenLockState(session.screenLockState());
        }
    }
    @Override public void interactiveStageChanged() {
        if (controls != null && session != null) {
            controls.setScreenLockState(session.screenLockState());
        }
    }
    @Override public void windowsUnlockChanged() {
        NativeSession current = session;
        if (current == null || !current.hasWindowsUnlockOffer()) { dismissWindowsUnlock(); return; }
        if (windowsUnlockDialog != null || !ready || !foreground || !resumed || pictureInPictureUi ||
                isInPictureInPictureMode() || current.isViewOnly() || !hasNetworkConsent() || isFinishing()) return;
        if (!current.screenLockState().wasLastCredentialRejected() && current.trySavedWindowsUnlock()) return;
        releaseKeys();
        if (controls != null) { controls.closeKeyboard(); controls.cancelMouseInput(); controls.setUnlockDialogShowing(true); }
        if (video != null) video.releaseMouse();
        String unlockPlatform = current.unlockPlatform();
        boolean isMac = "macos".equals(unlockPlatform);
        boolean isLinux = "linux".equals(unlockPlatform);
        boolean isWindows = !isMac && !isLinux;
        boolean pinSupported = isWindows && current.unlockPinSupported();
        boolean passwordSupported = !isWindows || current.unlockPasswordSupported();
        String initialMode;
        if (isWindows && current.hasPinUnlockDraft() && pinSupported) {
            initialMode = RecentConnections.UNLOCK_MODE_PIN;
        } else if (current.hasUnlockDraft()) {
            initialMode = RecentConnections.UNLOCK_MODE_PASSWORD;
        } else if (isWindows && RecentConnections.UNLOCK_MODE_PIN.equals(current.unlockDefaultMode()) && pinSupported) {
            initialMode = RecentConnections.UNLOCK_MODE_PIN;
        } else {
            initialMode = RecentConnections.UNLOCK_MODE_PASSWORD;
        }
        final String[] selectedMode = {initialMode};
        final SegmentedControl[] modePickerRef = {null};
        String passwordHint = isMac ? L10n.tr("macOS 账号密码")
                : isLinux ? L10n.tr("Linux 账号密码")
                : (RecentConnections.UNLOCK_MODE_PIN.equals(initialMode)
                        ? "Windows Hello PIN"
                        : L10n.tr("Windows 账号密码"));
        String dialogTitle = isMac ? L10n.tr("远端 macOS 已锁屏")
                : isLinux ? L10n.tr("远端 Linux 已锁屏")
                : L10n.tr("远端 Windows 已锁屏");
        String draftPrompt = isMac ? L10n.tr("确认使用已填写的密码解锁此 macOS 账号")
                : isLinux ? L10n.tr("确认使用已填写的密码解锁此 Linux 账号")
                : (current.hasPinUnlockDraft()
                        ? RemoteExtendedDisplay.bi("确认使用已填写的 Windows Hello PIN 解锁此账号",
                                "Confirm unlocking this Windows account with the saved PIN")
                        : L10n.tr("确认使用已填写的密码解锁此 Windows 账号"));
        LinearLayout content = column();
        content.setPadding(dp(24), dp(12), dp(24), dp(4));
        EditText password = field(passwordHint,
                InputType.TYPE_CLASS_TEXT | InputType.TYPE_TEXT_VARIATION_PASSWORD);
        password.setSaveEnabled(false);
        password.setImportantForAutofill(View.IMPORTANT_FOR_AUTOFILL_NO);
        CheckBox blank = blankAccountOption(password);
        TextView modeNotice = text("", 12, false);
        modeNotice.setPadding(0, dp(6), 0, dp(4));
        modeNotice.setVisibility(View.GONE);
        CheckBox useDraft = new CheckBox(this);
        boolean hasTextDraft = current.hasUnlockDraft() && !current.hasBlankUnlockDraft();
        Runnable updateUnlockModeUi = () -> {
            boolean pinMode = isWindows && RecentConnections.UNLOCK_MODE_PIN.equals(selectedMode[0]);
            boolean draftActive = hasTextDraft && useDraft.isChecked();
            long remainingCooldownMs = isWindows ? current.unlockCooldownRemainingMs() : 0L;
            password.setHint(isMac ? L10n.tr("macOS 账号密码")
                    : isLinux ? L10n.tr("Linux 账号密码")
                    : (pinMode ? "Windows Hello PIN" : L10n.tr("Windows 账号密码")));
            password.setVisibility(draftActive ? View.GONE : View.VISIBLE);
            if (isWindows && current.unlockAllowsBlank && !pinMode && !draftActive) {
                blank.setVisibility(View.VISIBLE);
            } else {
                if (pinMode || draftActive) blank.setChecked(false);
                blank.setVisibility(View.GONE);
            }
            if (!isWindows) {
                modeNotice.setVisibility(View.GONE);
                return;
            }
            String notice = "";
            int color = ui.secondary;
            if (pinMode && !pinSupported) {
                notice = RemoteExtendedDisplay.bi(
                        "当前宿主机版本或服务不支持远程输入 Windows Hello PIN，请改用账号密码或在远端界面手动解锁。",
                        "This host does not support remote Windows Hello PIN unlock. Use account password or unlock directly on the remote screen.");
                color = ui.warning;
            } else if (pinMode && remainingCooldownMs > 0L) {
                int seconds = NativeSession.cooldownSeconds(remainingCooldownMs);
                notice = RemoteExtendedDisplay.biFormat(
                        "PIN 验证冷却中，请 {0} 秒后重试，或切换为 Windows 账号密码解锁。",
                        "PIN verification is in cooldown. Retry in {0}s, or switch to Windows account password.",
                        seconds);
                color = ui.warning;
            } else if (!pinMode && !passwordSupported && pinSupported) {
                notice = RemoteExtendedDisplay.bi(
                        "检测到远端默认使用 Windows Hello PIN（账号密码可能不可用），建议切换为 PIN 模式。",
                        "Remote host defaults to Windows Hello PIN (password unlock may be unavailable). Switching to PIN mode is recommended.");
            } else if (!pinMode && !pinSupported) {
                notice = RemoteExtendedDisplay.bi(
                        "当前宿主机仅支持账号密码自动解锁；如需使用 PIN，请升级宿主机或在远端界面手动输入。",
                        "This host supports password auto-unlock only. Upgrade the host for PIN unlock or enter PIN on the remote screen.");
            } else if (pinMode) {
                notice = RemoteExtendedDisplay.bi(
                        "通过加密通道输入 Windows Hello PIN，失败时自动触发冷却保护防止锁号。",
                        "Submits Windows Hello PIN over an encrypted channel with cooldown protection against lockout.");
            }
            modeNotice.setText(notice);
            modeNotice.setTextColor(color);
            modeNotice.setVisibility(notice.isEmpty() ? View.GONE : View.VISIBLE);
        };
        if (isWindows) {
            String[] modeLabels = {
                    "Windows Hello PIN",
                    L10n.tr("Windows 账号密码")
            };
            SegmentedControl modePicker = segments(modeLabels,
                    RecentConnections.UNLOCK_MODE_PIN.equals(initialMode) ? 0 : 1,
                    true, index -> {
                        selectedMode[0] = index == 0
                                ? RecentConnections.UNLOCK_MODE_PIN
                                : RecentConnections.UNLOCK_MODE_PASSWORD;
                        if (hasTextDraft && useDraft.isChecked()
                                && !selectedMode[0].equals(current.unlockDraftMode())) {
                            useDraft.setChecked(false);
                        }
                        updateUnlockModeUi.run();
                    });
            modePickerRef[0] = modePicker;
            content.addView(modePicker);
            ui.gap(content, 10);
        }
        if (hasTextDraft) {
            useDraft.setText(draftPrompt);
            useDraft.setOnCheckedChangeListener((button, checked) -> {
                if (checked) {
                    blank.setChecked(false);
                    password.setText("");
                    if (isWindows) {
                        selectedMode[0] = current.unlockDraftMode();
                        if (modePickerRef[0] != null) {
                            modePickerRef[0].setSelection(
                                    RecentConnections.UNLOCK_MODE_PIN.equals(selectedMode[0]) ? 0 : 1);
                        }
                    }
                }
                updateUnlockModeUi.run();
            });
            useDraft.setChecked(true);
            content.addView(useDraft);
            ui.gap(content, 4);
        }
        content.addView(password, ui.size(-1, 48));
        if (isWindows && current.unlockAllowsBlank) content.addView(blank);
        blank.setChecked(isWindows && current.hasBlankUnlockDraft());
        content.addView(modeNotice);
        CheckBox remember = new CheckBox(this);
        remember.setText(L10n.tr("下次直接登录"));
        remember.setChecked(current.hasUnlockDraft());
        content.addView(remember);
        content.addView(text(L10n.tr("保存在本机，供解锁此设备上的账号时使用。"), 12, false));
        if (isWindows) {
            String manualAction = pinSupported
                    ? RemoteExtendedDisplay.bi("关闭并在远端登录界面手动解锁", "Dismiss and unlock on remote screen")
                    : L10n.tr("在 Windows 登录界面使用 PIN");
            content.addView(ui.action(manualAction, ui.blue, this::dismissWindowsUnlock));
        }
        updateUnlockModeUi.run();
        ScrollView scroll = new ScrollView(this);
        scroll.addView(content);
        AlertDialog dialog = new AlertDialog.Builder(this).setTitle(dialogTitle)
                .setView(scroll).setNegativeButton(L10n.tr("取消"), null)
                .setPositiveButton(L10n.tr("解锁"), null).create();
        windowsUnlockDialog = dialog;
        dialog.setOnDismissListener(d -> {
            password.setText("");
            if (current.hasWindowsUnlockOffer()) current.cancelWindowsUnlock();
            if (windowsUnlockDialog == dialog) windowsUnlockDialog = null;
            if (controls != null) {
                controls.setScreenLockState(current.screenLockState());
                controls.setUnlockDialogShowing(false);
            }
            syncKeyboardCapture();
        });
        if (dialog.getWindow() != null) dialog.getWindow().addFlags(WindowManager.LayoutParams.FLAG_SECURE);
        dialog.show();
        dialog.getButton(AlertDialog.BUTTON_POSITIVE).setOnClickListener(button -> {
            boolean pinMode = isWindows && RecentConnections.UNLOCK_MODE_PIN.equals(selectedMode[0]);
            if (pinMode && !pinSupported) {
                toast(RemoteExtendedDisplay.bi(
                        "当前宿主机不支持远程输入 Windows Hello PIN，请改用账号密码。",
                        "This host does not support remote Windows Hello PIN unlock. Please use account password."));
                return;
            }
            long remainingCooldownMs = isWindows ? current.unlockCooldownRemainingMs() : 0L;
            if (pinMode && remainingCooldownMs > 0L) {
                int seconds = NativeSession.cooldownSeconds(remainingCooldownMs);
                toast(RemoteExtendedDisplay.biFormat(
                        "PIN 验证冷却中，请 {0} 秒后重试。",
                        "PIN verification is in cooldown. Retry in {0}s.",
                        seconds));
                updateUnlockModeUi.run();
                return;
            }
            if (current == session && current.confirmWindowsUnlock(password.getText().toString(),
                    isWindows && !pinMode && blank.isChecked(), remember.isChecked(),
                    useDraft.isChecked(), selectedMode[0])) dialog.dismiss();
            else toast(RecentConnections.unlockSubmitError(unlockPlatform, selectedMode[0]));
        });
    }

    private void dismissPrivacyUnlockDialog() {
        if (privacyUnlockDialog != null) { privacyUnlockDialog.dismiss(); privacyUnlockDialog = null; }
    }
    private static final int MICROPHONE_PERMISSION = 44;
    private NativeSession microphonePermissionSession;
    private long microphonePermissionRequest;
    private void restoreMicrophoneIfReady() {
        if (session != null && ready && foreground && !pictureInPictureUi && !isInPictureInPictureMode() &&
                !isFinishing() && hasNetworkConsent()) session.restoreMicrophoneIfReady();
    }
    private void toggleMicrophone() {
        if (session == null || !ready || !foreground || pictureInPictureUi) return;
        if (session.microphonePending()) { session.disableMicrophone(); return; }
        long request = session.beginMicrophone();
        if (request == 0) return;
        if (checkSelfPermission(android.Manifest.permission.RECORD_AUDIO) == android.content.pm.PackageManager.PERMISSION_GRANTED) {
            session.microphonePermission(request, true);
        } else {
            microphonePermissionSession = session;
            microphonePermissionRequest = request;
            requestPermissions(new String[]{android.Manifest.permission.RECORD_AUDIO}, MICROPHONE_PERMISSION);
        }
    }
    @Override public void onRequestPermissionsResult(int code, String[] permissions, int[] results) {
        super.onRequestPermissionsResult(code, permissions, results);
        if (code != MICROPHONE_PERMISSION) return;
        if (session != null && session == microphonePermissionSession && foreground && !pictureInPictureUi)
            session.microphonePermission(microphonePermissionRequest,
                    results.length > 0 && results[0] == android.content.pm.PackageManager.PERMISSION_GRANTED);
        microphonePermissionSession = null;
    }
    @Override public void microphoneChanged() {
        if (controls != null) controls.refreshSessionControls();
    }
    @Override public void hostAudioChanged() {
        if (controls != null) controls.refreshSessionControls();
    }
    @Override public void audioPausedByNoisy() {
        if (session == null || muted) return;
        muted = true;
        session.control(2, 0);
        if (controls != null) controls.setMuted(true);
    }
    @Override public void privacyChanged() {
        if (controls != null && session != null) controls.privacyScreen(session.privacyScreen);
        if (ready && session != null && !session.isClosed()) {
            long now = android.os.SystemClock.elapsedRealtime();
            if (privacyRestoreTracker.observeStatus(session.privacyScreen, now, session.isViewOnly())) {
                session.enablePrivacySilently();
            }
        }
        if (!ready || session == null || !session.privacyScreen.unlockNotice) {
            dismissPrivacyUnlockDialog(); return;
        }
        if (!foreground || pictureInPictureUi || isInPictureInPictureMode() || isFinishing()) return;
        if (privacyUnlockDialog == null) {
            releaseKeys();
            if (controls != null) { controls.closeKeyboard(); controls.cancelMouseInput(); }
            if (video != null) video.releaseMouse();
            privacyUnlockDialog = new AlertDialog.Builder(this).setTitle(L10n.tr("隐私屏已被解锁"))
                .setMessage(L10n.tr("被控端已通过组合键解除隐私屏。点击“锁定”将重新开启隐私屏，并禁止本机使用组合键解锁。"))
                .setNegativeButton(L10n.tr("确认"), (dialog, which) -> {
                    if (session != null) session.privacyScreen.unlockNotice = false;
                    dismissPrivacyUnlockDialog();
                }).setPositiveButton(L10n.tr("锁定"), null).create();
            privacyUnlockDialog.setCancelable(false);
            privacyUnlockDialog.show();
            privacyUnlockDialog.getButton(AlertDialog.BUTTON_POSITIVE).setOnClickListener(view -> {
                if (session != null && session.lockPrivacy()) {
                    privacyRestoreTracker.onUserAction(true);
                }
            });
        }
        String feedback = session.privacyScreen.feedback(android.os.SystemClock.elapsedRealtime());
        privacyUnlockDialog.setMessage(L10n.tr("被控端已通过组合键解除隐私屏。点击“锁定”将重新开启隐私屏，并禁止本机使用组合键解锁。")
            + (feedback.isEmpty() ? "" : "\n\n" + feedback));
        privacyUnlockDialog.getButton(AlertDialog.BUTTON_POSITIVE).setEnabled(
            !session.isViewOnly() && session.privacyScreen.canLock(android.os.SystemClock.elapsedRealtime()));
    }
    @Override public void videoSize(int width, int height) {
        NativeSession.logDiagnosticEvent("video-size ui=" + width + "x" + height
                + " has_video=" + (video != null) + " has_controls=" + (controls != null));
        videoWidth = width;
        videoHeight = height;
        if (video != null) video.videoSize(width, height,
                session != null && session.frameDisplay == selectedDisplay ? selectedDisplay : -1);
        if (controls != null) {
            controls.videoSize(width, height);
            controls.showGestureGuideIfNeeded(preferences);
            if (session != null && !session.isViewOnly() && !session.isNoScreenOnly()
                    && !session.isExtendedDisplayOnly() && width > 0 && height > 0
                    && video != null && video.getWidth() > 0 && video.getHeight() > 0
                    && autoMatchResolution.supported && !autoMatchResolution.enabled) {
                double screenRatio = (double) video.getWidth() / video.getHeight();
                double frameRatio = (double) width / height;
                double diff = Math.abs(screenRatio - frameRatio) / Math.max(screenRatio, frameRatio);
                controls.showAutoMatchPrompt(diff > 0.18);
            }
        }
        if (extendedDisplayOverlay != null) extendedDisplayOverlay.onVideoSize(width, height);
        pictureInPicture.videoSize(width, height);
        updatePictureInPicture();
    }
    @Override public void clipboard(String value) {
        remoteClipboard = value;
        if (session != null) session.clipboardSync.receive(value);
    }
    @Override public void portForwardChanged() {
        if (portForwardView != null) portForwardView.refresh();
        if (controls != null) controls.refreshSessionControls();
    }
    @Override public void gamepadRumble(int slot, int largeMotor, int smallMotor, int durationMs) {
        if (physicalGamepad != null) {
            physicalGamepad.handleRumble(slot, largeMotor, smallMotor, durationMs, acceptsRemoteGamepad());
        }
    }
    @Override public void gamepadHostStatusChanged() {
        if (session == null || !session.supportsGamepad() || session.isViewOnly()
                || !PhysicalGamepadBridge.isDriverReady(session.gamepadDriverStatus())) {
            resetPhysicalGamepad(true);
        }
        if (controls != null) controls.refreshGamepadStatus();
    }
    @Override public void statistics(RemoteNetworkStatistics.Snapshot value){
        long now = android.os.SystemClock.elapsedRealtime();
        if (displayDpi.tick(now) && controls != null) controls.displayDpi(displayDpi, selectedDisplay);
        if (autoMatchResolution.tick(now) && controls != null) controls.autoMatchResolution(autoMatchResolution);
        renderRemoteUpdateUi();
        if(controls!=null)controls.statistics(value);
        if(portForwardView!=null&&session!=null&&ready)session.refreshPortForwardStatuses();
        if(value.fps>0)capturePreviewIfNeeded();
    }
    @Override public boolean onGenericMotionEvent(MotionEvent event) {
        // Position-class touchpad wheels follow keyboard focus. Give local controls first refusal.
        boolean allowScroll = (controls != null && controls.acceptsTouchpadScroll())
                || (controls == null && session != null && session.isExtendedDisplayOnly() && !session.isViewOnly());
        if (resumed && "session".equals(page) && video != null && allowScroll
                && video.forwardRawTouchpadScroll(event)) return true;
        return super.onGenericMotionEvent(event);
    }

    private boolean acceptsRemoteKeys() {
        return foreground && resumed && ready && session != null && !session.isClosed() &&
                !session.isViewOnly() && "session".equals(page) && !pictureInPictureUi &&
                !isInPictureInPictureMode() && privacyUnlockDialog == null && windowsUnlockDialog == null && portForwardDialog == null && hasWindowFocus();
    }

    private boolean acceptsRemoteGamepad() {
        if (!acceptsRemoteKeys() || controls == null || controls.menuOpen()
                || controls.isEditingGameControls() || !session.supportsGamepad()
                || !PhysicalGamepadBridge.isDriverReady(session.gamepadDriverStatus())) {
            return false;
        }
        View focus = getCurrentFocus();
        return !(focus instanceof EditText) || focus instanceof RemoteKeyboardInput;
    }

    @Override public boolean dispatchGenericMotionEvent(MotionEvent event) {
        if (physicalGamepad != null && acceptsRemoteGamepad()
                && physicalGamepad.onGenericMotionEvent(event)) {
            return true;
        }
        return super.dispatchGenericMotionEvent(event);
    }

    private void syncKeyboardCapture() {
        if (Build.VERSION.SDK_INT < 36 || Build.VERSION.SDK_INT_FULL < Build.VERSION_CODES_FULL.BAKLAVA_1) return;
        View focus = getCurrentFocus();
        boolean sessionUiActive = (controls != null && !controls.menuOpen())
                || extendedDisplayOverlay != null;
        boolean capture = acceptsRemoteKeys() && "windows".equals(hostPlatform) &&
                sessionUiActive &&
                (!(focus instanceof EditText) || focus instanceof RemoteKeyboardInput);
        if (keyboardCaptureRequested == capture) return;
        keyboardCaptureRequested = capture;
        if (!capture) releaseKeys();
        Window window = getWindow();
        WindowManager.LayoutParams attrs = window.getAttributes();
        attrs.setKeyboardCaptureEnabled(capture);
        window.setAttributes(attrs);
    }

    private boolean useLayoutText() {
        return session != null && session.supportsTextInput()
                && ((controls != null && !controls.gameModeActive()) || extendedDisplayOverlay != null);
    }

    @Override public boolean dispatchKeyEvent(KeyEvent event) {
        if (physicalGamepad != null && physicalGamepad.onKeyEvent(event, acceptsRemoteGamepad())) {
            return true;
        }
        return forwardRemoteKey(event, false) || super.dispatchKeyEvent(event);
    }

    private boolean forwardRemoteKey(KeyEvent event, boolean preIme) {
        int keyCode = event.getKeyCode(), deviceId = event.getDeviceId();
        if (preIme && keyCode == KeyEvent.KEYCODE_BACK) return false;
        if (event.getAction() == KeyEvent.ACTION_UP) {
            // Release the original route even if the modifier state or focused view changed.
            if (keyCode == KeyEvent.KEYCODE_BACK && !RemotePhysicalKeyboard.isEscBack(event) &&
                    video != null && video.mouseInput.backButtonUp(deviceId)) return true;
            return physicalKeyboard.up(deviceId, keyCode);
        }
        if (event.getAction() != KeyEvent.ACTION_DOWN || !acceptsRemoteKeys() ||
                (controls != null && controls.menuOpen())) {
            return false;
        }
        InputDevice device = event.getDevice();
        boolean hardware = device != null && !device.isVirtual() && (event.getFlags() & KeyEvent.FLAG_SOFT_KEYBOARD) == 0
                && event.isFromSource(InputDevice.SOURCE_KEYBOARD);
        if (preIme && !hardware) return false;
        if (hardware && (keyCode == KeyEvent.KEYCODE_ENTER || keyCode == KeyEvent.KEYCODE_NUMPAD_ENTER)
                && event.hasModifiers(KeyEvent.META_CTRL_ON | KeyEvent.META_ALT_ON)
                && event.getRepeatCount() == 0 && controls != null && controls.toggleGameMouse()) {
            physicalKeyboard.consumeLocally(event);
            return true;
        }
        View focus = getCurrentFocus();
        boolean remoteEditor = focus instanceof RemoteKeyboardInput;
        if (keyCode == KeyEvent.KEYCODE_BACK) {
            boolean hasSessionUi = controls != null || extendedDisplayOverlay != null;
            if (!hasSessionUi || (controls != null && controls.menuOpen())
                    || (focus instanceof EditText && !remoteEditor))
                return false;
            boolean acceptsRemappedMouse = controls != null
                    ? controls.acceptsRemappedMouseButton()
                    : (extendedDisplayOverlay != null);
            if (video != null && acceptsRemappedMouse && RemoteMouseInput.isRightButtonBack(event)) {
                video.mouseInput.backButtonDown(deviceId, event.getRepeatCount());
                return true;
            }
            if (!RemotePhysicalKeyboard.isEscBack(event)) return false;
        }
        boolean shortcut = event.isCtrlPressed() || event.isAltPressed() || event.isMetaPressed() ||
                (hardware && physicalKeyboard.hasShortcutModifier());
        int vk = KeyMap.windowsCode(keyCode);
        boolean custom = hardware && mappingEnabled();
        boolean mapped = custom && (mappedKeys.contains(vk) || mappedShortcuts.stream().anyMatch(physicalKeyboard::isHeld) ||
                mappedKeys.contains(vk | (KeyboardMappingDialog.modifiers(event) << 16)));
        boolean layoutText = hardware && !mapped && useLayoutText();
        if (layoutText && physicalKeyboard.layoutChord(event)) shortcut = false;
        final boolean forwardShortcut = shortcut;
        boolean preferImeKeys = session.prefersImeKeys();
        boolean swap = hardware && !custom && controls != null && controls.swapMacCtrlCmd();
        return physicalKeyboard.down(event, hardware, layoutText, preferImeKeys, swap, mapped, code -> {
            if (!(focus instanceof EditText)) return true;
            if (!remoteEditor) return false;
            RemoteKeyboardInput editor = (RemoteKeyboardInput) focus;
            if (!editor.isAcceptingInput()) return true;
            boolean forward = mapped || (hardware && preferImeKeys) || forwardShortcut ||
                    code == 17 || code == 18 || code == 91 || code == 27 || code == 9 ||
                    (code >= 33 && code <= 40) || code == 45 || code == 46 || (code >= 112 && code <= 123);
            return forward && editor.prepareRemoteKey();
        });
    }

    private void releaseKeys() {
        physicalKeyboard.releaseAll();
        resetPhysicalGamepad(false);
    }

    private void resetPhysicalGamepad(boolean detachFromHost) {
        if (physicalGamepad != null) {
            physicalGamepad.resetAll(detachFromHost);
        }
    }
    private void navigateBack(){if(backAction==null)return;navigatingBack=true;try{backAction.run();}finally{navigatingBack=false;}}
    private void back() {
        if (sessionAutoReconnectActive) {
            userInitiatedDisconnect = true;
            cancelSessionAutoReconnect();
            end("");
            return;
        }
        if (session != null && ready) {
            if ("port-forward".equals(page)) {
                confirmTunnelDisconnect();
                return;
            }
            if ("files".equals(page)) {
                confirmFilesDisconnect();
                return;
            }
            if (session.isExtendedDisplayOnly()) {
                if (extendedDisplayStatus != null && extendedDisplayStatus.state == RemoteExtendedDisplay.State.ACTIVE) {
                    new AlertDialog.Builder(this)
                            .setTitle(RemoteExtendedDisplay.bi("退出拓展屏模式？", "Exit Extended Display?"))
                            .setMessage(RemoteExtendedDisplay.bi("退出后将立刻回收 Windows 虚拟副屏并返回首页。",
                                    "The Windows virtual display will be released immediately and you will return home."))
                            .setNegativeButton(L10n.tr("取消"), null)
                            .setPositiveButton(RemoteExtendedDisplay.bi("退出拓展屏", "Exit"),
                                    (d, w) -> disconnectExtendedDisplay())
                            .show();
                } else {
                    disconnectExtendedDisplay();
                }
                return;
            }
            if (controls != null) controls.dismissPanelOnBack();
            return;
        }
        pageHost.finish();
        if (session != null) { userInitiatedDisconnect = true; end(""); }
        else if (backAction != null) navigateBack();
        else finish();
    }
    @Override public void onWindowFocusChanged(boolean focus) {
        super.onWindowFocusChanged(focus);
        updateClipboardFocus();
        syncKeyboardCapture();
        if (focus) {
            applySystemBars();
        } else {
            releaseKeys();
            if (video != null) video.releaseMouse();
        }
    }
    @Override public void onMultiWindowModeChanged(boolean multiWindow, Configuration config) {
        super.onMultiWindowModeChanged(multiWindow, config);
        applySystemBars();
        updateWindowOrientation();
    }
    private void updateWindowOrientation() {
        if (!page.equals("session")) updateHomeOrientation();
        else if (!isInPictureInPictureMode()) applySessionOrientation();
    }
    // The manifest keeps key dispatch enabled so hardware Back events retain their source.
    @SuppressWarnings("deprecation")
    @android.annotation.SuppressLint("GestureBackNavigation") @Override public void onBackPressed(){back();}
    @Override public void onConfigurationChanged(Configuration config){
        super.onConfigurationChanged(config);
        // 会话结束后再应用新主题，避免系统切换外观时重建视频窗口。
        if(session==null&&themeChanged()){recreateForTheme();return;}
        releaseKeys();
        updateWindowOrientation();
        sizePasswordDialog();
        sizeClipboardDialog();
        sizePortForwardDialog();
        if(privacyDialog instanceof PrivacyConsentDialog)((PrivacyConsentDialog)privacyDialog).updateSize();
        if(controls!=null&&!pictureInPictureUi)controls.post(controls::constrainPanels);
        if(video!=null)video.post(this::updatePictureInPicture);
        if (ready && session != null && !session.isClosed() && !session.isViewOnly()
                && !session.isNoScreenOnly() && !session.isExtendedDisplayOnly()
                && autoMatchResolution.supported && autoMatchResolution.enabled) {
            mainHandler.removeCallbacks(autoMatchRotationDebounce);
            mainHandler.postDelayed(autoMatchRotationDebounce, 350L);
        }
    }
    private boolean supportsPictureInPicture(){return getPackageManager().hasSystemFeature(android.content.pm.PackageManager.FEATURE_PICTURE_IN_PICTURE);}
    private boolean canUsePictureInPicture(){
        if(session!=null&&(session.isNoScreenOnly()||session.isExtendedDisplayOnly()))return false;
        if(!preferences.getBoolean(AUTO_PICTURE_IN_PICTURE, true) || !supportsPictureInPicture())return false;
        android.app.AppOpsManager ops=getSystemService(android.app.AppOpsManager.class);
        int mode=ops.checkOpNoThrow(android.app.AppOpsManager.OPSTR_PICTURE_IN_PICTURE,android.os.Process.myUid(),getPackageName());
        return mode==android.app.AppOpsManager.MODE_ALLOWED||mode==android.app.AppOpsManager.MODE_DEFAULT;
    }
    private void captureBackgroundSession(){
        BackgroundSession retained=backgroundSession;if(retained==null)return;
        retained.identity=localIdentity;retained.signalState=signalState;retained.platform=hostPlatform;retained.displays=displays;
        retained.muted=muted;retained.selectedDisplay=selectedDisplay;retained.remoteServiceAvailable=remoteServiceAvailable;
        retained.clipboard=remoteClipboard;retained.videoSettings=videoSettings;retained.displayResolutions=displayResolutions;
        retained.displayDpi=displayDpi;retained.hostUpdater=hostUpdater;retained.autoMatchResolution=autoMatchResolution;
        retained.width=videoWidth;retained.height=videoHeight;
        retained.tunnelOnly=session!=null&&session.isTunnelOnly();
        retained.fileTransferOnly=session!=null&&session.isFileTransferOnly();
        retained.remoteUpdateOnly=session!=null&&session.isRemoteUpdateOnly();
        retained.extendedDisplayOnly=session!=null&&session.isExtendedDisplayOnly();
        retained.extendedDisplayConfig=extendedDisplayConfig;
        retained.extendedDisplayStatus=extendedDisplayStatus;
        retained.activePortForwardCount=session!=null?session.activePortForwardCount():0;
        retained.hasActiveFileTransfers=session!=null&&session.hasActiveFileTransfers();
        retained.desiredPrivacyEnabled=privacyRestoreTracker.isDesiredEnabled();
    }
    private boolean prepareBackgroundSession(boolean inform){
        if(!ready||session==null||session.isClosed()||isFinishing()||!hasNetworkConsent())return false;
        if(backgroundSession!=null&&!backgroundSession.ended)return RemoteSessionService.current()==backgroundSession;
        BackgroundSession retained=new BackgroundSession(this,session,host,port,connectedRemote);
        backgroundSession=retained;captureBackgroundSession();retained.attach(this);session.setListener(retained);
        if(!RemoteSessionService.retain(this,retained)){
            session.setListener(this);retained.detach(this);backgroundSession=null;
            if(inform)toast(L10n.tr("后台保活未能启动，请保持应用在前台"));return false;
        }
        if(inform){
            toast(L10n.tr("已启用后台保活，可从连接通知返回或断开"));
            requestBackgroundNotifications();
        }
        return true;
    }
    private void requestBackgroundNotifications(){
        if(android.os.Build.VERSION.SDK_INT>=33&&checkSelfPermission(android.Manifest.permission.POST_NOTIFICATIONS)!=android.content.pm.PackageManager.PERMISSION_GRANTED&&!preferences.getBoolean("notificationPermissionAsked",false)){
            preferences.edit().putBoolean("notificationPermissionAsked",true).apply();
            requestPermissions(new String[]{android.Manifest.permission.POST_NOTIFICATIONS},43);
        }
    }
    private boolean restoreBackgroundSession(){
        BackgroundSession retained=backgroundSession!=null?backgroundSession:RemoteSessionService.current();
        if(retained==null)return false;
        if(retained.ended||retained.session.isClosed()||!hasNetworkConsent()||!host.equals(retained.host)||port!=retained.port){
            retained.detach(this);retained.finish(L10n.tr("后台连接已结束，请重新连接"));backgroundSession=null;
            if(session==retained.session)end(retained.endReason);return false;
        }
        boolean tunnelOnly = retained.tunnelOnly || retained.session.isTunnelOnly();
        boolean fileTransferOnly = !tunnelOnly && (retained.fileTransferOnly || retained.session.isFileTransferOnly());
        boolean remoteUpdateOnly = !tunnelOnly && !fileTransferOnly && (retained.remoteUpdateOnly || retained.session.isRemoteUpdateOnly());
        boolean extendedDisplayOnly = !tunnelOnly && !fileTransferOnly && !remoteUpdateOnly
                && (retained.extendedDisplayOnly || retained.session.isExtendedDisplayOnly());
        boolean rebuild = tunnelOnly
                ? (session != retained.session || !"port-forward".equals(page) || portForwardView == null)
                : fileTransferOnly
                ? (session != retained.session || !"files".equals(page) || standaloneFilesView == null)
                : remoteUpdateOnly
                ? false
                : extendedDisplayOnly
                ? (session != retained.session || video == null || extendedDisplayOverlay == null || !"session".equals(page))
                : (session != retained.session || video == null || !"session".equals(page));
        backgroundSession=retained;session=retained.session;
        if(retained.signaling!=null){
            signaling=retained.signaling;retained.signaling=null;signaling.setListener(this);
            signalingServer=serverKey();localIdentity=retained.identity;signalState=retained.signalState;
        }
        connectedRemote=retained.remote;
        sessionDefaults = defaultsForDevice(connectedRemote);
        hostPlatform=retained.platform;loadKeyboardMapping();displays=retained.displays;muted=retained.muted;selectedDisplay=retained.selectedDisplay;
        remoteServiceAvailable=retained.remoteServiceAvailable;remoteClipboard=retained.clipboard;
        videoSettings=retained.videoSettings;displayResolutions=retained.displayResolutions;
        displayDpi=retained.displayDpi;hostUpdater=retained.hostUpdater;autoMatchResolution=retained.autoMatchResolution;
        extendedDisplayConfig=retained.extendedDisplayConfig;
        extendedDisplayStatus=retained.extendedDisplayStatus;
        privacyRestoreTracker.setDesiredEnabled(retained.desiredPrivacyEnabled);
        ready=true;retained.attach(this);
        if (tunnelOnly) {
            if (rebuild) portForwardPage();
            retained.setBackground(false);
            session.refreshPortForwardStatuses();
            signaling(signalState, localIdentity);
            return true;
        }
        if (fileTransferOnly) {
            if (rebuild) filesPage();
            else if (standaloneFilesView != null) {
                standaloneFilesView.updateDeviceTitle(currentDeviceTitle());
                standaloneFilesView.onHostInfo();
                standaloneFilesView.filesChanged();
            }
            retained.setBackground(false);
            signaling(signalState, localIdentity);
            return true;
        }
        if (remoteUpdateOnly) {
            retained.setBackground(false);
            signaling(signalState, localIdentity);
            return true;
        }
        if (extendedDisplayOnly) {
            extendedDisplayStartSent = true;
            String extHostKey = extendedDisplayHostKey(connectedRemote);
            if (extendedDisplayConfig == null) {
                extendedDisplayConfig = RemoteExtendedDisplay.Config.load(preferences, this, extHostKey);
            }
            extendedDisplayConfigHostKey = extHostKey;
            if (rebuild) extendedDisplayScreen();
            else if (video != null) video.attachSurfaceIfValid();
            if (retained.width > 0 && retained.height > 0) videoSize(retained.width, retained.height);
            if (extendedDisplayOverlay != null && extendedDisplayStatus != null) {
                extendedDisplayOverlay.applyStatus(extendedDisplayStatus);
            }
            if (session != null) {
                boolean allowInput = extendedDisplayStatus != null
                        ? extendedDisplayStatus.allowInput
                        : (extendedDisplayConfig == null || extendedDisplayConfig.allowInput);
                session.setViewOnly(!allowInput);
            }
            syncKeyboardCapture();
            retained.setBackground(false);
            signaling(signalState, localIdentity);
            return true;
        }
        if(rebuild)sessionScreen();
        else if(video!=null)video.attachSurfaceIfValid();
        if(videoSettings.supported && videoSettings.requestId == 0) updateVideoSettings(videoSettings.selection, 0);
        if(retained.width>0&&retained.height>0)videoSize(retained.width,retained.height);
        if(controls!=null){
            controls.setHostPlatform(hostPlatform);
            controls.setMuted(muted);
            controls.setAudioVolumePercent(preferences.getInt(NativeSession.AUDIO_VOLUME_PREFERENCE, 100));
            controls.setCutoutFullScreen(isCutoutFullScreen());
            controls.setOrientationMode(RemoteOrientation.mode(sessionDefaults, preferences));
            controls.setDisplayList(buildDisplayLabels(), selectedDisplay);
            controls.setExternalPeripherals(hasConnectedPhysicalMouse(), hasConnectedPhysicalKeyboard());
            controls.videoSettings(videoSettings);
            controls.displayResolutions(displayResolutions,selectedDisplay);
            controls.displayDpi(displayDpi,selectedDisplay);
            controls.autoMatchResolution(autoMatchResolution);
            controls.setScreenLockState(session.screenLockState());
            renderRemoteUpdateUi();
        }
        filesChanged("");
        retained.setBackground(false);signaling(signalState,localIdentity);
        return true;
    }
    private android.app.PictureInPictureParams pictureInPictureParams(){
        Rect source = video==null||pictureInPictureUi||isInPictureInPictureMode()?null:video.pictureInPictureBounds();
        return pictureInPicture.parameters(source, canUsePictureInPicture());
    }
    private void updatePictureInPicture(){
        if(!supportsPictureInPicture()||isDestroyed())return;
        try{setPictureInPictureParams(pictureInPictureParams());}
        catch(IllegalArgumentException|IllegalStateException error){android.util.Log.w("CrossDeck","Picture in Picture parameters unavailable",error);}
    }
    private void enterRemotePictureInPicture(){
        if(isInPictureInPictureMode())return;
        if(!canUsePictureInPicture()){
            prepareBackgroundSession(false);return;
        }
        if(!pictureInPicture.canEnter()||session==null||session.isClosed()||isFinishing())return;
        android.app.PictureInPictureParams params=pictureInPictureParams();
        setPictureInPictureUi(true);
        boolean entered=false;
        try{entered=enterPictureInPictureMode(params);}
        catch(IllegalArgumentException|IllegalStateException error){android.util.Log.w("CrossDeck","Picture in Picture could not start",error);}
        if(!entered){setPictureInPictureUi(false);prepareBackgroundSession(false);}
    }
    private void setPictureInPictureUi(boolean value){
        pictureInPictureUi=value;
        updateClipboardFocus();
        if (value) dismissWindowsUnlock();
        if (session != null) session.setUnlockForeground(!value && foreground && resumed);
        if (value && session != null) session.stopMicrophone();
        syncKeyboardCapture();
        if(value){releaseKeys();resetPhysicalGamepad(true);hideKeyboard();pageHost.finish();if(controls!=null)controls.dismissDialogs();if(displayDialog!=null){displayDialog.dismiss();displayDialog=null;}if(disconnectDialog!=null)disconnectDialog.dismiss();if(remoteUpdateDialog!=null)remoteUpdateDialog.dismiss();if(remoteUpdateConfirmDialog!=null)remoteUpdateConfirmDialog.dismiss();if(portForwardDialog!=null)portForwardDialog.dismiss();}
        if(controls!=null)controls.setPictureInPicture(value);
        if(video!=null)video.setPictureInPicture(value);
        if(safeArea!=null)safeArea.requestApplyInsets();
    }
    @Override protected void onUserLeaveHint(){
        super.onUserLeaveHint();
        if(documentSession!=null)return;
        if(!canUsePictureInPicture()||!pictureInPicture.canEnter())prepareBackgroundSession(false);
        else if(android.os.Build.VERSION.SDK_INT<31)enterRemotePictureInPicture();
    }
    @Override public void onPictureInPictureModeChanged(boolean active,Configuration config){
        super.onPictureInPictureModeChanged(active,config);
        if(active){enteredPictureInPicture=true;markSignalingBackgrounded();}
        else if(resumed)verifySignaling();
        setPictureInPictureUi(active);
        if(!active&&video!=null)video.post(this::updatePictureInPicture);
    }
    @android.annotation.TargetApi(31)
    @Override public void onPictureInPictureUiStateChanged(android.app.PictureInPictureUiState state){
        super.onPictureInPictureUiStateChanged(state);
        if(android.os.Build.VERSION.SDK_INT>=35&&state!=null)
            setPictureInPictureUi(state.isTransitioningToPip()||isInPictureInPictureMode());
    }
    @Override protected void onResume(){super.onResume();resumed=true;verifySignaling();syncLanDiscovery();privacyChanged();if(!isInPictureInPictureMode())enteredPictureInPicture=false;setPictureInPictureUi(isInPictureInPictureMode());updatePictureInPicture();if(ready&&session!=null&&!session.isClosed()){session.queryPrivacyScreen(true);session.consumePendingUnlockOffer();windowsUnlockChanged();}if(ready)prepareBackgroundSession(!canUsePictureInPicture());if(portForwardView!=null&&session!=null&&ready)session.refreshPortForwardStatuses();if(backgroundSession!=null)requestBackgroundNotifications();if(remoteUpdateReconnect.isActive()){scheduleRemoteUpdateReconnectTick();renderRemoteUpdateUi();}}
    // onStart marks a new visit; focus/resume callbacks must not reopen a refused notice.
    @Override protected void onPause(){resumed=false;if(lanDiscovery!=null)lanDiscovery.stop();updateClipboardFocus();dismissWindowsUnlock();if(session!=null)session.setUnlockForeground(false);syncKeyboardCapture();releaseKeys();resetPhysicalGamepad(true);if(controls!=null)controls.cancelMouseInput();if(video!=null)video.releaseMouse();super.onPause();}
    @Override protected void onStart(){super.onStart();foreground=true;restoreBackgroundSession();appUpdates.setEnabled(hasNetworkConsent());if(!skipThemeConsent&&!hasNetworkConsent())consent(this::renderSignaling);skipThemeConsent=false;ensureSignaling();showConnectionMessage();}
    @Override protected void onStop(){
        if (lanDiscovery != null) lanDiscovery.stop();
        mainHandler.removeCallbacks(autoMatchRotationDebounce);
        if (sessionAutoReconnectActive) {
            userInitiatedDisconnect = true;
            cancelSessionAutoReconnect();
            end("");
        }
        resetPhysicalGamepad(true);mainHandler.removeCallbacks(remoteUpdateReconnectTick);if(session!=null)session.stopMicrophone();dismissPrivacyUnlockDialog();if(controls!=null){controls.dismissDialogs();controls.closeKeyboard();}if(displayDialog!=null){displayDialog.dismiss();displayDialog=null;}foreground=false;appUpdateInstaller.stop();appUpdates.setEnabled(false);if(privacyDialog!=null)privacyDialog.dismiss();pageHost.finish();
        markSignalingBackgrounded();
        if (extendedDisplayConfigDialog != null) { extendedDisplayConfigDialog.dismiss(); extendedDisplayConfigDialog = null; }
        if(connectionDialog!=null)connectionDialog.dismiss();
        if(portForwardDialog!=null){portForwardDialog.dismiss();portForwardDialog=null;if(!"port-forward".equals(page))portForwardView=null;}
        // Closing native PiP while the screen is interactive is an explicit end.
        // Turning the screen off while in PiP must preserve the background session.
        android.os.PowerManager powerManager = getSystemService(android.os.PowerManager.class);
        boolean screenInteractive = powerManager == null || powerManager.isInteractive();
        boolean pipScreenOff = isInPictureInPictureMode() && !screenInteractive;
        boolean pipExplicitlyClosed = enteredPictureInPicture && !pipScreenOff;
        if(!isFinishing()&&!pipExplicitlyClosed&&ready&&(backgroundSession!=null||documentSession==null)&&prepareBackgroundSession(false)){
            if (controls != null) controls.closeFileBrowser();
            captureBackgroundSession();backgroundSession.detach(this);backgroundSession.setBackground(true);
            backgroundSession.signaling=signaling;
            if(signaling!=null){signaling.setListener(backgroundSession);signaling=null;}
            mainHandler.removeCallbacks(presenceTick);recentPresence.setConnected(false,android.os.SystemClock.elapsedRealtime());announcementInbox.setConnected(false);
            cancelDisplayResolutionTimeout();if(displayResolutions.pending)displayResolutions.expire(displayResolutions.requested.id);
            cancelDisplayDpiTimeout();
            cancelAutoMatchResolutionTimeout();if(autoMatchResolution.pending)autoMatchResolution.expire(autoMatchResolution.requestId);
            cancelVideoSettingsTimeout();if(videoSettings.pending)videoSettings.expire(videoSettings.requestId);
            resetRemoteVersionCheck();if(disconnectDialog!=null)disconnectDialog.dismiss();
        }else if(documentSession==null||documentSession!=session||isFinishing()){if(session!=null)end(isFinishing()?"":L10n.tr("远程窗口已关闭，或后台保活未能启动，会话已结束"));stopSignaling();}
        super.onStop();}
    @Override protected void onDestroy(){
        appUpdateInstaller.close();
        if (clipboardDialog != null) clipboardDialog.dismiss();
        if (Build.VERSION.SDK_INT>=35) unregisterReceiver(systemAppearance);
        releaseKeys();
        if (physicalGamepad != null) {
            physicalGamepad.stop();
            physicalGamepad = null;
        }
        if (lanDiscovery != null) {
            lanDiscovery.stop();
            lanDiscovery = null;
        }
        getSystemService(InputManager.class).unregisterInputDeviceListener(inputDevices);
        CrossDeskApplication.removeNetworkListener(networkListener);dismissPrivacyUnlockDialog();mainHandler.removeCallbacks(documentTimeout);mainHandler.removeCallbacks(remoteUpdateReconnectTick);mainHandler.removeCallbacks(autoMatchRotationDebounce);mainHandler.removeCallbacks(sessionReconnectRunnable);sessionAutoReconnectActive=false;remoteUpdateReconnect.cancel();scrubActiveSessionSecret();documentSession=null;documentToSave=null;appUpdates.setEnabled(false);pageHost.finish();resetRemoteVersionCheck();cancelVideoSettingsTimeout();cancelDisplayResolutionTimeout();cancelDisplayDpiTimeout();cancelAutoMatchResolutionTimeout();previews.removeListener(previewChanged);if(privacyDialog!=null)privacyDialog.dismiss();if(previewDialog!=null)previewDialog.dismiss();announcementInbox.close();if(disconnectDialog!=null)disconnectDialog.dismiss();if(displayDialog!=null){displayDialog.dismiss();displayDialog=null;}if(controls!=null)controls.dismissDialogs();if(passwordDialog!=null)passwordDialog.dismiss();if(progressDialog!=null)progressDialog.dismiss();
        if (extendedDisplayConfigDialog != null) { extendedDisplayConfigDialog.dismiss(); extendedDisplayConfigDialog = null; }
        dismissExtendedDisplayAlert();
        cancelExtendedDisplayStopTimeout();
        if (homeRemoteUpdate != null) homeRemoteUpdate.dismissAndCleanup();
        if (extendedDisplayOverlay != null) { extendedDisplayOverlay.release(); extendedDisplayOverlay = null; }
        if(connectionDialog!=null)connectionDialog.dismiss();
        if(portForwardDialog!=null){portForwardDialog.dismiss();portForwardDialog=null;}
        portForwardView=null;
        standaloneFilesView=null;
        boolean retained=!isFinishing()&&backgroundSession!=null&&!backgroundSession.ended&&RemoteSessionService.current()==backgroundSession;
        if(backgroundSession!=null){
            backgroundSession.detach(this);
            if(!retained)backgroundSession.finish("");
        }
        if(!retained){if(session!=null)session.close();stopSignaling();}else{mainHandler.removeCallbacks(presenceTick);session=signaling=null;}
        super.onDestroy();}
}
