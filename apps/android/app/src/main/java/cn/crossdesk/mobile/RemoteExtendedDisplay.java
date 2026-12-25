package cn.crossdesk.mobile;

import android.app.Activity;
import android.app.AlertDialog;
import android.content.Context;
import android.content.SharedPreferences;
import android.graphics.Color;
import android.graphics.Rect;
import android.graphics.Typeface;
import android.graphics.drawable.GradientDrawable;
import android.os.Build;
import android.text.Editable;
import android.text.InputFilter;
import android.text.InputType;
import android.text.TextWatcher;
import android.util.DisplayMetrics;
import android.util.TypedValue;
import android.view.Display;
import android.view.Gravity;
import android.view.View;
import android.view.Window;
import android.view.WindowManager;
import android.widget.Button;
import android.widget.EditText;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.Switch;
import android.widget.TextView;
import java.util.Locale;
import java.util.function.Consumer;
import org.json.JSONException;
import org.json.JSONObject;

/**
 * Extended-display protocol model, resolution/refresh/DPI normalization,
 * per-host persistence (including staggered custom position), bilingual
 * text helpers, and pre-connect configuration dialog.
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
    static final int MAX_WIDTH = 4096;
    static final int MIN_HEIGHT = 240;
    static final int MAX_HEIGHT = 4096;
    static final int DEFAULT_WIDTH = 1920;
    static final int DEFAULT_HEIGHT = 1080;

    static final int MIN_CUSTOM_COORD = -32768;
    static final int MAX_CUSTOM_COORD = 32768;
    static final int MIN_DPI_PERCENT = 100;
    static final int MAX_DPI_PERCENT = 300;
    static final int[] DPI_SCALES = {0, 100, 125, 150, 175, 200, 225, 250, 300};

    static final int PRESET_AUTO = 0;
    static final int PRESET_1080P = 1;
    static final int PRESET_1440P = 2;
    static final int PRESET_1600P = 3;
    static final int PRESET_CUSTOM = 4;

    private static final String PREF_PLACEMENT = "extDisplayPlacement";
    private static final String PREF_RES_PRESET = "extDisplayResolutionPreset";
    private static final String PREF_REFRESH_RATE = "extDisplayRefreshRate";
    private static final String PREF_ALLOW_INPUT = "extDisplayAllowInput";
    private static final String PREF_HOST_PREFIX = "extDisplayHostConfig:";

    static String hostStorageKey(String serverKey, String remoteId) {
        String id = remoteId == null ? "" : remoteId.trim();
        if (id.isEmpty()) return "";
        String server = serverKey == null ? "" : serverKey.trim().toLowerCase(Locale.ROOT);
        return server.isEmpty() ? id : (server + "/" + id);
    }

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
        boolean useCustomResolution = false;
        int refreshRate = 60;
        int dpiPercent = 0;
        boolean allowInput = true;
        boolean hasCustomPosition = false;
        int customLeft = 0;
        int customTop = 0;

        void clearCustomPosition() {
            hasCustomPosition = false;
            customLeft = 0;
            customTop = 0;
        }

        Config copy() {
            Config c = new Config();
            c.placement = placement;
            c.resolutionPreset = resolutionPreset;
            c.width = width;
            c.height = height;
            c.useCustomResolution = useCustomResolution;
            c.refreshRate = refreshRate;
            c.dpiPercent = dpiPercent;
            c.allowInput = allowInput;
            c.hasCustomPosition = hasCustomPosition;
            c.customLeft = customLeft;
            c.customTop = customTop;
            return c;
        }

        void applyActiveStatus(Status status, Context context) {
            if (status == null || status.state != State.ACTIVE) return;
            placement = status.placement;
            allowInput = status.allowInput;
            if (status.appliedWidth >= MIN_WIDTH && status.appliedWidth <= MAX_WIDTH
                    && status.appliedHeight >= MIN_HEIGHT && status.appliedHeight <= MAX_HEIGHT) {
                int appliedW = status.appliedWidth & ~1;
                int appliedH = status.appliedHeight & ~1;
                if (appliedW != width || appliedH != height) {
                    width = appliedW;
                    height = appliedH;
                    if (useCustomResolution) {
                        resolutionPreset = PRESET_CUSTOM;
                    } else {
                        int matched = matchPresetForDimensions(appliedW, appliedH, resolutionPreset, context);
                        if (matched >= 0) {
                            resolutionPreset = matched;
                            useCustomResolution = false;
                        } else {
                            resolutionPreset = PRESET_CUSTOM;
                            useCustomResolution = true;
                        }
                    }
                }
            }
            if (status.refreshRate > 0) {
                refreshRate = normalizeRefreshRate(status.refreshRate);
            }
            if (status.dpiPercent > 0) {
                dpiPercent = normalizeDpiPercent(status.dpiPercent);
            }
            if (status.hasValidBounds()) {
                hasCustomPosition = true;
                customLeft = status.left;
                customTop = status.top;
            }
        }

        static Config load(SharedPreferences prefs, Activity activity) {
            return load(prefs, activity, null);
        }

        static Config load(SharedPreferences prefs, Activity activity, String hostKey) {
            Config c = new Config();
            int[] auto = computeAutoLandscapeResolution(activity);
            int defaultHz = detectDefaultRefreshRate(activity);
            if (prefs != null && hostKey != null && !hostKey.isEmpty()) {
                String raw = prefs.getString(PREF_HOST_PREFIX + hostKey, null);
                if (raw != null && !raw.isEmpty()) {
                    try {
                        JSONObject obj = new JSONObject(raw);
                        int p = obj.optInt("placement", PLACEMENT_RIGHT);
                        c.placement = (p >= PLACEMENT_LEFT && p <= PLACEMENT_BOTTOM) ? p : PLACEMENT_RIGHT;
                        boolean customRes = obj.optBoolean("useCustomResolution", false);
                        int preset = obj.optInt("resolutionPreset", customRes ? PRESET_CUSTOM : PRESET_AUTO);
                        if (customRes || preset == PRESET_CUSTOM) {
                            c.useCustomResolution = true;
                            c.resolutionPreset = PRESET_CUSTOM;
                            int w = obj.optInt("width", auto[0]);
                            int h = obj.optInt("height", auto[1]);
                            int[] norm = normalizeResolution(w, h);
                            c.width = norm[0];
                            c.height = norm[1];
                        } else {
                            c.useCustomResolution = false;
                            c.resolutionPreset = (preset >= PRESET_AUTO && preset <= PRESET_1600P)
                                    ? preset : PRESET_AUTO;
                            applyPresetDimensions(c, auto[0], auto[1]);
                        }
                        c.refreshRate = normalizeRefreshRate(obj.optInt("refreshRate", defaultHz));
                        c.dpiPercent = normalizeDpiPercent(obj.optInt("dpiPercent", 0));
                        c.allowInput = obj.optBoolean("allowInput", true);
                        boolean hasPos = obj.optBoolean("hasCustomPosition", false);
                        if (hasPos && obj.has("customLeft") && obj.has("customTop")) {
                            int left = obj.optInt("customLeft", 0);
                            int top = obj.optInt("customTop", 0);
                            if (validCustomCoord(left) && validCustomCoord(top)) {
                                c.hasCustomPosition = true;
                                c.customLeft = left;
                                c.customTop = top;
                            } else {
                                c.clearCustomPosition();
                            }
                        } else {
                            c.clearCustomPosition();
                        }
                        return c;
                    } catch (JSONException ignored) {
                        // Fall through to legacy global defaults if stored JSON is malformed.
                    }
                }
            }
            if (prefs != null) {
                int p = prefs.getInt(PREF_PLACEMENT, PLACEMENT_RIGHT);
                c.placement = (p >= PLACEMENT_LEFT && p <= PLACEMENT_BOTTOM) ? p : PLACEMENT_RIGHT;
                int preset = prefs.getInt(PREF_RES_PRESET, PRESET_AUTO);
                c.resolutionPreset = (preset >= PRESET_AUTO && preset <= PRESET_1600P) ? preset : PRESET_AUTO;
                c.useCustomResolution = false;
                c.refreshRate = normalizeRefreshRate(prefs.getInt(PREF_REFRESH_RATE, defaultHz));
                c.dpiPercent = 0;
                c.allowInput = prefs.getBoolean(PREF_ALLOW_INPUT, true);
            } else {
                c.refreshRate = defaultHz;
            }
            applyPresetDimensions(c, auto[0], auto[1]);
            return c;
        }

        void save(SharedPreferences prefs) {
            save(prefs, null);
        }

        void save(SharedPreferences prefs, String hostKey) {
            if (prefs == null) return;
            SharedPreferences.Editor editor = prefs.edit()
                    .putInt(PREF_PLACEMENT, placement)
                    .putInt(PREF_REFRESH_RATE, normalizeRefreshRate(refreshRate))
                    .putBoolean(PREF_ALLOW_INPUT, allowInput);
            if (!useCustomResolution && resolutionPreset >= PRESET_AUTO && resolutionPreset <= PRESET_1600P) {
                editor.putInt(PREF_RES_PRESET, resolutionPreset);
            }
            if (hostKey != null && !hostKey.isEmpty()) {
                try {
                    JSONObject obj = new JSONObject();
                    obj.put("placement", placement);
                    obj.put("resolutionPreset", useCustomResolution ? PRESET_CUSTOM : resolutionPreset);
                    obj.put("width", width);
                    obj.put("height", height);
                    obj.put("useCustomResolution", useCustomResolution);
                    obj.put("refreshRate", normalizeRefreshRate(refreshRate));
                    obj.put("dpiPercent", normalizeDpiPercent(dpiPercent));
                    obj.put("allowInput", allowInput);
                    boolean validPos = hasCustomPosition
                            && validCustomCoord(customLeft) && validCustomCoord(customTop);
                    obj.put("hasCustomPosition", validPos);
                    obj.put("customLeft", validPos ? customLeft : 0);
                    obj.put("customTop", validPos ? customTop : 0);
                    editor.putString(PREF_HOST_PREFIX + hostKey, obj.toString());
                } catch (JSONException ignored) { }
            }
            editor.apply();
        }
    }

    static final class Status {
        final State state;
        final String requestId;
        final int placement;
        final int appliedWidth;
        final int appliedHeight;
        final int refreshRate;
        final int dpiPercent;
        final int left;
        final int top;
        final int right;
        final int bottom;
        final boolean allowInput;
        final String reason;

        Status(State state, String requestId, int placement, int appliedWidth, int appliedHeight,
               int refreshRate, int dpiPercent, int left, int top, int right, int bottom,
               boolean allowInput, String reason) {
            this.state = state;
            this.requestId = requestId;
            this.placement = placement;
            this.appliedWidth = appliedWidth;
            this.appliedHeight = appliedHeight;
            this.refreshRate = refreshRate;
            this.dpiPercent = dpiPercent;
            this.left = left;
            this.top = top;
            this.right = right;
            this.bottom = bottom;
            this.allowInput = allowInput;
            this.reason = reason;
        }

        boolean hasValidBounds() {
            return right > left && bottom > top
                    && validCustomCoord(left) && validCustomCoord(top);
        }

        static Status fromJson(JSONObject obj) {
            if (obj == null) return null;
            State state = State.fromWire(obj.optString("state", "idle"));
            String reqId = obj.optString("request_id", "");
            int placement = parsePlacement(obj.optString("placement", "right"));
            int appliedW = Math.max(0, obj.optInt("applied_width", 0));
            int appliedH = Math.max(0, obj.optInt("applied_height", 0));
            int hz = Math.max(0, obj.optInt("refresh_rate", 0));
            int dpi = normalizeStatusDpiPercent(obj.optInt("dpi_percent", 0));
            int left = obj.optInt("left", 0);
            int top = obj.optInt("top", 0);
            int right = obj.optInt("right", 0);
            int bottom = obj.optInt("bottom", 0);
            boolean allowInput = obj.optBoolean("allow_input", false);
            String reason = obj.optString("reason", "");
            return new Status(state, reqId, placement, appliedW, appliedH, hz, dpi,
                    left, top, right, bottom, allowInput, reason);
        }
    }

    static boolean validCustomCoord(int coord) {
        return coord >= MIN_CUSTOM_COORD && coord <= MAX_CUSTOM_COORD;
    }

    static int normalizeDpiPercent(int dpiPercent) {
        if (dpiPercent <= 0) return 0;
        int best = DPI_SCALES[1];
        int bestDiff = Math.abs(dpiPercent - best);
        for (int i = 2; i < DPI_SCALES.length; i++) {
            int candidate = DPI_SCALES[i];
            int diff = Math.abs(dpiPercent - candidate);
            if (diff < bestDiff) {
                best = candidate;
                bestDiff = diff;
            }
        }
        return best;
    }

    static int normalizeStatusDpiPercent(int dpiPercent) {
        if (dpiPercent >= MIN_DPI_PERCENT && dpiPercent <= MAX_DPI_PERCENT) {
            return dpiPercent;
        }
        return 0;
    }

    static String dpiScaleShortLabel(int dpiPercent) {
        return dpiPercent <= 0 ? bi("自动", "Auto") : (dpiPercent + "%");
    }

    static int[] parseCustomResolution(String widthText, String heightText) {
        if (widthText == null || heightText == null) return null;
        String wTrim = widthText.trim();
        String hTrim = heightText.trim();
        if (wTrim.isEmpty() || hTrim.isEmpty()) return null;
        int w;
        int h;
        try {
            w = Integer.parseInt(wTrim);
            h = Integer.parseInt(hTrim);
        } catch (NumberFormatException ignored) {
            return null;
        }
        if (w < MIN_WIDTH || w > MAX_WIDTH || h < MIN_HEIGHT || h > MAX_HEIGHT) {
            return null;
        }
        return new int[]{w & ~1, h & ~1};
    }

    private static int matchPresetForDimensions(int width, int height, int preferredPreset, Context context) {
        if (preferredPreset == PRESET_AUTO && context != null) {
            int[] auto = computeAutoLandscapeResolution(context);
            if (width == auto[0] && height == auto[1]) return PRESET_AUTO;
        }
        if (width == 1920 && height == 1080) return PRESET_1080P;
        if (width == 2560 && height == 1440) return PRESET_1440P;
        if (width == 2560 && height == 1600) return PRESET_1600P;
        if (context != null) {
            int[] auto = computeAutoLandscapeResolution(context);
            if (width == auto[0] && height == auto[1]) return PRESET_AUTO;
        }
        return -1;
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
        if (config.useCustomResolution || config.resolutionPreset == PRESET_CUSTOM) {
            int[] norm = normalizeResolution(config.width, config.height);
            config.width = norm[0];
            config.height = norm[1];
            return;
        }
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
        if (context == null) {
            return new int[]{DEFAULT_WIDTH, DEFAULT_HEIGHT};
        }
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

    private static EditText createDimensionInput(Activity activity, MobileUi ui, String hint, int initialValue) {
        EditText input = new EditText(activity);
        input.setHint(hint);
        input.setInputType(InputType.TYPE_CLASS_NUMBER);
        input.setSingleLine(true);
        input.setGravity(Gravity.CENTER);
        input.setTextSize(14);
        input.setTextColor(ui.ink);
        input.setHintTextColor(ui.secondary);
        input.setBackground(ui.fieldBackground());
        input.setPadding(ui.dp(10), ui.dp(8), ui.dp(10), ui.dp(8));
        input.setFilters(new InputFilter[]{new InputFilter.LengthFilter(4)});
        input.setText(String.valueOf(initialValue));
        return input;
    }

    static AlertDialog showConfigDialog(
            Activity activity, MobileUi ui, SharedPreferences prefs,
            String deviceName, Consumer<Config> onConfirm) {
        return showConfigDialog(activity, ui, prefs, null, deviceName, onConfirm);
    }

    static AlertDialog showConfigDialog(
            Activity activity, MobileUi ui, SharedPreferences prefs,
            String hostKey, String deviceName, Consumer<Config> onConfirm) {
        int[] auto = computeAutoLandscapeResolution(activity);
        Config draft = Config.load(prefs, activity, hostKey);

        LinearLayout content = ui.column();
        content.setPadding(ui.dp(20), ui.dp(12), ui.dp(20), ui.dp(12));

        TextView placementTitle = ui.text(bi("相对主机位置", "Position Relative to Host"), 14, true);
        content.addView(placementTitle);
        ui.gap(content, 6);

        // Custom staggered-position status banner (shown when this host has saved coordinates).
        LinearLayout customPosBanner = ui.column();
        customPosBanner.setPadding(ui.dp(12), ui.dp(8), ui.dp(12), ui.dp(8));
        GradientDrawable bannerBg = ui.background(ui.accentSurface, 10);
        bannerBg.setStroke(Math.max(1, ui.dp(0.5f)), ui.line);
        customPosBanner.setBackground(bannerBg);

        TextView customPosText = ui.text("", 12, false);
        customPosText.setTextColor(ui.ink);
        customPosBanner.addView(customPosText);

        TextView resetPosBtn = ui.text(
                bi("重置为按方位自动贴边", "Reset to edge alignment"), 12, true);
        resetPosBtn.setTextColor(ui.blue);
        resetPosBtn.setPadding(0, ui.dp(6), ui.dp(8), ui.dp(2));
        resetPosBtn.setClickable(true);
        resetPosBtn.setFocusable(true);
        customPosBanner.addView(resetPosBtn);

        Consumer<String> clearCustomPosWithNotice = notice -> {
            if (!draft.hasCustomPosition) return;
            draft.clearCustomPosition();
            customPosText.setText(notice);
            customPosText.setTextColor(ui.secondary);
            resetPosBtn.setVisibility(View.GONE);
            customPosBanner.setVisibility(View.VISIBLE);
        };

        if (draft.hasCustomPosition) {
            customPosText.setText(biFormat(
                    "已记住上次自定义错位位置：({0}, {1})，本次连接将自动复现。",
                    "Saved custom layout position: ({0}, {1}). Will restore on connect.",
                    draft.customLeft, draft.customTop));
            resetPosBtn.setVisibility(View.VISIBLE);
            customPosBanner.setVisibility(View.VISIBLE);
        } else {
            customPosBanner.setVisibility(View.GONE);
        }
        resetPosBtn.setOnClickListener(v -> clearCustomPosWithNotice.accept(
                bi("已重置，本次连接将按所选方位自动贴边摆放。",
                        "Reset. Will align automatically to the selected edge.")));

        SegmentedControl placementSeg = new SegmentedControl(
                ui, placementLabels(), draft.placement, true,
                idx -> {
                    if (draft.placement != idx) {
                        draft.placement = idx;
                        clearCustomPosWithNotice.accept(bi(
                                "已更改方位，将按新方位重新自动摆放。",
                                "Position changed. Will re-align automatically to the new edge."));
                    }
                });
        content.addView(placementSeg);
        ui.gap(content, 6);
        content.addView(customPosBanner);

        ui.gap(content, 14);
        TextView resTitle = ui.text(L10n.tr("分辨率"), 14, true);
        content.addView(resTitle);
        ui.gap(content, 6);
        String[] resLabels = new String[]{
                bi("匹配本机", "Auto"),
                "1080p",
                "1440p",
                "1600p",
                bi("自定义", "Custom")
        };

        LinearLayout customResRow = ui.row();
        EditText widthInput = createDimensionInput(
                activity, ui, bi("宽 320-4096", "W 320-4096"), draft.width);
        EditText heightInput = createDimensionInput(
                activity, ui, bi("高 240-4096", "H 240-4096"), draft.height);
        TextView timesLabel = ui.text(" × ", 15, true);
        timesLabel.setTextColor(ui.secondary);
        timesLabel.setPadding(ui.dp(6), 0, ui.dp(6), 0);
        customResRow.addView(widthInput, new LinearLayout.LayoutParams(0, ui.dp(44), 1f));
        customResRow.addView(timesLabel, new LinearLayout.LayoutParams(-2, -2));
        customResRow.addView(heightInput, new LinearLayout.LayoutParams(0, ui.dp(44), 1f));

        TextView resDetail = ui.text("", 12, false);
        resDetail.setTextColor(ui.secondary);

        final boolean[] suppressInputWatcher = {false};
        Runnable syncResDetail = () -> {
            if (draft.useCustomResolution) {
                customResRow.setVisibility(View.VISIBLE);
                int[] parsed = parseCustomResolution(
                        widthInput.getText().toString(), heightInput.getText().toString());
                if (parsed == null) {
                    resDetail.setTextColor(ui.red);
                    resDetail.setText(bi(
                            "请输入合法分辨率：宽 320–4096，高 240–4096（奇数自动对齐偶数）。",
                            "Enter valid resolution: width 320–4096, height 240–4096 (odd rounds down to even)."));
                } else {
                    resDetail.setTextColor(ui.secondary);
                    draft.width = parsed[0];
                    draft.height = parsed[1];
                    resDetail.setText(biFormat(
                            "将应用：{0} × {1}（范围 320–4096 × 240–4096）",
                            "Will apply: {0} × {1} (range 320–4096 × 240–4096)",
                            parsed[0], parsed[1]));
                }
            } else {
                customResRow.setVisibility(View.GONE);
                applyPresetDimensions(draft, auto[0], auto[1]);
                resDetail.setTextColor(ui.secondary);
                String suffix = draft.resolutionPreset == PRESET_AUTO
                        ? bi("（自动匹配本机横屏）", " (auto-matched landscape)")
                        : "";
                resDetail.setText(draft.width + " × " + draft.height + suffix);
            }
        };

        TextWatcher dimensionWatcher = new TextWatcher() {
            @Override public void beforeTextChanged(CharSequence s, int start, int count, int after) {}
            @Override public void onTextChanged(CharSequence s, int start, int before, int count) {}
            @Override public void afterTextChanged(Editable s) {
                if (suppressInputWatcher[0] || !draft.useCustomResolution) return;
                clearCustomPosWithNotice.accept(bi(
                        "已修改分辨率，将按新尺寸重新自动摆放。",
                        "Resolution changed. Will re-align automatically."));
                syncResDetail.run();
            }
        };
        widthInput.addTextChangedListener(dimensionWatcher);
        heightInput.addTextChangedListener(dimensionWatcher);

        int initialResSelection = draft.useCustomResolution ? PRESET_CUSTOM : draft.resolutionPreset;
        SegmentedControl resSeg = new SegmentedControl(
                ui, resLabels, initialResSelection, true,
                idx -> {
                    boolean nextCustom = (idx == PRESET_CUSTOM);
                    int prevW = draft.width;
                    int prevH = draft.height;
                    boolean prevCustom = draft.useCustomResolution;
                    int prevPreset = draft.resolutionPreset;
                    draft.resolutionPreset = idx;
                    draft.useCustomResolution = nextCustom;
                    if (nextCustom) {
                        suppressInputWatcher[0] = true;
                        widthInput.setText(String.valueOf(draft.width));
                        heightInput.setText(String.valueOf(draft.height));
                        suppressInputWatcher[0] = false;
                    } else {
                        applyPresetDimensions(draft, auto[0], auto[1]);
                    }
                    if (prevCustom != nextCustom || prevPreset != idx
                            || prevW != draft.width || prevH != draft.height) {
                        clearCustomPosWithNotice.accept(bi(
                                "已更改分辨率，将按新尺寸重新自动摆放。",
                                "Resolution changed. Will re-align automatically."));
                    }
                    syncResDetail.run();
                });
        content.addView(resSeg);
        ui.gap(content, 8);
        content.addView(customResRow);
        ui.gap(content, 5);
        content.addView(resDetail);
        syncResDetail.run();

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
        TextView dpiTitle = ui.text(bi("缩放比例（DPI）", "Display Scale (DPI)"), 14, true);
        content.addView(dpiTitle);
        ui.gap(content, 6);

        final TextView[] dpiButtons = new TextView[DPI_SCALES.length];
        Runnable refreshDpiButtons = () -> {
            int currentDpi = normalizeDpiPercent(draft.dpiPercent);
            for (int i = 0; i < DPI_SCALES.length; i++) {
                TextView btn = dpiButtons[i];
                if (btn == null) continue;
                boolean selected = (DPI_SCALES[i] == currentDpi);
                btn.setBackground(ui.background(selected ? ui.primaryFill : ui.control, 10));
                btn.setTextColor(selected ? Color.WHITE : ui.ink);
                btn.setTypeface(null, selected ? Typeface.BOLD : Typeface.NORMAL);
                btn.setSelected(selected);
            }
        };

        LinearLayout dpiRow1 = ui.row();
        LinearLayout dpiRow2 = ui.row();
        for (int i = 0; i < DPI_SCALES.length; i++) {
            final int scale = DPI_SCALES[i];
            TextView btn = new TextView(activity);
            btn.setText(dpiScaleShortLabel(scale));
            btn.setTextSize(12);
            btn.setSingleLine(true);
            btn.setAutoSizeTextTypeUniformWithConfiguration(9, 12, 1, TypedValue.COMPLEX_UNIT_SP);
            btn.setGravity(Gravity.CENTER);
            btn.setMinHeight(ui.dp(34));
            btn.setPadding(ui.dp(4), ui.dp(6), ui.dp(4), ui.dp(6));
            btn.setClickable(true);
            btn.setFocusable(true);
            btn.setOnClickListener(v -> {
                draft.dpiPercent = scale;
                refreshDpiButtons.run();
            });
            dpiButtons[i] = btn;

            LinearLayout targetRow = i < 5 ? dpiRow1 : dpiRow2;
            LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(0, ui.dp(34), 1f);
            if ((i % 5) != 0) lp.setMarginStart(ui.dp(6));
            targetRow.addView(btn, lp);
        }
        // Keep second row (4 items) column-aligned with first row (5 items).
        LinearLayout.LayoutParams spacerLp = new LinearLayout.LayoutParams(0, ui.dp(34), 1f);
        spacerLp.setMarginStart(ui.dp(6));
        dpiRow2.addView(new View(activity), spacerLp);

        content.addView(dpiRow1);
        ui.gap(content, 6);
        content.addView(dpiRow2);
        refreshDpiButtons.run();

        ui.gap(content, 5);
        TextView dpiHint = ui.text(
                bi("选择「自动」使用 Windows 推荐缩放；宿主机将吸附至最接近的支持档位。",
                        "Auto uses Windows recommended scale; host snaps to the nearest supported value."),
                12, false);
        dpiHint.setTextColor(ui.secondary);
        content.addView(dpiHint);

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
                .setPositiveButton(bi("连接拓展屏", "Connect"), null)
                .create();
        dialog.show();
        Window window = dialog.getWindow();
        if (window != null) {
            window.clearFlags(WindowManager.LayoutParams.FLAG_NOT_FOCUSABLE
                    | WindowManager.LayoutParams.FLAG_ALT_FOCUSABLE_IM);
        }
        Button positive = dialog.getButton(AlertDialog.BUTTON_POSITIVE);
        if (positive != null) {
            positive.setOnClickListener(v -> {
                if (draft.useCustomResolution) {
                    int[] parsed = parseCustomResolution(
                            widthInput.getText().toString(), heightInput.getText().toString());
                    if (parsed == null) {
                        resDetail.setTextColor(ui.red);
                        resDetail.setText(bi(
                                "请输入合法分辨率：宽 320–4096，高 240–4096（奇数自动对齐偶数）。",
                                "Enter valid resolution: width 320–4096, height 240–4096 (odd rounds down to even)."));
                        return;
                    }
                    draft.width = parsed[0];
                    draft.height = parsed[1];
                } else {
                    applyPresetDimensions(draft, auto[0], auto[1]);
                }
                draft.dpiPercent = normalizeDpiPercent(draft.dpiPercent);
                draft.refreshRate = normalizeRefreshRate(draft.refreshRate);
                draft.save(prefs, hostKey);
                dialog.dismiss();
                onConfirm.accept(draft.copy());
            });
        }
        return dialog;
    }

    private RemoteExtendedDisplay() {}
}
