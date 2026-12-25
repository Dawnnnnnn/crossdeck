package cn.crossdesk.mobile;

import android.app.AlertDialog;
import android.content.ClipData;
import android.content.ClipboardManager;
import android.content.Context;
import android.content.SharedPreferences;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.Paint;
import android.graphics.drawable.GradientDrawable;
import android.util.Base64;
import android.view.Gravity;
import android.view.HapticFeedbackConstants;
import android.view.MotionEvent;
import android.view.View;
import android.view.ViewConfiguration;
import android.widget.Button;
import android.widget.CheckBox;
import android.widget.EditText;
import android.widget.FrameLayout;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.SeekBar;
import android.widget.Spinner;
import android.widget.ArrayAdapter;
import android.widget.TextView;
import android.widget.Toast;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.HashMap;
import java.util.List;
import java.util.Locale;
import java.util.Map;
import java.util.function.BooleanSupplier;
import org.json.JSONArray;
import org.json.JSONException;
import org.json.JSONObject;

final class GamePadView extends FrameLayout {
    private static final int STICK = 1, LOOK = 2;
    private static final float TAP_SLOP_DP = 6;
    private static final String[] ARROWS = {"↑", "←", "↓", "→"};
    private static final String PREF_OPACITY = "overlay_opacity";
    private static final String PREF_LOOK_SENS = "look_sensitivity";
    private static final String PREF_XBOX_MODE = "xbox_virtual_mode";
    private static final String PREF_COMBOS = "combos_v1";
    private static final String PREF_PRESETS_SEEDED = "presets_seeded_v1";
    private static final String SHARE_PREFIX = "CDGP1:";
    private static final int DEFAULT_OPACITY = 60;
    private static final float DEFAULT_LOOK_SENS = 2.0f;

    // Virtual Xbox button bitmasks matching gamepad_wire.h / PhysicalGamepadBridge.
    private static final int XBOX_DPAD_UP = 1 << 0;
    private static final int XBOX_DPAD_DOWN = 1 << 1;
    private static final int XBOX_DPAD_LEFT = 1 << 2;
    private static final int XBOX_DPAD_RIGHT = 1 << 3;
    private static final int XBOX_START = 1 << 4;
    private static final int XBOX_BACK = 1 << 5;
    private static final int XBOX_LB = 1 << 8;
    private static final int XBOX_RB = 1 << 9;
    private static final int XBOX_A = 1 << 12;
    private static final int XBOX_B = 1 << 13;
    private static final int XBOX_X = 1 << 14;
    private static final int XBOX_Y = 1 << 15;

    private final java.util.LinkedHashMap<Integer, String> keys = new java.util.LinkedHashMap<>();
    private NativeSession session;
    void setSession(NativeSession next) {
        if (next != null && next != session) {
            release();
            session = next;
        }
    }
    private final RemoteVideoView video;
    private final BooleanSupplier inputEnabled;
    private final Runnable editingChanged;
    private final SharedPreferences prefs;
    private final float density;
    private final Pad pad;
    private final LinearLayout tools;
    private final Button profiles;
    private final LinearLayout selectionBar;
    private final TextView selectionLabel, selectionSizeValue;
    private final SeekBar selectionSizeSeek;
    private final Button selectionComboBtn;
    private boolean updatingSelectionSeek;

    private final List<Control> controls = new ArrayList<>();
    private final List<String> names = new ArrayList<>();
    private final Map<String, ComboBinding> combos = new HashMap<>();
    private int active, directions, minSize = 50, maxSize = 300, selectedId;
    private int overlayOpacity = DEFAULT_OPACITY;
    private float lookSensitivity = DEFAULT_LOOK_SENS;
    private boolean xboxMode;
    private int xboxSeq;
    private boolean xboxConnectedSent;
    private boolean editing, canCopy;

    private static final class ComboBinding {
        final String label;
        final int mainKey;
        final int[] modifiers;
        ComboBinding(String label, int mainKey, int[] modifiers) {
            this.label = label;
            this.mainKey = mainKey;
            this.modifiers = modifiers;
        }
    }

    private static final class Control {
        final int id, key, size;
        final float radius;
        final float x, y;
        Control(JSONObject data) throws JSONException {
            id = data.getInt("id");
            key = data.getInt("key");
            size = data.getInt("size");
            radius = (float) data.getDouble("radius");
            x = (float) data.getDouble("x");
            y = (float) data.getDouble("y");
        }
    }

    private static final class XboxControl {
        final int id;
        final String label;
        final int bit; // button bitmask, 0 for stick/trigger
        final boolean leftStick, rightStick, leftTrigger, rightTrigger;
        final float nx, ny, radiusDp;
        final int accentColor;
        XboxControl(int id, String label, int bit, boolean leftStick, boolean rightStick,
                    boolean leftTrigger, boolean rightTrigger, float nx, float ny, float radiusDp, int accentColor) {
            this.id = id;
            this.label = label;
            this.bit = bit;
            this.leftStick = leftStick;
            this.rightStick = rightStick;
            this.leftTrigger = leftTrigger;
            this.rightTrigger = rightTrigger;
            this.nx = nx;
            this.ny = ny;
            this.radiusDp = radiusDp;
            this.accentColor = accentColor;
        }
    }

    private static final XboxControl[] XBOX_CONTROLS = {
            new XboxControl(1001, "L", 0, true, false, false, false, 0.14f, 0.68f, 54f, 0),
            new XboxControl(1002, "R", 0, false, true, false, false, 0.72f, 0.72f, 48f, 0),
            new XboxControl(1003, "↑", XBOX_DPAD_UP, false, false, false, false, 0.28f, 0.71f, 20f, 0),
            new XboxControl(1004, "↓", XBOX_DPAD_DOWN, false, false, false, false, 0.28f, 0.87f, 20f, 0),
            new XboxControl(1005, "←", XBOX_DPAD_LEFT, false, false, false, false, 0.22f, 0.79f, 20f, 0),
            new XboxControl(1006, "→", XBOX_DPAD_RIGHT, false, false, false, false, 0.34f, 0.79f, 20f, 0),
            new XboxControl(1007, "A", XBOX_A, false, false, false, false, 0.87f, 0.74f, 24f, 0xFF28A745),
            new XboxControl(1008, "B", XBOX_B, false, false, false, false, 0.94f, 0.60f, 24f, 0xFFD93025),
            new XboxControl(1009, "X", XBOX_X, false, false, false, false, 0.80f, 0.60f, 24f, 0xFF2E7ADB),
            new XboxControl(1010, "Y", XBOX_Y, false, false, false, false, 0.87f, 0.46f, 24f, 0xFFE6A100),
            new XboxControl(1011, "LB", XBOX_LB, false, false, false, false, 0.10f, 0.28f, 24f, 0),
            new XboxControl(1012, "LT", 0, false, false, true, false, 0.18f, 0.20f, 24f, 0),
            new XboxControl(1013, "RB", XBOX_RB, false, false, false, false, 0.90f, 0.28f, 24f, 0),
            new XboxControl(1014, "RT", 0, false, false, false, true, 0.82f, 0.20f, 24f, 0),
            new XboxControl(1015, "View", XBOX_BACK, false, false, false, false, 0.44f, 0.14f, 20f, 0),
            new XboxControl(1016, "Menu", XBOX_START, false, false, false, false, 0.56f, 0.14f, 20f, 0),
    };

    GamePadView(Context context, NativeSession session, RemoteVideoView video, BooleanSupplier inputEnabled,
                Runnable editingChanged) {
        super(context);
        this.session = session;
        this.video = video;
        this.inputEnabled = inputEnabled;
        this.editingChanged = editingChanged;
        density = getResources().getDisplayMetrics().density;
        prefs = context.getSharedPreferences("game_controls", Context.MODE_PRIVATE);
        overlayOpacity = Math.max(20, Math.min(100, prefs.getInt(PREF_OPACITY, DEFAULT_OPACITY)));
        lookSensitivity = Math.max(0.5f, Math.min(4.0f, prefs.getFloat(PREF_LOOK_SENS, DEFAULT_LOOK_SENS)));
        xboxMode = prefs.getBoolean(PREF_XBOX_MODE, false);
        loadCombos();
        seedDefaultPresetsIfNeeded();

        pad = new Pad(context);
        addView(pad, new LayoutParams(-1, -1));

        tools = new LinearLayout(context);
        tools.setLayoutDirection(LAYOUT_DIRECTION_LTR);
        tool("✓", () -> setEditing(false)).setContentDescription(L10n.tr("完成"));
        profiles = tool("", this::chooseProfile);
        profiles.setMaxWidth(dp(150));
        tool("+", () -> {
            if (xboxMode) {
                Toast.makeText(getContext(), L10n.tr("标准 Xbox 手柄布局固定，可切换键鼠方案自定义按键"), Toast.LENGTH_SHORT).show();
                return;
            }
            keyDialog("add", 0).show();
        }).setContentDescription(L10n.tr("添加控件"));
        tool("⚙", this::showOverlaySettingsDialog).setContentDescription(L10n.tr("外观与分享"));
        tool("⇅", this::moveTools).setContentDescription(L10n.tr("上下切换编辑栏"));
        LayoutParams pos = new LayoutParams(-2, dp(42), Gravity.TOP | Gravity.LEFT);
        pos.setMargins(dp(12), dp(12), dp(12), dp(12));
        addView(tools, pos);

        // Live bottom selection bar (replaces numeric EditText resize popup).
        selectionBar = new LinearLayout(context);
        selectionBar.setOrientation(LinearLayout.VERTICAL);
        GradientDrawable barBg = new GradientDrawable();
        barBg.setColor(0xE622252B);
        barBg.setCornerRadius(dp(14));
        barBg.setStroke(dp(1), 0xFF454B57);
        selectionBar.setBackground(barBg);
        selectionBar.setPadding(dp(12), dp(8), dp(12), dp(8));

        LinearLayout selTop = new LinearLayout(context);
        selTop.setGravity(Gravity.CENTER_VERTICAL);
        selectionLabel = new TextView(context);
        selectionLabel.setTextColor(Color.WHITE);
        selectionLabel.setTextSize(13);
        selectionLabel.setTypeface(null, android.graphics.Typeface.BOLD);
        selTop.addView(selectionLabel, new LinearLayout.LayoutParams(0, -2, 1));

        Button rebindBtn = miniBarButton(L10n.tr("改键"), () -> {
            Control c = pad.selectedControl();
            if (c != null) editControlKeyOnly(c);
        });
        selTop.addView(rebindBtn);
        selectionComboBtn = miniBarButton(L10n.tr("组合键"), () -> {
            Control c = pad.selectedControl();
            if (c != null && c.id != STICK) showComboDialog(c);
        });
        selTop.addView(selectionComboBtn);
        Button delBtn = miniBarButton(L10n.tr("删除"), () -> {
            Control c = pad.selectedControl();
            if (c != null) {
                removeCombo(currentProfileName(), c.id);
                change("remove", c.id, 0);
            }
        });
        delBtn.setTextColor(0xFFFF9799);
        selTop.addView(delBtn);
        selectionBar.addView(selTop, new LinearLayout.LayoutParams(-1, -2));

        LinearLayout sizeRow = new LinearLayout(context);
        sizeRow.setGravity(Gravity.CENTER_VERTICAL);
        TextView sizeTitle = new TextView(context);
        sizeTitle.setText(L10n.tr("大小"));
        sizeTitle.setTextColor(0xFFB2B5BD);
        sizeTitle.setTextSize(12);
        sizeRow.addView(sizeTitle);
        selectionSizeSeek = new SeekBar(context);
        selectionSizeSeek.setMax(maxSize - minSize);
        selectionSizeSeek.setOnSeekBarChangeListener(new SeekBar.OnSeekBarChangeListener() {
            @Override public void onProgressChanged(SeekBar seekBar, int progress, boolean fromUser) {
                int val = minSize + progress;
                selectionSizeValue.setText(val + "%");
                if (fromUser && selectedId != 0) {
                    pad.pinchSize = val;
                    pad.invalidate();
                }
            }
            @Override public void onStartTrackingTouch(SeekBar seekBar) {}
            @Override public void onStopTrackingTouch(SeekBar seekBar) {
                if (updatingSelectionSeek || selectedId == 0) return;
                int val = minSize + seekBar.getProgress();
                pad.pinchSize = 0;
                apply("resize", selectedId, 0, "", 0, 0, val);
            }
        });
        LinearLayout.LayoutParams seekLp = new LinearLayout.LayoutParams(0, -2, 1);
        seekLp.setMargins(dp(8), 0, dp(8), 0);
        sizeRow.addView(selectionSizeSeek, seekLp);
        selectionSizeValue = new TextView(context);
        selectionSizeValue.setTextColor(0xFFFFD341);
        selectionSizeValue.setTextSize(12);
        selectionSizeValue.setMinWidth(dp(42));
        selectionSizeValue.setGravity(Gravity.END);
        sizeRow.addView(selectionSizeValue);
        LinearLayout.LayoutParams sizeRowLp = new LinearLayout.LayoutParams(-1, -2);
        sizeRowLp.topMargin = dp(4);
        selectionBar.addView(sizeRow, sizeRowLp);

        LayoutParams selPos = new LayoutParams(dp(340), -2, Gravity.BOTTOM | Gravity.CENTER_HORIZONTAL);
        selPos.setMargins(dp(12), dp(8), dp(12), dp(12));
        selectionBar.setVisibility(GONE);
        addView(selectionBar, selPos);
        updateTools();
    }

    private Button miniBarButton(String label, Runnable action) {
        Button b = new Button(getContext());
        b.setText(label);
        b.setTextColor(0xFF82ADFF);
        b.setTextSize(12);
        b.setAllCaps(false);
        b.setBackgroundColor(Color.TRANSPARENT);
        b.setMinWidth(0);
        b.setMinimumWidth(0);
        b.setMinHeight(dp(32));
        b.setMinimumHeight(dp(32));
        b.setPadding(dp(8), 0, dp(8), 0);
        b.setOnClickListener(v -> {
            v.performHapticFeedback(HapticFeedbackConstants.VIRTUAL_KEY);
            action.run();
        });
        return b;
    }

    private int dp(float value) { return Math.round(value * density); }

    private Button tool(String text, Runnable action) {
        Button b = new Button(getContext());
        b.setText(text);
        b.setTextColor(Color.WHITE);
        b.setBackgroundColor(0xb0404448);
        b.setMinWidth(dp(40));
        b.setMinimumWidth(dp(40));
        b.setPadding(dp(8), 0, dp(8), 0);
        b.setAllCaps(false);
        b.setSingleLine();
        b.setEllipsize(android.text.TextUtils.TruncateAt.END);
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(-2, -1);
        lp.rightMargin = dp(4);
        tools.addView(b, lp);
        b.setOnClickListener(v -> {
            v.performHapticFeedback(HapticFeedbackConstants.VIRTUAL_KEY);
            action.run();
        });
        return b;
    }

    private void moveTools() {
        LayoutParams pos = (LayoutParams) tools.getLayoutParams();
        boolean atTop = (pos.gravity & Gravity.VERTICAL_GRAVITY_MASK) == Gravity.TOP;
        pos.gravity = Gravity.LEFT | (atTop ? Gravity.BOTTOM : Gravity.TOP);
        tools.setLayoutParams(pos);
    }

    private String currentProfileName() {
        if (xboxMode) return L10n.tr("标准 Xbox 虚拟手柄");
        return names.isEmpty() || active < 0 || active >= names.size() ? "" : names.get(active);
    }

    private void updateTools() {
        tools.setVisibility(editing ? VISIBLE : GONE);
        String label = currentProfileName();
        profiles.setText(label.isEmpty() ? "" : label + " ▾");
        updateSelectionBar();
    }

    private void updateSelectionBar() {
        Control sel = editing && !xboxMode ? pad.selectedControl() : null;
        if (sel == null) {
            selectionBar.setVisibility(GONE);
            return;
        }
        selectionBar.setVisibility(VISIBLE);
        String label = sel.id == STICK ? L10n.tr("方向摇杆") : controlLabel(sel);
        selectionLabel.setText(label);
        selectionComboBtn.setVisibility(sel.id == STICK ? GONE : VISIBLE);
        int range = Math.max(1, maxSize - minSize);
        selectionSizeSeek.setMax(range);
        int current = pad.pinchSize > 0 ? pad.pinchSize : sel.size;
        updatingSelectionSeek = true;
        selectionSizeSeek.setProgress(Math.max(0, Math.min(range, current - minSize)));
        selectionSizeValue.setText(current + "%");
        updatingSelectionSeek = false;
    }

    boolean isEditing() { return editing; }

    void setEditing(boolean value) {
        if (editing == value) return;
        release();
        editing = value;
        editingChanged.run();
        selectedId = 0;
        updateTools();
        pad.invalidate();
        if (value) {
            String hint = xboxMode ? "可点击方案切换 FPS / MMO / Xbox 预设，或点 ⚙ 调透明度与灵敏度"
                    : controls.isEmpty() ? "点 + 添加控件，或点方案切换内置游戏预设" : "轻点选中并用底部滑块调大小，拖动调整位置";
            Toast.makeText(getContext(), L10n.tr(hint), Toast.LENGTH_SHORT).show();
        }
    }

    boolean toggleGameMouse() {
        return !editing && inputEnabled.getAsBoolean() && video.toggleGameMouse();
    }

    // Seed FPS & MMO built-in presets into layouts_v1 on first launch (never overwrites user edits).
    private void seedDefaultPresetsIfNeeded() {
        if (prefs.getBoolean(PREF_PRESETS_SEEDED, false)) return;
        String saved = prefs.getString("layouts_v1", "");
        if (!saved.isEmpty()) {
            prefs.edit().putBoolean(PREF_PRESETS_SEEDED, true).apply();
            return;
        }
        try {
            JSONArray profilesArr = new JSONArray();
            profilesArr.put(buildFpsPresetJson());
            profilesArr.put(buildMmoPresetJson());
            JSONObject blank = new JSONObject();
            blank.put("name", L10n.tr("空白布局"));
            blank.put("dirs", new JSONArray(Arrays.asList(87, 65, 83, 68)));
            blank.put("has_stick", false);
            blank.put("stick", new JSONArray(Arrays.asList(-1, -1)));
            blank.put("buttons", new JSONArray());
            profilesArr.put(blank);

            JSONObject library = new JSONObject();
            library.put("active", 0);
            library.put("profiles", profilesArr);
            prefs.edit()
                    .putString("layouts_v1", library.toString())
                    .putBoolean(PREF_PRESETS_SEEDED, true)
                    .apply();
        } catch (JSONException ignored) {
        }
    }

    private JSONObject buildFpsPresetJson() throws JSONException {
        JSONObject p = new JSONObject();
        p.put("name", L10n.tr("通用 FPS 键鼠"));
        p.put("dirs", new JSONArray(Arrays.asList(87, 65, 83, 68)));
        p.put("has_stick", true);
        p.put("stick", new JSONArray(Arrays.asList(110, 790, 105, true)));
        JSONArray buttons = new JSONArray();
        buttons.put(new JSONArray(Arrays.asList(-1, 885, 760, 120, true)));  // LMB Fire
        buttons.put(new JSONArray(Arrays.asList(-2, 920, 480, 105, true)));  // RMB Aim
        buttons.put(new JSONArray(Arrays.asList(32, 770, 845, 100, true)));  // Space Jump
        buttons.put(new JSONArray(Arrays.asList(82, 755, 620, 95, true)));   // R Reload
        buttons.put(new JSONArray(Arrays.asList(70, 825, 360, 90, true)));   // F Interact
        buttons.put(new JSONArray(Arrays.asList(16, 110, 480, 95, true)));   // Shift Sprint
        buttons.put(new JSONArray(Arrays.asList(17, 665, 845, 90, true)));   // Ctrl Crouch
        buttons.put(new JSONArray(Arrays.asList(9, 240, 220, 85, true)));    // Tab Bag
        p.put("buttons", buttons);
        return p;
    }

    private JSONObject buildMmoPresetJson() throws JSONException {
        JSONObject p = new JSONObject();
        p.put("name", L10n.tr("MMO 技能栏"));
        p.put("dirs", new JSONArray(Arrays.asList(87, 65, 83, 68)));
        p.put("has_stick", true);
        p.put("stick", new JSONArray(Arrays.asList(115, 780, 105, true)));
        JSONArray buttons = new JSONArray();
        buttons.put(new JSONArray(Arrays.asList(49, 640, 855, 95, true)));   // 1
        buttons.put(new JSONArray(Arrays.asList(50, 735, 855, 95, true)));   // 2
        buttons.put(new JSONArray(Arrays.asList(51, 830, 855, 95, true)));   // 3
        buttons.put(new JSONArray(Arrays.asList(52, 685, 675, 95, true)));   // 4
        buttons.put(new JSONArray(Arrays.asList(53, 780, 675, 95, true)));   // 5
        buttons.put(new JSONArray(Arrays.asList(54, 875, 675, 95, true)));   // 6
        buttons.put(new JSONArray(Arrays.asList(32, 925, 840, 105, true)));  // Space
        buttons.put(new JSONArray(Arrays.asList(70, 915, 480, 90, true)));   // F
        buttons.put(new JSONArray(Arrays.asList(77, 130, 230, 85, true)));   // M Map
        buttons.put(new JSONArray(Arrays.asList(66, 240, 230, 85, true)));   // B Bag
        p.put("buttons", buttons);
        return p;
    }

    private void applyBuiltInPreset(int presetKind) {
        if (presetKind == 0) {
            release();
            xboxMode = true;
            prefs.edit().putBoolean(PREF_XBOX_MODE, true).apply();
            selectedId = 0;
            updateTools();
            pad.invalidate();
            Toast.makeText(getContext(), L10n.tr("已切换至标准 Xbox 虚拟手柄"), Toast.LENGTH_SHORT).show();
            return;
        }
        xboxMode = false;
        prefs.edit().putBoolean(PREF_XBOX_MODE, false).apply();
        try {
            JSONObject preset = presetKind == 1 ? buildFpsPresetJson() : buildMmoPresetJson();
            String presetName = preset.getString("name");
            String saved = prefs.getString("layouts_v1", "");
            JSONObject lib = saved.isEmpty() ? new JSONObject().put("active", 0).put("profiles", new JSONArray()) : new JSONObject(saved);
            JSONArray arr = lib.optJSONArray("profiles");
            if (arr == null) arr = new JSONArray();
            int found = -1;
            for (int i = 0; i < arr.length(); i++) {
                JSONObject item = arr.optJSONObject(i);
                if (item != null && presetName.equals(item.optString("name"))) {
                    found = i;
                    break;
                }
            }
            if (found >= 0) {
                arr.put(found, preset);
                lib.put("active", found);
            } else {
                if (arr.length() >= 12) arr.put(arr.length() - 1, preset);
                else arr.put(preset);
                lib.put("active", arr.length() - 1);
            }
            lib.put("profiles", arr);
            prefs.edit().putString("layouts_v1", lib.toString()).apply();
            selectedId = 0;
            change("", 0, 0);
            Toast.makeText(getContext(), L10n.format("已应用预设：{0}", presetName), Toast.LENGTH_SHORT).show();
        } catch (JSONException ignored) {
        }
    }

    private void loadCombos() {
        combos.clear();
        try {
            JSONObject obj = new JSONObject(prefs.getString(PREF_COMBOS, "{}"));
            JSONArray k = obj.names();
            if (k == null) return;
            for (int i = 0; i < k.length(); i++) {
                String mapKey = k.getString(i);
                JSONObject entry = obj.optJSONObject(mapKey);
                if (entry == null) continue;
                int main = entry.optInt("main", 0);
                JSONArray modsArr = entry.optJSONArray("mods");
                if (main <= 0 || modsArr == null) continue;
                int[] mods = new int[modsArr.length()];
                for (int j = 0; j < mods.length; j++) mods[j] = modsArr.optInt(j);
                combos.put(mapKey, new ComboBinding(entry.optString("label", ""), main, mods));
            }
        } catch (JSONException ignored) {
        }
    }

    private void saveCombos() {
        try {
            JSONObject obj = new JSONObject();
            for (Map.Entry<String, ComboBinding> entry : combos.entrySet()) {
                JSONObject item = new JSONObject();
                item.put("label", entry.getValue().label);
                item.put("main", entry.getValue().mainKey);
                JSONArray mods = new JSONArray();
                for (int m : entry.getValue().modifiers) mods.put(m);
                item.put("mods", mods);
                obj.put(entry.getKey(), item);
            }
            prefs.edit().putString(PREF_COMBOS, obj.toString()).apply();
        } catch (JSONException ignored) {
        }
    }

    private String comboKey(String profileName, int controlId) {
        return profileName + "#" + controlId;
    }

    private ComboBinding comboFor(int controlId) {
        return combos.get(comboKey(currentProfileName(), controlId));
    }

    private void removeCombo(String profileName, int controlId) {
        if (combos.remove(comboKey(profileName, controlId)) != null) saveCombos();
    }

    private String controlLabel(Control c) {
        ComboBinding combo = comboFor(c.id);
        if (combo != null && !combo.label.isEmpty()) return combo.label;
        return keyName(c.key);
    }

    private void showComboDialog(Control c) {
        LinearLayout body = new LinearLayout(getContext());
        body.setOrientation(LinearLayout.VERTICAL);
        body.setPadding(dp(20), dp(12), dp(20), dp(8));

        ComboBinding existing = comboFor(c.id);
        int[] modCodes = {17, 16, 18, 91};
        String[] modLabels = {"Ctrl", "Shift", "Alt", "Win"};
        LinearLayout modRow = new LinearLayout(getContext());
        CheckBox[] modBoxes = new CheckBox[4];
        for (int i = 0; i < 4; i++) {
            CheckBox cb = new CheckBox(getContext());
            cb.setText(modLabels[i]);
            if (existing != null) {
                for (int m : existing.modifiers) if (m == modCodes[i]) cb.setChecked(true);
            }
            modBoxes[i] = cb;
            modRow.addView(cb, new LinearLayout.LayoutParams(0, -2, 1));
        }
        body.addView(modRow);

        List<Integer> keyCodes = new ArrayList<>(keys.keySet());
        List<String> keyLabels = new ArrayList<>();
        for (int code : keyCodes) keyLabels.add(keyName(code));
        Spinner mainSpinner = new Spinner(getContext());
        mainSpinner.setAdapter(new ArrayAdapter<>(getContext(), android.R.layout.simple_spinner_dropdown_item, keyLabels));
        int initialKey = existing != null ? existing.mainKey : (c.key > 0 ? c.key : 32);
        int initialIdx = keyCodes.indexOf(initialKey);
        if (initialIdx >= 0) mainSpinner.setSelection(initialIdx);
        body.addView(mainSpinner);

        ScrollView scroll = new ScrollView(getContext());
        scroll.addView(body);
        AlertDialog.Builder builder = new AlertDialog.Builder(getContext())
                .setTitle(L10n.tr("绑定组合键"))
                .setView(scroll)
                .setNegativeButton(L10n.tr("取消"), null)
                .setPositiveButton(L10n.tr("保存"), (d, w) -> {
                    int idx = mainSpinner.getSelectedItemPosition();
                    if (idx < 0 || idx >= keyCodes.size()) return;
                    int mainKey = keyCodes.get(idx);
                    List<Integer> chosen = new ArrayList<>();
                    StringBuilder label = new StringBuilder();
                    for (int i = 0; i < 4; i++) {
                        if (modBoxes[i].isChecked()) {
                            chosen.add(modCodes[i]);
                            label.append(modLabels[i]).append('+');
                        }
                    }
                    label.append(keyName(mainKey));
                    int[] modsArr = chosen.stream().mapToInt(Integer::intValue).toArray();
                    if (modsArr.length == 0) {
                        removeCombo(currentProfileName(), c.id);
                        change("bind", c.id, mainKey);
                    } else {
                        combos.put(comboKey(currentProfileName(), c.id), new ComboBinding(label.toString(), mainKey, modsArr));
                        saveCombos();
                        updateSelectionBar();
                        pad.invalidate();
                    }
                });
        if (existing != null) {
            builder.setNeutralButton(L10n.tr("清除组合键"), (d, w) -> {
                removeCombo(currentProfileName(), c.id);
                updateSelectionBar();
                pad.invalidate();
            });
        }
        builder.show();
    }

    private void showOverlaySettingsDialog() {
        LinearLayout body = new LinearLayout(getContext());
        body.setOrientation(LinearLayout.VERTICAL);
        body.setPadding(dp(20), dp(14), dp(20), dp(8));

        TextView opLabel = new TextView(getContext());
        opLabel.setText(L10n.format("按键透明度：{0}%", overlayOpacity));
        body.addView(opLabel);
        SeekBar opSeek = new SeekBar(getContext());
        opSeek.setMax(80);
        opSeek.setProgress(overlayOpacity - 20);
        opSeek.setOnSeekBarChangeListener(new SeekBar.OnSeekBarChangeListener() {
            @Override public void onProgressChanged(SeekBar seekBar, int progress, boolean fromUser) {
                overlayOpacity = 20 + progress;
                opLabel.setText(L10n.format("按键透明度：{0}%", overlayOpacity));
                prefs.edit().putInt(PREF_OPACITY, overlayOpacity).apply();
                pad.invalidate();
            }
            @Override public void onStartTrackingTouch(SeekBar seekBar) {}
            @Override public void onStopTrackingTouch(SeekBar seekBar) {}
        });
        body.addView(opSeek);

        TextView sensLabel = new TextView(getContext());
        sensLabel.setPadding(0, dp(12), 0, 0);
        sensLabel.setText(L10n.format("视角灵敏度：{0}x", String.format(Locale.ROOT, "%.1f", lookSensitivity)));
        body.addView(sensLabel);
        SeekBar sensSeek = new SeekBar(getContext());
        sensSeek.setMax(35); // 0.5x .. 4.0x in 0.1x steps
        sensSeek.setProgress(Math.round((lookSensitivity - 0.5f) * 10f));
        sensSeek.setOnSeekBarChangeListener(new SeekBar.OnSeekBarChangeListener() {
            @Override public void onProgressChanged(SeekBar seekBar, int progress, boolean fromUser) {
                lookSensitivity = 0.5f + progress * 0.1f;
                sensLabel.setText(L10n.format("视角灵敏度：{0}x", String.format(Locale.ROOT, "%.1f", lookSensitivity)));
                prefs.edit().putFloat(PREF_LOOK_SENS, lookSensitivity).apply();
            }
            @Override public void onStartTrackingTouch(SeekBar seekBar) {}
            @Override public void onStopTrackingTouch(SeekBar seekBar) {}
        });
        body.addView(sensSeek);

        ScrollView scroll = new ScrollView(getContext());
        scroll.addView(body);
        new AlertDialog.Builder(getContext())
                .setTitle(L10n.tr("游戏按键设置"))
                .setView(scroll)
                .setNeutralButton(L10n.tr("复制分享码"), (d, w) -> exportShareCode())
                .setNegativeButton(L10n.tr("导入分享码"), (d, w) -> showImportShareCodeDialog())
                .setPositiveButton(L10n.tr("完成"), null)
                .show();
    }

    private void exportShareCode() {
        try {
            JSONObject payload = new JSONObject();
            payload.put("v", 1);
            payload.put("xbox", xboxMode);
            payload.put("opacity", overlayOpacity);
            payload.put("look", Math.round(lookSensitivity * 10f) / 10.0);
            if (!xboxMode) {
                String saved = prefs.getString("layouts_v1", "");
                if (!saved.isEmpty()) {
                    JSONObject lib = new JSONObject(saved);
                    JSONArray arr = lib.optJSONArray("profiles");
                    if (arr != null && active >= 0 && active < arr.length()) {
                        payload.put("profile", arr.getJSONObject(active));
                    }
                }
                JSONObject profileCombos = new JSONObject();
                String prefix = currentProfileName() + "#";
                for (Map.Entry<String, ComboBinding> e : combos.entrySet()) {
                    if (e.getKey().startsWith(prefix)) {
                        String idPart = e.getKey().substring(prefix.length());
                        JSONArray mods = new JSONArray();
                        for (int m : e.getValue().modifiers) mods.put(m);
                        profileCombos.put(idPart, new JSONObject()
                                .put("label", e.getValue().label)
                                .put("main", e.getValue().mainKey)
                                .put("mods", mods));
                    }
                }
                if (profileCombos.length() > 0) payload.put("combos", profileCombos);
            }
            String code = SHARE_PREFIX + Base64.encodeToString(
                    payload.toString().getBytes(StandardCharsets.UTF_8), Base64.NO_WRAP);
            ClipboardManager cm = getContext().getSystemService(ClipboardManager.class);
            if (cm != null) cm.setPrimaryClip(ClipData.newPlainText("CrossDeck GameLayout", code));
            Toast.makeText(getContext(), L10n.tr("游戏布局分享码已复制"), Toast.LENGTH_SHORT).show();
        } catch (Exception error) {
            Toast.makeText(getContext(), L10n.tr("复制失败，请重试"), Toast.LENGTH_SHORT).show();
        }
    }

    private void showImportShareCodeDialog() {
        EditText input = new EditText(getContext());
        input.setHint(SHARE_PREFIX + "...");
        input.setMaxLines(4);
        ClipboardManager cm = getContext().getSystemService(ClipboardManager.class);
        if (cm != null && cm.hasPrimaryClip()) {
            String clip = ClipboardSync.text(cm.getPrimaryClip()).trim();
            if (clip.startsWith(SHARE_PREFIX)) input.setText(clip);
        }
        new AlertDialog.Builder(getContext())
                .setTitle(L10n.tr("导入分享码"))
                .setView(input)
                .setNegativeButton(L10n.tr("取消"), null)
                .setPositiveButton(L10n.tr("导入"), (d, w) -> importShareCode(input.getText().toString().trim()))
                .show();
    }

    private void importShareCode(String code) {
        if (code == null || !code.startsWith(SHARE_PREFIX) || code.length() > 32768) {
            Toast.makeText(getContext(), L10n.tr("分享码格式无效"), Toast.LENGTH_SHORT).show();
            return;
        }
        try {
            byte[] raw = Base64.decode(code.substring(SHARE_PREFIX.length()), Base64.DEFAULT);
            JSONObject payload = new JSONObject(new String(raw, StandardCharsets.UTF_8));
            if (payload.has("opacity")) {
                overlayOpacity = Math.max(20, Math.min(100, payload.optInt("opacity", DEFAULT_OPACITY)));
                prefs.edit().putInt(PREF_OPACITY, overlayOpacity).apply();
            }
            if (payload.has("look")) {
                lookSensitivity = Math.max(0.5f, Math.min(4.0f, (float) payload.optDouble("look", DEFAULT_LOOK_SENS)));
                prefs.edit().putFloat(PREF_LOOK_SENS, lookSensitivity).apply();
            }
            if (payload.optBoolean("xbox", false)) {
                applyBuiltInPreset(0);
                return;
            }
            JSONObject profile = payload.optJSONObject("profile");
            if (profile == null) {
                Toast.makeText(getContext(), L10n.tr("分享码格式无效"), Toast.LENGTH_SHORT).show();
                return;
            }
            String importedName = profile.optString("name", "").trim();
            if (importedName.isEmpty() || importedName.getBytes(StandardCharsets.UTF_8).length > 64) {
                importedName = L10n.tr("导入的布局");
                profile.put("name", importedName);
            }
            String saved = prefs.getString("layouts_v1", "");
            JSONObject lib = saved.isEmpty() ? new JSONObject().put("active", 0).put("profiles", new JSONArray()) : new JSONObject(saved);
            JSONArray arr = lib.optJSONArray("profiles");
            if (arr == null) arr = new JSONArray();
            int existingIdx = -1;
            for (int i = 0; i < arr.length(); i++) {
                JSONObject item = arr.optJSONObject(i);
                if (item != null && importedName.equals(item.optString("name"))) {
                    existingIdx = i;
                    break;
                }
            }
            if (existingIdx >= 0) {
                arr.put(existingIdx, profile);
                lib.put("active", existingIdx);
            } else {
                if (arr.length() >= 12) arr.put(arr.length() - 1, profile);
                else arr.put(profile);
                lib.put("active", arr.length() - 1);
            }
            lib.put("profiles", arr);
            xboxMode = false;
            prefs.edit().putBoolean(PREF_XBOX_MODE, false).putString("layouts_v1", lib.toString()).apply();

            JSONObject importedCombos = payload.optJSONObject("combos");
            if (importedCombos != null) {
                JSONArray cKeys = importedCombos.names();
                if (cKeys != null) {
                    for (int i = 0; i < cKeys.length(); i++) {
                        String idPart = cKeys.getString(i);
                        JSONObject entry = importedCombos.optJSONObject(idPart);
                        if (entry == null) continue;
                        int main = entry.optInt("main", 0);
                        JSONArray modsArr = entry.optJSONArray("mods");
                        if (main <= 0 || modsArr == null || modsArr.length() > 4) continue;
                        int[] mods = new int[modsArr.length()];
                        for (int j = 0; j < mods.length; j++) mods[j] = modsArr.optInt(j);
                        combos.put(importedName + "#" + idPart,
                                new ComboBinding(entry.optString("label", ""), main, mods));
                    }
                    saveCombos();
                }
            }
            selectedId = 0;
            change("", 0, 0);
            Toast.makeText(getContext(), L10n.format("已导入布局：{0}", importedName), Toast.LENGTH_SHORT).show();
        } catch (Exception error) {
            Toast.makeText(getContext(), L10n.tr("分享码格式无效"), Toast.LENGTH_SHORT).show();
        }
    }

    private void apply(String op, int id, int key, String name, float x, float y, int size) {
        if (getWidth() == 0 || getHeight() == 0) return;
        try {
            String saved = prefs.getString("layouts_v1", "");
            JSONObject q = new JSONObject()
                    .put("saved", saved)
                    .put("blankName", L10n.tr("空白布局"))
                    .put("op", op)
                    .put("id", id)
                    .put("key", key)
                    .put("size", size)
                    .put("name", name)
                    .put("x", x)
                    .put("y", y)
                    .put("w", getWidth() / density)
                    .put("h", getHeight() / density)
                    .put("first", prefs.getInt("action0", 32))
                    .put("second", prefs.getInt("action1", 82));
            JSONObject scene = new JSONObject(NativeSession.gameLayout(q.toString().getBytes(StandardCharsets.UTF_8)));
            String next = scene.getString("saved");
            if (!next.equals(saved)) prefs.edit().putString("layouts_v1", next).apply();
            if (keys.isEmpty()) {
                JSONArray options = scene.getJSONArray("keys");
                for (int i = 0; i < options.length(); i++) {
                    JSONObject option = options.getJSONObject(i);
                    keys.put(option.getInt("key"), option.getString("label"));
                }
            }
            active = scene.getInt("active");
            minSize = scene.getInt("minSize");
            maxSize = scene.getInt("maxSize");
            canCopy = scene.getBoolean("canCopy");
            names.clear();
            JSONArray titles = scene.getJSONArray("names");
            for (int i = 0; i < titles.length(); i++) names.add(titles.getString(i));
            JSONArray dirs = scene.getJSONArray("dirs");
            directions = 0;
            for (int i = 0; i < 4; i++) directions |= dirs.getInt(i) << (8 * i);
            if (op.equals("select") || op.equals("copy") || op.equals("deleteProfile") || op.equals("remove")) {
                selectedId = 0;
                pad.clearGesture();
            }
            controls.clear();
            JSONArray items = scene.getJSONArray("controls");
            for (int i = 0; i < items.length(); i++) controls.add(new Control(items.getJSONObject(i)));
            if (op.equals("addStick")) selectedId = STICK;
            if (op.equals("add") && !controls.isEmpty()) selectedId = controls.get(controls.size() - 1).id;
            updateTools();
            pad.invalidate();
        } catch (JSONException error) {
            throw new IllegalStateException("Invalid game layout", error);
        }
    }

    private void change(String op, int id, int key) { apply(op, id, key, "", 0, 0, 0); }

    private String keyName(int k) {
        if (k < 0) return k == -1 ? "LMB" : k == -2 ? "RMB" : "MMB";
        return keys.getOrDefault(k, "");
    }

    private void chooseProfile() {
        List<String> rows = new ArrayList<>();
        // Built-in out-of-the-box presets first.
        rows.add((xboxMode ? "✓ " : "") + L10n.tr("标准 Xbox 虚拟手柄"));
        rows.add(L10n.tr("重置预设：通用 FPS 键鼠"));
        rows.add(L10n.tr("重置预设：MMO 技能栏"));
        int profileStart = rows.size();
        for (int i = 0; i < names.size(); i++) {
            rows.add((!xboxMode && i == active ? "✓ " : "") + names.get(i));
        }
        int copyIdx = !xboxMode && canCopy ? rows.size() : -1;
        if (copyIdx >= 0) rows.add(L10n.tr("复制布局"));
        int renameIdx = !xboxMode ? rows.size() : -1;
        if (renameIdx >= 0) rows.add(L10n.tr("重命名"));
        int deleteIdx = !xboxMode && names.size() > 1 ? rows.size() : -1;
        if (deleteIdx >= 0) rows.add(L10n.tr("删除"));

        new AlertDialog.Builder(getContext())
                .setTitle(L10n.tr("布局方案与开箱预设"))
                .setItems(rows.toArray(new String[0]), (d, i) -> {
                    if (i == 0) {
                        applyBuiltInPreset(0);
                    } else if (i == 1) {
                        applyBuiltInPreset(1);
                    } else if (i == 2) {
                        applyBuiltInPreset(2);
                    } else if (i < profileStart + names.size()) {
                        release();
                        xboxMode = false;
                        prefs.edit().putBoolean(PREF_XBOX_MODE, false).apply();
                        change("select", i - profileStart, 0);
                    } else if (i == copyIdx) {
                        nameProfile(true);
                    } else if (i == renameIdx) {
                        nameProfile(false);
                    } else if (i == deleteIdx) {
                        new AlertDialog.Builder(getContext())
                                .setMessage(L10n.tr("删除") + " · " + names.get(active) + "?")
                                .setNegativeButton(L10n.tr("取消"), null)
                                .setPositiveButton(L10n.tr("删除"), (dialog, which) -> change("deleteProfile", 0, 0))
                                .show();
                    }
                })
                .show();
    }

    private void nameProfile(boolean copy) {
        EditText input = new EditText(getContext());
        input.setSingleLine();
        input.setHint(L10n.tr("名称"));
        if (!copy) {
            input.setText(names.get(active));
            input.selectAll();
        }
        AlertDialog dialog = new AlertDialog.Builder(getContext())
                .setTitle(L10n.tr(copy ? "复制布局" : "重命名"))
                .setView(input)
                .setNegativeButton(L10n.tr("取消"), null)
                .setPositiveButton(L10n.tr("保存"), null)
                .create();
        dialog.setOnShowListener(d -> dialog.getButton(AlertDialog.BUTTON_POSITIVE).setOnClickListener(v -> {
            String name = input.getText().toString().trim();
            if (!copy && name.equals(names.get(active))) { dialog.dismiss(); return; }
            if (name.isEmpty() || name.getBytes(StandardCharsets.UTF_8).length > 64 || names.contains(name)) {
                input.setError(L10n.tr("名称无效或已存在"));
                return;
            }
            apply(copy ? "copy" : "rename", 0, 0, name, 0, 0, 0);
            dialog.dismiss();
        }));
        dialog.show();
    }

    private Control stickControl() {
        return !controls.isEmpty() && controls.get(0).id == STICK ? controls.get(0) : null;
    }

    private AlertDialog.Builder keyDialog(String op, int id) {
        List<Integer> codes = new ArrayList<>();
        if (!op.equals("direction")) codes.addAll(Arrays.asList(-1, -2, -3));
        codes.addAll(keys.keySet());
        List<String> labels = new ArrayList<>();
        if (op.equals("add") && stickControl() == null) labels.add(L10n.tr("方向摇杆"));
        else if (op.equals("bind")) labels.add(L10n.tr("删除"));
        int firstKey = labels.size();
        for (int code : codes) labels.add(keyName(code));
        return new AlertDialog.Builder(getContext())
                .setTitle(L10n.tr(op.equals("add") ? "添加控件" : "游戏按键"))
                .setItems(labels.toArray(new String[0]), (d, i) -> {
                    if (i < firstKey) {
                        if (op.equals("bind")) removeCombo(currentProfileName(), id);
                        change(op.equals("add") ? "addStick" : "remove", id, 0);
                    } else {
                        if (op.equals("bind")) removeCombo(currentProfileName(), id);
                        change(op, id, codes.get(i - firstKey));
                    }
                });
    }

    private void editControlKeyOnly(Control c) {
        if (c.id == STICK) {
            String[] labels = new String[4];
            for (int i = 0; i < 4; i++) labels[i] = ARROWS[i] + "   " + keyName((directions >>> (8 * i)) & 255);
            new AlertDialog.Builder(getContext()).setTitle(L10n.tr("方向摇杆"))
                    .setNegativeButton(L10n.tr("删除"), (d, i) -> change("remove", STICK, 0))
                    .setItems(labels, (d, i) -> keyDialog("direction", i).show())
                    .show();
        } else {
            keyDialog("bind", c.id).show();
        }
    }

    void release() { pad.release(); }

    @Override protected void onSizeChanged(int w, int h, int oldW, int oldH) {
        super.onSizeChanged(w, h, oldW, oldH);
        profiles.setMaxWidth(Math.max(dp(44), Math.min(dp(150), w - dp(216))));
        release();
        change("", 0, 0);
    }

    @Override public void onWindowFocusChanged(boolean focus) {
        super.onWindowFocusChanged(focus);
        if (!focus) release();
    }

    @Override protected void onDetachedFromWindow() {
        release();
        super.onDetachedFromWindow();
    }

    private static final class Contact {
        final int finger, key;
        float x, y;
        Contact(int finger, int key, float x, float y) {
            this.finger = finger;
            this.key = key;
            this.x = x;
            this.y = y;
        }
    }

    private final class Pad extends View {
        final Paint paint = new Paint(Paint.ANTI_ALIAS_FLAG);
        final android.util.SparseArray<Contact> owners = new android.util.SparseArray<>();
        final android.util.SparseArray<XboxControl> xboxOwners = new android.util.SparseArray<>();
        float stickX, stickY, downX, downY, dragX, dragY, pinchSpan;
        float xboxLeftX, xboxLeftY, xboxRightX, xboxRightY;
        Control drag;
        int dragFinger = -1, pinchFinger = -1, pinchSize;
        long lookTapBegan = -1;
        boolean moved, tapToEdit;
        final SynthesizedMouseWheel synthesizedWheel;

        Pad(Context c) {
            super(c);
            synthesizedWheel = new SynthesizedMouseWheel(
                    this, HuaweiHonorInputCompat.isSupportedDevice(),
                    Math.round(SynthesizedMouseWheel.DEFAULT_STEP_DP * density),
                    this::handleTouchEvent,
                    null);
        }

        private int scaledAlpha(int baseAlpha) {
            return Math.max(16, Math.min(255, Math.round(baseAlpha * (overlayOpacity / 60f))));
        }

        private Control hit(float x, float y) {
            for (int i = controls.size() - 1; i >= 0; --i) {
                Control c = controls.get(i);
                float dx = x - c.x, dy = y - c.y;
                if (dx * dx + dy * dy <= c.radius * c.radius) return c;
            }
            return null;
        }

        private XboxControl hitXbox(float xDp, float yDp) {
            float wDp = getWidth() / density, hDp = getHeight() / density;
            for (int i = XBOX_CONTROLS.length - 1; i >= 0; --i) {
                XboxControl c = XBOX_CONTROLS[i];
                float cx = c.nx * wDp, cy = c.ny * hDp;
                float dx = xDp - cx, dy = yDp - cy;
                if (dx * dx + dy * dy <= c.radiusDp * c.radiusDp) return c;
            }
            return null;
        }

        private void emitXboxState(boolean reliable) {
            int buttons = 0;
            int lt = 0, rt = 0;
            for (int i = 0; i < xboxOwners.size(); i++) {
                XboxControl c = xboxOwners.valueAt(i);
                buttons |= c.bit;
                if (c.leftTrigger) lt = 255;
                if (c.rightTrigger) rt = 255;
            }
            if (session.supportsGamepad()) {
                int lx = Math.round(Math.max(-1f, Math.min(1f, xboxLeftX)) * 32767f);
                int ly = Math.round(Math.max(-1f, Math.min(1f, -xboxLeftY)) * 32767f);
                int rx = Math.round(Math.max(-1f, Math.min(1f, xboxRightX)) * 32767f);
                int ry = Math.round(Math.max(-1f, Math.min(1f, -xboxRightY)) * 32767f);
                xboxConnectedSent = true;
                session.gamepadState(0, true, ++xboxSeq, buttons, lx, ly, rx, ry, lt, rt, reliable);
            } else {
                // Graceful fallback to keyboard/mouse input on hosts without virtual gamepad support.
                session.gameInput(STICK, xboxLeftX, xboxLeftY, ('W') | ('A' << 8) | ('S' << 16) | ('D' << 24));
                if (xboxRightX != 0 || xboxRightY != 0) {
                    session.gameInput(LOOK, xboxRightX * 6f * lookSensitivity, xboxRightY * 6f * lookSensitivity, 0);
                }
            }
        }

        private void stick(float x, float y) {
            Control c = stickControl();
            if (c == null) return;
            float travel = 46 * c.size / 100f;
            float dx = (x - c.x) / travel, dy = (y - c.y) / travel, len = Math.max(1, (float) Math.hypot(dx, dy));
            if (stickX == dx / len && stickY == dy / len) return;
            stickX = dx / len;
            stickY = dy / len;
            session.gameInput(STICK, stickX, stickY, directions);
        }

        private void release() {
            synthesizedWheel.reset();
            video.cancelContacts();
            owners.clear();
            xboxOwners.clear();
            lookTapBegan = -1;
            stickX = stickY = 0;
            xboxLeftX = xboxLeftY = xboxRightX = xboxRightY = 0;
            clearGesture();
            if (!editing) {
                session.gameInput(0, 0, 0, 0);
                if (xboxConnectedSent) {
                    xboxConnectedSent = false;
                    session.gamepadState(0, false, ++xboxSeq, 0, 0, 0, 0, 0, 0, 0, true);
                }
            }
            invalidate();
        }

        private void clearGesture() {
            drag = null;
            dragFinger = pinchFinger = -1;
            pinchSize = 0;
            moved = false;
            if (editing) tools.setVisibility(VISIBLE);
            updateSelectionBar();
        }

        private Control selectedControl() {
            for (Control c : controls) if (c.id == selectedId) return c;
            return null;
        }

        private boolean editorTouch(MotionEvent e) {
            if (xboxMode) return true;
            int a = e.getActionMasked(), idx = e.getActionIndex();
            if (a == MotionEvent.ACTION_DOWN) {
                clearGesture();
                downX = e.getX() / density;
                downY = e.getY() / density;
                drag = hit(downX, downY);
                dragFinger = e.getPointerId(0);
                tapToEdit = drag != null && drag.id == selectedId;
                selectedId = drag != null ? drag.id : 0;
                updateSelectionBar();
            } else if (dragFinger < 0) {
                return true;
            } else if (a == MotionEvent.ACTION_POINTER_DOWN && pinchFinger < 0) {
                int first = e.findPointerIndex(dragFinger);
                float x = e.getX(first) / density, y = e.getY(first) / density;
                float x2 = e.getX(idx) / density, y2 = e.getY(idx) / density;
                if (drag == null) drag = selectedControl();
                if (drag == null) drag = hit((x + x2) / 2, (y + y2) / 2);
                if (drag == null) drag = hit(x2, y2);
                pinchFinger = e.getPointerId(idx);
                pinchSpan = Math.max(1, (float) Math.hypot(x - x2, y - y2));
                moved = false;
                if (drag != null) {
                    selectedId = drag.id;
                    pinchSize = drag.size;
                    tools.setVisibility(INVISIBLE);
                    updateSelectionBar();
                }
            } else if (pinchFinger >= 0) {
                int first = e.findPointerIndex(dragFinger), second = e.findPointerIndex(pinchFinger);
                boolean up = a == MotionEvent.ACTION_POINTER_UP && (idx == first || idx == second);
                if (drag != null && first >= 0 && second >= 0 && (a == MotionEvent.ACTION_MOVE || up)) {
                    double span = Math.hypot(e.getX(first) - e.getX(second), e.getY(first) - e.getY(second)) / density;
                    pinchSize = Math.max(minSize, Math.min(maxSize, (int) Math.round(drag.size * span / pinchSpan)));
                    updateSelectionBar();
                    if (up && pinchSize != drag.size) apply("resize", drag.id, 0, "", 0, 0, pinchSize);
                }
                if (up) clearGesture();
            } else if (drag != null) {
                if (a == MotionEvent.ACTION_MOVE) idx = e.findPointerIndex(dragFinger);
                if (idx < 0 || e.getPointerId(idx) != dragFinger) return true;
                float x = e.getX(idx) / density, y = e.getY(idx) / density;
                moved |= Math.hypot(x - downX, y - downY) * density > ViewConfiguration.get(getContext()).getScaledTouchSlop();
                if (moved) {
                    tools.setVisibility(INVISIBLE);
                    dragX = drag.x + x - downX;
                    dragY = drag.y + y - downY;
                }
                if (a == MotionEvent.ACTION_UP || a == MotionEvent.ACTION_POINTER_UP) {
                    Control target = drag;
                    if (moved) apply("move", target.id, 0, "", dragX, dragY, 0);
                    else if (tapToEdit) editControlKeyOnly(target);
                    clearGesture();
                }
            } else if (a == MotionEvent.ACTION_UP) {
                selectedId = 0;
                clearGesture();
            }
            invalidate();
            return true;
        }

        private int camera() {
            if (owners.indexOfKey(LOOK) >= 0) return LOOK;
            for (int key = -1; key >= -2; key--)
                for (int i = 0; i < owners.size(); i++)
                    if (owners.valueAt(i).key == key) return owners.keyAt(i);
            return -1;
        }

        @Override public boolean onGenericMotionEvent(MotionEvent e) {
            if (!editing && inputEnabled.getAsBoolean() && video.gameMouseEvent(e)) return true;
            return super.onGenericMotionEvent(e);
        }

        @Override public boolean onTouchEvent(MotionEvent e) {
            if (!inputEnabled.getAsBoolean()) return true;
            if (!editing && video.gameMouseEvent(e)) return true;
            if (synthesizedWheel.onTouchEvent(e)) return true;
            return handleTouchEvent(e);
        }

        private boolean handleXboxTouch(MotionEvent e) {
            int a = e.getActionMasked(), idx = e.getActionIndex(), finger = e.getPointerId(idx);
            if (a == MotionEvent.ACTION_CANCEL) { release(); return true; }
            float wDp = Math.max(1f, getWidth() / density), hDp = Math.max(1f, getHeight() / density);
            float x = e.getX(idx) / density, y = e.getY(idx) / density;
            if (a == MotionEvent.ACTION_DOWN || a == MotionEvent.ACTION_POINTER_DOWN) {
                XboxControl hit = hitXbox(x, y);
                if (hit != null) {
                    performHapticFeedback(HapticFeedbackConstants.VIRTUAL_KEY);
                    xboxOwners.put(finger, hit);
                    updateXboxStick(hit, x, y, wDp, hDp);
                    if (!session.supportsGamepad()) sendXboxFallbackButton(hit, true);
                    emitXboxState(true);
                } else {
                    owners.put(LOOK, new Contact(finger, 0, x, y));
                }
            } else if (a == MotionEvent.ACTION_MOVE) {
                boolean changed = false;
                for (int p = 0; p < e.getPointerCount(); p++) {
                    int id = e.getPointerId(p);
                    float px = e.getX(p) / density, py = e.getY(p) / density;
                    XboxControl ctrl = xboxOwners.get(id);
                    if (ctrl != null && (ctrl.leftStick || ctrl.rightStick)) {
                        updateXboxStick(ctrl, px, py, wDp, hDp);
                        changed = true;
                    } else {
                        Contact look = owners.get(LOOK);
                        if (look != null && look.finger == id && (px != look.x || py != look.y)) {
                            session.gameInput(LOOK, lookSensitivity * (px - look.x), lookSensitivity * (py - look.y), 0);
                            look.x = px;
                            look.y = py;
                        }
                    }
                }
                if (changed) emitXboxState(false);
            } else if (a == MotionEvent.ACTION_UP || a == MotionEvent.ACTION_POINTER_UP) {
                XboxControl ctrl = xboxOwners.get(finger);
                if (ctrl != null) {
                    xboxOwners.remove(finger);
                    if (ctrl.leftStick) { xboxLeftX = 0; xboxLeftY = 0; }
                    else if (ctrl.rightStick) { xboxRightX = 0; xboxRightY = 0; }
                    if (!session.supportsGamepad()) sendXboxFallbackButton(ctrl, false);
                    emitXboxState(true);
                } else {
                    Contact look = owners.get(LOOK);
                    if (look != null && look.finger == finger) owners.remove(LOOK);
                }
            }
            invalidate();
            return true;
        }

        private void updateXboxStick(XboxControl c, float xDp, float yDp, float wDp, float hDp) {
            if (!c.leftStick && !c.rightStick) return;
            float cx = c.nx * wDp, cy = c.ny * hDp;
            float travel = c.radiusDp * 0.85f;
            float dx = (xDp - cx) / travel, dy = (yDp - cy) / travel;
            float len = Math.max(1f, (float) Math.hypot(dx, dy));
            if (c.leftStick) { xboxLeftX = dx / len; xboxLeftY = dy / len; }
            else { xboxRightX = dx / len; xboxRightY = dy / len; }
        }

        private void sendXboxFallbackButton(XboxControl c, boolean down) {
            int fallbackKey = 0;
            if (c.bit == XBOX_A) fallbackKey = 32;
            else if (c.bit == XBOX_B) fallbackKey = 17;
            else if (c.bit == XBOX_X) fallbackKey = 82;
            else if (c.bit == XBOX_Y) fallbackKey = 69;
            else if (c.rightTrigger) fallbackKey = -1;
            else if (c.leftTrigger) fallbackKey = -2;
            else if (c.bit == XBOX_START) fallbackKey = 27;
            else if (c.bit == XBOX_BACK) fallbackKey = 9;
            if (fallbackKey != 0) session.gameInput(c.id, down ? 1 : 0, 0, fallbackKey);
        }

        private boolean handleTouchEvent(MotionEvent e) {
            int a = e.getActionMasked(), idx = e.getActionIndex(), finger = e.getPointerId(idx);
            if (a == MotionEvent.ACTION_CANCEL) { release(); return true; }
            if (editing) return editorTouch(e);
            if (xboxMode) return handleXboxTouch(e);
            float x = e.getX(idx) / density, y = e.getY(idx) / density;
            if (a == MotionEvent.ACTION_DOWN || a == MotionEvent.ACTION_POINTER_DOWN) {
                Control c = hit(x, y);
                if (c == null && e.getToolType(idx) == MotionEvent.TOOL_TYPE_FINGER && video.handleNativeTouch(e))
                    return true;
                int id = c == null ? LOOK : c.id;
                if (owners.indexOfKey(id) >= 0) return true;
                owners.put(id, new Contact(finger, c == null ? 0 : c.key, x, y));
                if (id == LOOK && e.getToolType(idx) == MotionEvent.TOOL_TYPE_FINGER && video.acceptsGameTaps())
                    lookTapBegan = e.getEventTime();
                if (c != null) performHapticFeedback(HapticFeedbackConstants.VIRTUAL_KEY);
                if (id == STICK) {
                    stick(x, y);
                } else if (c != null) {
                    ComboBinding combo = comboFor(c.id);
                    if (combo != null) {
                        session.chord(combo.mainKey, combo.modifiers, true);
                    } else {
                        session.gameInput(id, 1, 0, c.key);
                    }
                }
            } else if (a == MotionEvent.ACTION_MOVE) {
                video.handleNativeTouch(e);
                int camera = camera();
                for (int i = 0; i < owners.size(); i++) {
                    Contact prev = owners.valueAt(i);
                    int id = owners.keyAt(i), p = e.findPointerIndex(prev.finger);
                    if (p < 0) continue;
                    x = e.getX(p) / density;
                    y = e.getY(p) / density;
                    if (id == LOOK && lookTapBegan >= 0) {
                        if (Math.hypot(x - prev.x, y - prev.y) <= TAP_SLOP_DP) continue;
                        lookTapBegan = -1;
                    }
                    if (id == STICK) stick(x, y);
                    if (id == camera && (x != prev.x || y != prev.y))
                        session.gameInput(LOOK, lookSensitivity * (x - prev.x), lookSensitivity * (y - prev.y), 0);
                    prev.x = x;
                    prev.y = y;
                }
            } else if (a == MotionEvent.ACTION_UP || a == MotionEvent.ACTION_POINTER_UP) {
                int i = 0;
                while (i < owners.size() && owners.valueAt(i).finger != finger) ++i;
                if (i < owners.size()) {
                    int id = owners.keyAt(i);
                    if (id == LOOK && lookTapBegan >= 0) {
                        Contact start = owners.valueAt(i);
                        if (e.getEventTime() - lookTapBegan <= 400 && Math.hypot(x - start.x, y - start.y) <= TAP_SLOP_DP)
                            video.sendGameTap(start.x * density, start.y * density);
                        lookTapBegan = -1;
                    }
                    owners.removeAt(i);
                    if (id == STICK) stickX = stickY = 0;
                    if (id != LOOK && comboFor(id) == null) session.gameInput(id, 0, 0, 0);
                } else {
                    video.handleNativeTouch(e);
                }
            }
            invalidate();
            return true;
        }

        private void drawXbox(Canvas canvas) {
            float wDp = getWidth() / density, hDp = getHeight() / density;
            for (XboxControl c : XBOX_CONTROLS) {
                float cx = c.nx * wDp, cy = c.ny * hDp;
                boolean pressed = false;
                for (int i = 0; i < xboxOwners.size(); i++) {
                    if (xboxOwners.valueAt(i) == c) { pressed = true; break; }
                }
                paint.setStyle(Paint.Style.FILL);
                int fillBase = pressed ? 0xFF335D79 : (c.accentColor != 0 ? c.accentColor : 0xFF404448);
                paint.setColor(fillBase);
                paint.setAlpha(scaledAlpha(pressed ? 200 : (c.accentColor != 0 ? 155 : 136)));
                canvas.drawCircle(cx, cy, c.radiusDp, paint);
                paint.setStyle(Paint.Style.STROKE);
                paint.setStrokeWidth(1.5f);
                paint.setColor(Color.WHITE);
                paint.setAlpha(scaledAlpha(185));
                canvas.drawCircle(cx, cy, c.radiusDp, paint);
                paint.setStyle(Paint.Style.FILL);
                if (c.leftStick || c.rightStick) {
                    float sx = c.leftStick ? xboxLeftX : xboxRightX;
                    float sy = c.leftStick ? xboxLeftY : xboxRightY;
                    paint.setColor(0xFFEEEEEE);
                    paint.setAlpha(scaledAlpha(175));
                    canvas.drawCircle(cx + sx * (c.radiusDp * 0.55f), cy + sy * (c.radiusDp * 0.55f),
                            c.radiusDp * 0.34f, paint);
                } else {
                    paint.setColor(Color.WHITE);
                    paint.setAlpha(Math.min(255, scaledAlpha(235)));
                    paint.setTextSize(c.label.length() > 2 ? 10 : 14);
                    paint.setTextAlign(Paint.Align.CENTER);
                    canvas.drawText(c.label, cx, cy - (paint.ascent() + paint.descent()) / 2, paint);
                }
            }
        }

        @Override protected void onDraw(Canvas canvas) {
            canvas.save();
            canvas.scale(density, density);
            if (xboxMode) {
                drawXbox(canvas);
                canvas.restore();
                return;
            }
            for (Control c : controls) {
                boolean selected = editing && selectedId == c.id;
                int percent = selected && pinchSize > 0 ? pinchSize : c.size;
                float r = c.radius * percent / c.size, scale = percent / 100f;
                float x = moved && c == drag ? dragX : c.x, y = moved && c == drag ? dragY : c.y;
                paint.setStyle(Paint.Style.FILL);
                boolean activeNow = owners.indexOfKey(c.id) >= 0;
                paint.setColor(selected ? 0xFF202020 : activeNow ? 0xFF335D79 : 0xFF404448);
                paint.setAlpha(selected ? 224 : scaledAlpha(activeNow ? 190 : 136));
                canvas.drawCircle(x, y, r, paint);
                paint.setStyle(Paint.Style.STROKE);
                if (selected) {
                    paint.setStrokeWidth(6);
                    paint.setColor(Color.BLACK);
                    paint.setAlpha(255);
                    canvas.drawCircle(x, y, r, paint);
                }
                paint.setStrokeWidth(selected ? 3 : 1);
                paint.setColor(selected ? 0xffffd341 : Color.WHITE);
                paint.setAlpha(selected ? 255 : scaledAlpha(187));
                canvas.drawCircle(x, y, r, paint);
                paint.setStyle(Paint.Style.FILL);
                if (c.id == STICK) {
                    paint.setColor(0xFFEEEEEE);
                    paint.setAlpha(scaledAlpha(170));
                    canvas.drawCircle(x + stickX * 32 * scale, y + stickY * 32 * scale, 17 * scale, paint);
                } else {
                    String label = controlLabel(c);
                    paint.setColor(Color.WHITE);
                    paint.setAlpha(Math.min(255, scaledAlpha(235)));
                    paint.setTextSize((label.length() > 6 ? 8.5f : label.length() > 3 ? 10.5f : 13f) * scale);
                    paint.setTextAlign(Paint.Align.CENTER);
                    canvas.drawText(label, x, y - (paint.ascent() + paint.descent()) / 2, paint);
                }
            }
            Control c = editing ? selectedControl() : null;
            if (c != null) {
                int percent = pinchSize > 0 ? pinchSize : c.size;
                float x = moved && c == drag ? dragX : c.x, y = moved && c == drag ? dragY : c.y;
                float left = Math.max(0, Math.min(getWidth() / density - 48, x - 24));
                float radius = c.radius * percent / c.size;
                float top = y - radius - 20;
                if (top < 0) top = Math.min(getHeight() / density - 20, y + radius);
                paint.setColor(Color.BLACK);
                paint.setAlpha(220);
                canvas.drawRoundRect(left, top, left + 48, top + 20, 6, 6, paint);
                paint.setColor(0xffffd341);
                paint.setAlpha(255);
                paint.setTextAlign(Paint.Align.CENTER);
                paint.setTextSize(13);
                canvas.drawText(percent + "%", left + 24, top + 10 - (paint.ascent() + paint.descent()) / 2, paint);
            }
            canvas.restore();
        }
    }
}
