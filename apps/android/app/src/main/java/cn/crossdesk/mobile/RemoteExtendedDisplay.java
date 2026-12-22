package cn.crossdesk.mobile;

import android.app.Activity;
import android.app.AlertDialog;
import android.content.Context;
import android.content.SharedPreferences;
import android.graphics.Rect;
import android.os.Build;
import android.util.DisplayMetrics;
import android.view.Display;
import android.view.WindowManager;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.Switch;
import android.widget.TextView;
import java.util.function.Consumer;
import org.json.JSONObject;

/**
 * Extended-display protocol model, resolution/refresh normalization,
 * bilingual text helpers, and pre-connect configuration dialog.
 */
final class RemoteExtendedDisplay {
    static final int ACTION_QUERY = 0;
    static final int ACTION_START = 1;
    static final int ACTION_UPDATE_LAYOUT = 2;
    static final int ACTION_STOP = 3;
    static final int ACTION_INSTALL_DRIVER = 4;

    static final int PLACEMENT_LEFT = 0;
    static final int PLACEMENT_RIGHT = 1;
    static final int PLACEMENT_TOP = 2;
    static final int PLACEMENT_BOTTOM = 3;

    static final int MIN_WIDTH = 320;
    static final int MAX_WIDTH = 3840;
    static final int MIN_HEIGHT = 240;
    static final int MAX_HEIGHT = 2160;
    static final int DEFAULT_WIDTH = 1920;
    static final int DEFAULT_HEIGHT = 1080;

    static final int PRESET_AUTO = 0;
    static final int PRESET_1080P = 1;
    static final int PRESET_1440P = 2;
    static final int PRESET_1600P = 3;

    private static final String PREF_PLACEMENT = "extDisplayPlacement";
    private static final String PREF_RES_PRESET = "extDisplayResolutionPreset";
    private static final String PREF_REFRESH_RATE = "extDisplayRefreshRate";
    private static final String PREF_ALLOW_INPUT = "extDisplayAllowInput";

    enum State {
        IDLE,
        PROVISIONING,
        ACTIVE,
        STOPPING,
        DRIVER_MISSING,
        REQUIRES_ELEVATION,
        FAILED;

        static State fromWire(String name) {
            if (name == null) return IDLE;
            return switch (name) {
                case "provisioning" -> PROVISIONING;
                case "active" -> ACTIVE;
                case "stopping" -> STOPPING;
                case "driver_missing" -> DRIVER_MISSING;
                case "requires_elevation" -> REQUIRES_ELEVATION;
                case "failed" -> FAILED;
                default -> IDLE;
            };
        }
    }

    static final class Config {
        int placement = PLACEMENT_RIGHT;
        int resolutionPreset = PRESET_AUTO;
        int width = DEFAULT_WIDTH;
        int height = DEFAULT_HEIGHT;
        int refreshRate = 60;
        int dpiPercent = 0;
        boolean allowInput = true;

        Config copy() {
            Config c = new Config();
            c.placement = placement;
            c.resolutionPreset = resolutionPreset;
            c.width = width;
            c.height = height;
            c.refreshRate = refreshRate;
            c.dpiPercent = dpiPercent;
            c.allowInput = allowInput;
            return c;
        }

        static Config load(SharedPreferences prefs, Activity activity) {
            Config c = new Config();
            int[] auto = computeAutoLandscapeResolution(activity);
            int defaultHz = detectDefaultRefreshRate(activity);
            if (prefs != null) {
                int p = prefs.getInt(PREF_PLACEMENT, PLACEMENT_RIGHT);
                c.placement = (p >= PLACEMENT_LEFT && p <= PLACEMENT_BOTTOM) ? p : PLACEMENT_RIGHT;
                int preset = prefs.getInt(PREF_RES_PRESET, PRESET_AUTO);
                c.resolutionPreset = (preset >= PRESET_AUTO && preset <= PRESET_1600P) ? preset : PRESET_AUTO;
                c.refreshRate = normalizeRefreshRate(prefs.getInt(PREF_REFRESH_RATE, defaultHz));
                c.allowInput = prefs.getBoolean(PREF_ALLOW_INPUT, true);
            } else {
                c.refreshRate = defaultHz;
            }
            applyPresetDimensions(c, auto[0], auto[1]);
            return c;
        }

        void save(SharedPreferences prefs) {
            if (prefs == null) return;
            prefs.edit()
                    .putInt(PREF_PLACEMENT, placement)
                    .putInt(PREF_RES_PRESET, resolutionPreset)
                    .putInt(PREF_REFRESH_RATE, refreshRate)
                    .putBoolean(PREF_ALLOW_INPUT, allowInput)
                    .apply();
        }
    }

    static final class Status {
        final State state;
        final String requestId;
        final int placement;
        final int appliedWidth;
        final int appliedHeight;
        final int refreshRate;
        final int left;
        final int top;
        final int right;
        final int bottom;
        final boolean allowInput;
        final String reason;

        Status(State state, String requestId, int placement, int appliedWidth, int appliedHeight,
               int refreshRate, int left, int top, int right, int bottom,
               boolean allowInput, String reason) {
            this.state = state;
            this.requestId = requestId;
            this.placement = placement;
            this.appliedWidth = appliedWidth;
            this.appliedHeight = appliedHeight;
            this.refreshRate = refreshRate;
            this.left = left;
            this.top = top;
            this.right = right;
            this.bottom = bottom;
            this.allowInput = allowInput;
            this.reason = reason;
        }

        static Status fromJson(JSONObject obj) {
            if (obj == null) return null;
            State state = State.fromWire(obj.optString("state", "idle"));
            String reqId = obj.optString("request_id", "");
            int placement = parsePlacement(obj.optString("placement", "right"));
            int appliedW = Math.max(0, obj.optInt("applied_width", 0));
            int appliedH = Math.max(0, obj.optInt("applied_height", 0));
            int hz = Math.max(0, obj.optInt("refresh_rate", 0));
            int left = obj.optInt("left", 0);
            int top = obj.optInt("top", 0);
            int right = obj.optInt("right", 0);
            int bottom = obj.optInt("bottom", 0);
            boolean allowInput = obj.optBoolean("allow_input", false);
            String reason = obj.optString("reason", "");
            return new Status(state, reqId, placement, appliedW, appliedH, hz,
                    left, top, right, bottom, allowInput, reason);
        }
    }

    static String bi(String zh, String en) {
        if (LocalizationKeys.IDS.containsKey(zh)) return L10n.tr(zh);
        return L10n.isChinese() ? zh : en;
    }

    static String biFormat(String zh, String en, Object... args) {
        String template = bi(zh, en);
        if (args == null || args.length == 0) return template;
        String result = template;
        for (int i = 0; i < args.length; i++) {
            result = result.replace("{" + i + "}", String.valueOf(args[i]));
        }
        return result;
    }

    static int parsePlacement(String name) {
        if (name == null) return PLACEMENT_RIGHT;
        return switch (name) {
            case "left" -> PLACEMENT_LEFT;
            case "top" -> PLACEMENT_TOP;
            case "bottom" -> PLACEMENT_BOTTOM;
            default -> PLACEMENT_RIGHT;
        };
    }

    static String placementLabel(int placement) {
        return switch (placement) {
            case PLACEMENT_LEFT -> bi("左侧", "Left");
            case PLACEMENT_TOP -> bi("上方", "Top");
            case PLACEMENT_BOTTOM -> bi("下方", "Bottom");
            default -> bi("右侧", "Right");
        };
    }

    static String[] placementLabels() {
        return new String[]{
                placementLabel(PLACEMENT_LEFT),
                placementLabel(PLACEMENT_RIGHT),
                placementLabel(PLACEMENT_TOP),
                placementLabel(PLACEMENT_BOTTOM)
        };
    }

    static int normalizeRefreshRate(int hz) {
        if (hz <= 0) return 60;
        if (hz <= 75) return 60;
        if (hz <= 105) return 90;
        return 120;
    }

    static int refreshRateToIndex(int hz) {
        int norm = normalizeRefreshRate(hz);
        if (norm == 90) return 1;
        if (norm == 120) return 2;
        return 0;
    }

    static int indexToRefreshRate(int index) {
        if (index == 1) return 90;
        if (index == 2) return 120;
        return 60;
    }

    static void applyPresetDimensions(Config config, int autoW, int autoH) {
        switch (config.resolutionPreset) {
            case PRESET_1080P -> { config.width = 1920; config.height = 1080; }
            case PRESET_1440P -> { config.width = 2560; config.height = 1440; }
            case PRESET_1600P -> { config.width = 2560; config.height = 1600; }
            default -> { config.width = autoW; config.height = autoH; }
        }
    }

    @SuppressWarnings("deprecation")
    static int[] computeAutoLandscapeResolution(Context context) {
        int rawW = DEFAULT_WIDTH;
        int rawH = DEFAULT_HEIGHT;
        try {
            WindowManager wm = (WindowManager) context.getSystemService(Context.WINDOW_SERVICE);
            if (wm != null) {
                if (Build.VERSION.SDK_INT >= 30) {
                    Rect bounds = wm.getMaximumWindowMetrics().getBounds();
                    if (bounds.width() > 0 && bounds.height() > 0) {
                        rawW = bounds.width();
                        rawH = bounds.height();
                    }
                } else {
                    DisplayMetrics dm = new DisplayMetrics();
                    Display display = wm.getDefaultDisplay();
                    if (display != null) {
                        display.getRealMetrics(dm);
                        if (dm.widthPixels > 0 && dm.heightPixels > 0) {
                            rawW = dm.widthPixels;
                            rawH = dm.heightPixels;
                        }
                    }
                }
            }
        } catch (RuntimeException ignored) {
            DisplayMetrics dm = context.getResources().getDisplayMetrics();
            if (dm.widthPixels > 0 && dm.heightPixels > 0) {
                rawW = dm.widthPixels;
                rawH = dm.heightPixels;
            }
        }
        int w = Math.max(rawW, rawH);
        int h = Math.min(rawW, rawH);
        return normalizeResolution(w, h);
    }

    static int[] normalizeResolution(int width, int height) {
        if (width <= 0 || height <= 0) {
            return new int[]{DEFAULT_WIDTH, DEFAULT_HEIGHT};
        }
        double scale = 1.0;
        if (width > MAX_WIDTH) {
            scale = Math.min(scale, (double) MAX_WIDTH / width);
        }
        if (height > MAX_HEIGHT) {
            scale = Math.min(scale, (double) MAX_HEIGHT / height);
        }
        int w = (int) Math.round(width * scale);
        int h = (int) Math.round(height * scale);
        w = Math.max(MIN_WIDTH, Math.min(MAX_WIDTH, w)) & ~1;
        h = Math.max(MIN_HEIGHT, Math.min(MAX_HEIGHT, h)) & ~1;
        if (w < MIN_WIDTH) w = MIN_WIDTH;
        if (h < MIN_HEIGHT) h = MIN_HEIGHT;
        return new int[]{w, h};
    }

    @SuppressWarnings("deprecation")
    static int detectDefaultRefreshRate(Activity activity) {
        if (activity == null) return 60;
        try {
            Display display = null;
            if (Build.VERSION.SDK_INT >= 30) {
                display = activity.getDisplay();
            } else {
                WindowManager wm = activity.getWindowManager();
                if (wm != null) display = wm.getDefaultDisplay();
            }
            if (display != null) {
                return normalizeRefreshRate(Math.round(display.getRefreshRate()));
            }
        } catch (RuntimeException ignored) { }
        return 60;
    }

    static String statusReasonMessage(Status status) {
        if (status == null) {
            return bi("拓展屏启动失败，请重试。", "Failed to start extended display. Please try again.");
        }
        String reason = status.reason == null ? "" : status.reason;
        return switch (reason) {
            case "unsupported" -> bi("远端宿主机暂不支持拓展屏模式（目前仅支持 Windows 宿主机）。",
                    "Extended display mode is not supported on this host (Windows hosts only).");
            case "driver_missing" -> bi("Windows 宿主机尚未安装虚拟显示器驱动（usbmmidd）。",
                    "The virtual display driver (usbmmidd) is not installed on the Windows host.");
            case "package_missing" -> bi("Windows 宿主机安装包缺少虚拟显示器驱动组件，请重新安装最新版 CrossDeck。",
                    "The virtual display driver files are missing on the Windows host. Please reinstall the latest CrossDeck.");
            case "requires_elevation" -> bi("宿主机当前缺少管理员权限或系统服务，无法直接创建/安装虚拟拓展屏。",
                    "Administrator permission or the CrossDeck system service is required on the host to create or install the virtual display.");
            case "privacy_active" -> bi("宿主机当前已开启隐私屏，无法同时启用拓展屏模式。",
                    "Privacy screen is currently active on the host and cannot run together with extended display mode.");
            case "limit_reached" -> bi("宿主机已达到拓展屏数量上限。",
                    "The host has reached the maximum number of active extended displays.");
            case "invalid_params" -> bi("拓展屏分辨率或刷新率参数不受宿主机支持。",
                    "The requested resolution or refresh rate is not valid for the host.");
            case "topology_failed" -> bi("宿主机应用虚拟拓展屏布局失败，请重试或检查显示设置。",
                    "Failed to apply the extended display layout on the host. Please try again.");
            case "provision_failed" -> bi("宿主机创建虚拟拓展屏失败，请重试。",
                    "Failed to create the virtual extended display on the host. Please try again.");
            case "release_failed" -> bi("宿主机释放虚拟拓展屏失败。",
                    "Failed to release the virtual extended display on the host.");
            case "unauthorized_session" -> bi("当前会话未获得拓展屏操作授权。",
                    "This session is not authorized for extended display control.");
            case "busy" -> bi("宿主机正在处理另一项显示变更，请稍后重试。",
                    "The host is busy with another display change. Please try again shortly.");
            case "reboot_required" -> bi("虚拟显示器驱动安装完成，请在 Windows 宿主机重启后再连接拓展屏。",
                    "The virtual display driver was installed. Please restart the Windows host before connecting.");
            default -> {
                if (status.state == State.DRIVER_MISSING) {
                    yield bi("Windows 宿主机尚未安装虚拟显示器驱动（usbmmidd）。",
                            "The virtual display driver (usbmmidd) is not installed on the Windows host.");
                }
                if (status.state == State.REQUIRES_ELEVATION) {
                    yield bi("宿主机需要管理员权限或系统服务才能启用拓展屏。",
                            "Host administrator permission or system service is required for extended display.");
                }
                if (!reason.isEmpty()) {
                    yield biFormat("拓展屏操作失败：{0}", "Extended display error: {0}", reason);
                }
                yield bi("拓展屏启动失败，请重试。", "Failed to start extended display. Please try again.");
            }
        };
    }

    static AlertDialog showConfigDialog(
            Activity activity, MobileUi ui, SharedPreferences prefs,
            String deviceName, Consumer<Config> onConfirm) {
        int[] auto = computeAutoLandscapeResolution(activity);
        Config draft = Config.load(prefs, activity);

        LinearLayout content = ui.column();
        content.setPadding(ui.dp(20), ui.dp(12), ui.dp(20), ui.dp(4));

        TextView placementTitle = ui.text(bi("相对主机位置", "Position Relative to Host"), 14, true);
        content.addView(placementTitle);
        ui.gap(content, 6);
        SegmentedControl placementSeg = new SegmentedControl(
                ui, placementLabels(), draft.placement, true,
                idx -> draft.placement = idx);
        content.addView(placementSeg);

        ui.gap(content, 14);
        TextView resTitle = ui.text(L10n.tr("分辨率"), 14, true);
        content.addView(resTitle);
        ui.gap(content, 6);
        String[] resLabels = new String[]{
                bi("匹配本机", "Auto"),
                "1080p",
                "1440p",
                "1600p"
        };
        TextView resDetail = ui.text("", 12, false);
        resDetail.setTextColor(ui.secondary);
        Runnable syncResDetail = () -> {
            applyPresetDimensions(draft, auto[0], auto[1]);
            String suffix = draft.resolutionPreset == PRESET_AUTO
                    ? bi("（自动匹配本机横屏）", " (auto-matched landscape)")
                    : "";
            resDetail.setText(draft.width + " × " + draft.height + suffix);
        };
        syncResDetail.run();
        SegmentedControl resSeg = new SegmentedControl(
                ui, resLabels, draft.resolutionPreset, true,
                idx -> {
                    draft.resolutionPreset = idx;
                    syncResDetail.run();
                });
        content.addView(resSeg);
        ui.gap(content, 5);
        content.addView(resDetail);

        ui.gap(content, 14);
        TextView hzTitle = ui.text(bi("刷新率", "Refresh Rate"), 14, true);
        content.addView(hzTitle);
        ui.gap(content, 6);
        SegmentedControl hzSeg = new SegmentedControl(
                ui, new String[]{"60Hz", "90Hz", "120Hz"},
                refreshRateToIndex(draft.refreshRate), true,
                idx -> draft.refreshRate = indexToRefreshRate(idx));
        content.addView(hzSeg);

        ui.gap(content, 14);
        Switch allowInputSwitch = new Switch(activity);
        allowInputSwitch.setText(bi("允许本机触控与键鼠反向操控", "Allow touch & keyboard/mouse input"));
        allowInputSwitch.setTextColor(ui.ink);
        allowInputSwitch.setTextSize(14);
        allowInputSwitch.setMinHeight(ui.dp(44));
        allowInputSwitch.setChecked(draft.allowInput);
        allowInputSwitch.setOnCheckedChangeListener((button, checked) -> draft.allowInput = checked);
        content.addView(allowInputSwitch);

        TextView inputHint = ui.text(
                bi("关闭后仅作为副屏显示（仍完整呈现宿主机鼠标指针）。",
                        "When off, acts as display-only while still showing the host cursor."),
                12, false);
        inputHint.setTextColor(ui.secondary);
        content.addView(inputHint);

        ScrollView scroll = new ScrollView(activity);
        scroll.addView(content);

        String title = (deviceName == null || deviceName.isEmpty())
                ? bi("作为拓展屏连接", "Connect as Extended Display")
                : deviceName + " · " + bi("作为拓展屏连接", "Extended Display");

        AlertDialog dialog = new AlertDialog.Builder(activity)
                .setTitle(title)
                .setView(scroll)
                .setNegativeButton(L10n.tr("取消"), null)
                .setPositiveButton(bi("连接拓展屏", "Connect"), (d, w) -> {
                    draft.save(prefs);
                    onConfirm.accept(draft.copy());
                })
                .create();
        dialog.show();
        return dialog;
    }

    private RemoteExtendedDisplay() {}
}
