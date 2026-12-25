package cn.crossdesk.mobile;

import android.Manifest;
import android.annotation.TargetApi;
import android.content.Context;
import android.content.SharedPreferences;
import android.content.pm.PackageManager;
import android.hardware.input.InputManager;
import android.os.Build;
import android.os.CombinedVibration;
import android.os.Handler;
import android.os.Looper;
import android.os.SystemClock;
import android.os.VibrationEffect;
import android.os.Vibrator;
import android.os.VibratorManager;
import android.view.InputDevice;
import android.view.KeyEvent;
import android.view.MotionEvent;
import java.util.ArrayList;
import java.util.List;

/**
 * Discovers up to 4 external physical gamepads (USB / Bluetooth), translates Android
 * key and joystick motion events into XInput-compatible wire snapshots with deadzone
 * filtering and 200 Hz change throttling, and drives per-controller dual-motor rumble
 * with graceful phone-vibrator fallback.
 */
final class PhysicalGamepadBridge implements InputManager.InputDeviceListener {
    static final int MAX_SLOTS = 4;
    static final int MAX_RUMBLE_DURATION_MS = 5000;

    static final String PREF_PASSTHROUGH_ENABLED = "physicalGamepadEnabled";
    static final String PREF_RUMBLE_ENABLED = "physicalGamepadRumbleEnabled";

    // XInput / ViGEmBus button bitmask (must match libs/wire/include/gamepad_wire.h).
    static final int BTN_DPAD_UP = 0x0001;
    static final int BTN_DPAD_DOWN = 0x0002;
    static final int BTN_DPAD_LEFT = 0x0004;
    static final int BTN_DPAD_RIGHT = 0x0008;
    static final int BTN_START = 0x0010;
    static final int BTN_BACK = 0x0020;
    static final int BTN_LEFT_THUMB = 0x0040;
    static final int BTN_RIGHT_THUMB = 0x0080;
    static final int BTN_LEFT_SHOULDER = 0x0100;
    static final int BTN_RIGHT_SHOULDER = 0x0200;
    static final int BTN_GUIDE = 0x0400;
    static final int BTN_A = 0x1000;
    static final int BTN_B = 0x2000;
    static final int BTN_X = 0x4000;
    static final int BTN_Y = 0x8000;
    static final int BTN_KNOWN_MASK = 0xF7FF;

    private static final float STICK_DEADZONE = 0.08f;
    private static final float MAX_HARDWARE_FLAT = 0.35f;
    private static final float TRIGGER_DEADZONE = 0.02f;
    private static final float HAT_THRESHOLD = 0.5f;
    private static final long MIN_SEND_INTERVAL_MS = 5L; // 200 Hz cap for analog motion.
    private static final long HEARTBEAT_INTERVAL_MS = 200L; // Keeps host 500 ms watchdog alive.
    private static final long RUMBLE_WATCHDOG_MARGIN_MS = 50L;

    private static final int[] GAMEPAD_PROBE_KEYS = {
            KeyEvent.KEYCODE_BUTTON_A,
            KeyEvent.KEYCODE_BUTTON_B,
            KeyEvent.KEYCODE_BUTTON_X,
            KeyEvent.KEYCODE_BUTTON_Y,
            KeyEvent.KEYCODE_BUTTON_L1,
            KeyEvent.KEYCODE_BUTTON_R1,
            KeyEvent.KEYCODE_BUTTON_START,
            KeyEvent.KEYCODE_BUTTON_SELECT,
    };

    interface Sink {
        void sendGamepadState(int slot, boolean connected, int sequence, int buttons,
                              int leftX, int leftY, int rightX, int rightY,
                              int leftTrigger, int rightTrigger, boolean reliable);
    }

    interface ConnectionListener {
        void onGamepadConnectionChanged(int connectedCount, String addedName, String removedName);
    }

    private final Context appContext;
    private final InputManager inputManager;
    private final SharedPreferences preferences;
    private final Sink sink;
    private final java.util.function.BooleanSupplier sessionActiveSupplier;
    private final Handler mainHandler = new Handler(Looper.getMainLooper());
    private final SlotState[] slots = new SlotState[MAX_SLOTS];

    private boolean registered;
    private boolean initialScanning;
    private boolean passthroughEnabled = true;
    private boolean rumbleEnabled = true;
    private boolean heartbeatScheduled;
    private int phoneFallbackOwnerSlot = -1;
    private volatile Runnable connectedCountListener;
    private volatile ConnectionListener connectionListener;
    private int lastReportedConnectedCount = -1;

    private final Runnable heartbeatTask = new Runnable() {
        @Override public void run() {
            heartbeatScheduled = false;
            if (!passthroughEnabled || !isSessionActive()) {
                resetAll(false);
                return;
            }
            boolean anyActive = false;
            long now = SystemClock.uptimeMillis();
            for (int i = 0; i < MAX_SLOTS; i++) {
                SlotState s = slots[i];
                if (s.deviceId < 0 || !s.connectedSent) continue;
                anyActive = true;
                if (now - s.lastSendTimeMs >= HEARTBEAT_INTERVAL_MS && !s.flushScheduled) {
                    emitState(s, true, false);
                }
            }
            if (anyActive) {
                scheduleHeartbeat();
            }
        }
    };

    PhysicalGamepadBridge(Context context, SharedPreferences preferences, Sink sink,
                          java.util.function.BooleanSupplier sessionActiveSupplier) {
        this.appContext = context.getApplicationContext();
        this.inputManager = this.appContext.getSystemService(InputManager.class);
        this.preferences = preferences;
        this.sink = sink;
        this.sessionActiveSupplier = sessionActiveSupplier;
        for (int i = 0; i < MAX_SLOTS; i++) {
            slots[i] = new SlotState(i);
        }
        reloadPreferences();
    }

    private boolean isSessionActive() {
        return sessionActiveSupplier == null || sessionActiveSupplier.getAsBoolean();
    }

    void reloadPreferences() {
        if (preferences == null) return;
        passthroughEnabled = preferences.getBoolean(PREF_PASSTHROUGH_ENABLED, true);
        rumbleEnabled = preferences.getBoolean(PREF_RUMBLE_ENABLED, true);
        if (!passthroughEnabled) {
            resetAll(true);
        } else if (!rumbleEnabled) {
            stopAllRumble();
        }
    }

    void setPassthroughEnabled(boolean enabled) {
        passthroughEnabled = enabled;
        if (preferences != null) {
            preferences.edit().putBoolean(PREF_PASSTHROUGH_ENABLED, enabled).apply();
        }
        if (!enabled) {
            resetAll(true);
        }
    }

    boolean isPassthroughEnabled() {
        return passthroughEnabled;
    }

    void setRumbleEnabled(boolean enabled) {
        rumbleEnabled = enabled;
        if (preferences != null) {
            preferences.edit().putBoolean(PREF_RUMBLE_ENABLED, enabled).apply();
        }
        if (!enabled) {
            stopAllRumble();
        }
    }

    boolean isRumbleEnabled() {
        return rumbleEnabled;
    }

    void setOnConnectedCountChanged(Runnable listener) {
        connectedCountListener = listener;
    }

    void setConnectionListener(ConnectionListener listener) {
        connectionListener = listener;
    }

    List<String> connectedGamepadNames() {
        List<String> names = new ArrayList<>();
        for (SlotState s : slots) {
            if (s.deviceId >= 0) {
                names.add(s.deviceName.isEmpty() ? ("Gamepad " + (s.slot + 1)) : s.deviceName);
            }
        }
        return names;
    }

    static boolean isDriverReady(String driverStatus) {
        return driverStatus == null || driverStatus.isEmpty() || "ready".equals(driverStatus);
    }

    private void notifyConnectedCountChanged() {
        notifyConnectionEvent(null, null);
    }

    private void notifyConnectionEvent(String addedName, String removedName) {
        int count = connectedGamepadCount();
        boolean countChanged = count != lastReportedConnectedCount;
        lastReportedConnectedCount = count;
        if (!countChanged && addedName == null && removedName == null) return;
        Runnable legacy = connectedCountListener;
        ConnectionListener detailed = connectionListener;
        if (legacy != null || detailed != null) {
            mainHandler.post(() -> {
                if (legacy != null) legacy.run();
                if (detailed != null) detailed.onGamepadConnectionChanged(count, addedName, removedName);
            });
        }
    }

    void start() {
        if (registered || inputManager == null) return;
        registered = true;
        inputManager.registerInputDeviceListener(this, mainHandler);
        initialScanning = true;
        try {
            scanConnectedDevices();
        } finally {
            initialScanning = false;
        }
        notifyConnectedCountChanged();
    }

    void stop() {
        resetAll(true);
        if (registered && inputManager != null) {
            inputManager.unregisterInputDeviceListener(this);
        }
        registered = false;
        for (SlotState s : slots) {
            s.clearDevice();
        }
        notifyConnectedCountChanged();
    }

    int connectedGamepadCount() {
        int count = 0;
        for (SlotState s : slots) {
            if (s.deviceId >= 0) count++;
        }
        return count;
    }

    private void scanConnectedDevices() {
        if (inputManager == null) return;
        int[] ids = inputManager.getInputDeviceIds();
        if (ids == null) return;
        for (int id : ids) {
            InputDevice device = inputManager.getInputDevice(id);
            if (isPhysicalGamepad(device)) {
                ensureSlot(device);
            }
        }
    }

    @Override public void onInputDeviceAdded(int deviceId) {
        InputDevice device = getDevice(deviceId);
        if (isPhysicalGamepad(device)) {
            ensureSlot(device);
        }
    }

    @Override public void onInputDeviceChanged(int deviceId) {
        InputDevice device = getDevice(deviceId);
        SlotState existing = findSlotByDeviceId(deviceId);
        if (!isPhysicalGamepad(device)) {
            if (existing != null) {
                detachSlot(existing);
            }
            return;
        }
        if (existing != null) {
            existing.refreshCapabilities(device);
        } else {
            ensureSlot(device);
        }
    }

    @Override public void onInputDeviceRemoved(int deviceId) {
        SlotState existing = findSlotByDeviceId(deviceId);
        if (existing != null) {
            detachSlot(existing);
        }
    }

    /**
     * Handles physical gamepad button key events from Activity.dispatchKeyEvent.
     * Returns true only when the event belongs to a real gamepad button and is consumed.
     */
    boolean onKeyEvent(KeyEvent event, boolean sessionActive) {
        if (event == null || !passthroughEnabled) return false;
        int action = event.getAction();
        if (action != KeyEvent.ACTION_DOWN && action != KeyEvent.ACTION_UP) return false;

        int keyCode = event.getKeyCode();
        int buttonBit = mapKeyCodeToButton(keyCode);
        boolean isDigitalL2 = keyCode == KeyEvent.KEYCODE_BUTTON_L2;
        boolean isDigitalR2 = keyCode == KeyEvent.KEYCODE_BUTTON_R2;
        if (buttonBit == 0 && !isDigitalL2 && !isDigitalR2) {
            return false;
        }

        int deviceId = event.getDeviceId();
        SlotState slot = findSlotByDeviceId(deviceId);
        InputDevice device = event.getDevice();
        if (device == null) {
            device = getDevice(deviceId);
        }

        // For DPAD keys, strictly ensure the source is a physical gamepad/joystick
        // so physical keyboard arrow keys or system navigation are never stolen.
        if (isDpadKey(keyCode)) {
            boolean gamepadSource = event.isFromSource(InputDevice.SOURCE_GAMEPAD)
                    || event.isFromSource(InputDevice.SOURCE_JOYSTICK)
                    || event.isFromSource(InputDevice.SOURCE_DPAD);
            if (!gamepadSource || !isPhysicalGamepad(device)) {
                return false;
            }
        } else if (slot == null && !isPhysicalGamepad(device)) {
            return false;
        }

        if (action == KeyEvent.ACTION_UP) {
            if (slot == null) return false;
            boolean wasClaimed = (buttonBit != 0 && (slot.claimedDownButtons & buttonBit) != 0)
                    || (isDigitalL2 && slot.claimedDownL2)
                    || (isDigitalR2 && slot.claimedDownR2);
            if (!sessionActive && !wasClaimed) {
                return false;
            }
            if (buttonBit != 0) {
                slot.keyButtons &= ~buttonBit;
                slot.claimedDownButtons &= ~buttonBit;
            } else if (isDigitalL2) {
                slot.digitalL2 = false;
                slot.claimedDownL2 = false;
            } else {
                slot.digitalR2 = false;
                slot.claimedDownR2 = false;
            }
            if (sessionActive && slot.connectedSent && slot.inputChanged()) {
                submitSlot(slot, true);
            }
            return sessionActive || wasClaimed;
        }

        // ACTION_DOWN: only intercept when the remote session is active, writable,
        // focused, and the remote host advertises gamepad support.
        if (!sessionActive) return false;
        if (slot == null) {
            slot = ensureSlot(device);
            if (slot == null) return false;
        }
        if (event.getRepeatCount() > 0) {
            return true;
        }

        if (buttonBit != 0) {
            slot.keyButtons |= buttonBit;
            slot.claimedDownButtons |= buttonBit;
        } else if (isDigitalL2) {
            slot.digitalL2 = true;
            slot.claimedDownL2 = true;
        } else {
            slot.digitalR2 = true;
            slot.claimedDownR2 = true;
        }
        if (slot.inputChanged() || !slot.connectedSent) {
            submitSlot(slot, true);
        }
        return true;
    }

    /**
     * Handles physical gamepad joystick/trigger/hat motion events from
     * Activity.dispatchGenericMotionEvent.
     */
    boolean onGenericMotionEvent(MotionEvent event) {
        if (event == null || !passthroughEnabled) return false;
        if (event.getActionMasked() != MotionEvent.ACTION_MOVE) return false;
        if (!event.isFromSource(InputDevice.SOURCE_JOYSTICK)) return false;

        int deviceId = event.getDeviceId();
        InputDevice device = event.getDevice();
        if (device == null) {
            device = getDevice(deviceId);
        }
        SlotState slot = findSlotByDeviceId(deviceId);
        if (slot == null) {
            if (!isPhysicalGamepad(device)) return false;
            slot = ensureSlot(device);
            if (slot == null) return false;
        }

        // Left stick: AXIS_X (+right) and AXIS_Y (-up in Android -> +up in XInput).
        float rawLx = event.getAxisValue(MotionEvent.AXIS_X);
        float rawLy = event.getAxisValue(MotionEvent.AXIS_Y);
        float dzLeft = Math.max(STICK_DEADZONE,
                Math.max(axisFlat(device, MotionEvent.AXIS_X), axisFlat(device, MotionEvent.AXIS_Y)));
        int[] leftStick = applyRadialDeadzoneAndConvert(rawLx, rawLy, dzLeft);

        // Right stick: AXIS_Z / AXIS_RZ on standard controllers, fallback to AXIS_RX / AXIS_RY.
        int rxAxis = slot.hasRightStickZ ? MotionEvent.AXIS_Z : MotionEvent.AXIS_RX;
        int ryAxis = slot.hasRightStickZ ? MotionEvent.AXIS_RZ : MotionEvent.AXIS_RY;
        float rawRx = event.getAxisValue(rxAxis);
        float rawRy = event.getAxisValue(ryAxis);
        float dzRight = Math.max(STICK_DEADZONE,
                Math.max(axisFlat(device, rxAxis), axisFlat(device, ryAxis)));
        int[] rightStick = applyRadialDeadzoneAndConvert(rawRx, rawRy, dzRight);

        // Analog triggers: combine standard LTRIGGER/RTRIGGER with BRAKE/GAS aliases.
        float rawLt = Math.max(
                safeTriggerAxis(event, MotionEvent.AXIS_LTRIGGER),
                safeTriggerAxis(event, MotionEvent.AXIS_BRAKE));
        float rawRt = Math.max(
                safeTriggerAxis(event, MotionEvent.AXIS_RTRIGGER),
                safeTriggerAxis(event, MotionEvent.AXIS_GAS));
        int analogLt = floatToTrigger(applyTriggerDeadzone(rawLt));
        int analogRt = floatToTrigger(applyTriggerDeadzone(rawRt));
        if (analogLt > 0) slot.hasAnalogLTrigger = true;
        if (analogRt > 0) slot.hasAnalogRTrigger = true;

        // D-pad hat axes: HAT_X (-left, +right), HAT_Y (-up, +down).
        float hatX = event.getAxisValue(MotionEvent.AXIS_HAT_X);
        float hatY = event.getAxisValue(MotionEvent.AXIS_HAT_Y);
        int nextHat = 0;
        if (hatX <= -HAT_THRESHOLD) nextHat |= BTN_DPAD_LEFT;
        else if (hatX >= HAT_THRESHOLD) nextHat |= BTN_DPAD_RIGHT;
        if (hatY <= -HAT_THRESHOLD) nextHat |= BTN_DPAD_UP;
        else if (hatY >= HAT_THRESHOLD) nextHat |= BTN_DPAD_DOWN;

        boolean buttonsChanged = nextHat != slot.hatButtons;
        slot.leftX = leftStick[0];
        slot.leftY = leftStick[1];
        slot.rightX = rightStick[0];
        slot.rightY = rightStick[1];
        slot.analogLeftTrigger = analogLt;
        slot.analogRightTrigger = analogRt;
        slot.hatButtons = nextHat;

        if (slot.inputChanged() || !slot.connectedSent) {
            boolean immediate = buttonsChanged || !slot.connectedSent || slot.isNeutral();
            submitSlot(slot, immediate);
        }
        return true;
    }

    /**
     * Applies host vibration command for a slot on the main thread.
     * API 31+ prefers per-controller InputDevice.getVibratorManager(); otherwise
     * falls back to legacy controller vibrator or gentle phone vibrator if permitted.
     */
    void handleRumble(int slotIndex, int largeMotor, int smallMotor, int durationMs, boolean sessionActive) {
        if (slotIndex < 0 || slotIndex >= MAX_SLOTS) return;
        int large = clamp(largeMotor, 0, 255);
        int small = clamp(smallMotor, 0, 255);
        int duration = clamp(durationMs, 0, MAX_RUMBLE_DURATION_MS);

        if (!sessionActive || !passthroughEnabled || !rumbleEnabled
                || (large == 0 && small == 0) || duration == 0) {
            stopSlotRumble(slotIndex);
            return;
        }

        SlotState slot = slots[slotIndex];
        cancelRumbleWatchdog(slot);

        boolean playedOnController = false;
        InputDevice device = slot.deviceId >= 0 ? getDevice(slot.deviceId) : null;
        if (device != null) {
            if (Build.VERSION.SDK_INT >= 31) {
                playedOnController = Api31Rumble.vibrate(device, large, small, duration);
            } else {
                playedOnController = vibrateLegacyDevice(device, large, small, duration);
            }
        }

        if (playedOnController) {
            if (phoneFallbackOwnerSlot == slotIndex) {
                cancelPhoneVibrator();
                phoneFallbackOwnerSlot = -1;
            }
            scheduleRumbleWatchdog(slot, duration);
            return;
        }

        if (vibratePhoneFallback(large, small, duration)) {
            phoneFallbackOwnerSlot = slotIndex;
            scheduleRumbleWatchdog(slot, duration);
        }
    }

    /**
     * Resets all local controller state, cancels all rumble, and sends neutral
     * reset frames for any slots that were previously reported active to the host.
     */
    void resetAll(boolean detachFromHost) {
        cancelHeartbeat();
        stopAllRumble();
        for (SlotState slot : slots) {
            cancelPendingFlush(slot);
            boolean hadActivity = slot.connectedSent || !slot.isNeutral();
            slot.clearInputs();
            if (hadActivity) {
                if (detachFromHost) {
                    if (slot.connectedSent) {
                        emitState(slot, false, true);
                    }
                    slot.connectedSent = false;
                } else if (slot.connectedSent) {
                    emitState(slot, true, true);
                }
            }
        }
    }

    void stopAllRumble() {
        for (int i = 0; i < MAX_SLOTS; i++) {
            stopSlotRumble(i);
        }
        if (phoneFallbackOwnerSlot >= 0) {
            cancelPhoneVibrator();
            phoneFallbackOwnerSlot = -1;
        }
    }

    private void stopSlotRumble(int slotIndex) {
        if (slotIndex < 0 || slotIndex >= MAX_SLOTS) return;
        SlotState slot = slots[slotIndex];
        cancelRumbleWatchdog(slot);
        InputDevice device = slot.deviceId >= 0 ? getDevice(slot.deviceId) : null;
        if (device != null) {
            if (Build.VERSION.SDK_INT >= 31) {
                Api31Rumble.cancel(device);
            } else {
                cancelLegacyDevice(device);
            }
        }
        if (phoneFallbackOwnerSlot == slotIndex) {
            cancelPhoneVibrator();
            phoneFallbackOwnerSlot = -1;
        }
    }

    private void scheduleRumbleWatchdog(SlotState slot, int durationMs) {
        cancelRumbleWatchdog(slot);
        Runnable stop = () -> stopSlotRumble(slot.slot);
        slot.rumbleWatchdog = stop;
        mainHandler.postDelayed(stop, durationMs + RUMBLE_WATCHDOG_MARGIN_MS);
    }

    private void cancelRumbleWatchdog(SlotState slot) {
        if (slot.rumbleWatchdog != null) {
            mainHandler.removeCallbacks(slot.rumbleWatchdog);
            slot.rumbleWatchdog = null;
        }
    }

    private void detachSlot(SlotState slot) {
        cancelPendingFlush(slot);
        stopSlotRumble(slot.slot);
        boolean wasSent = slot.connectedSent;
        String removedName = slot.deviceName;
        slot.clearDevice();
        if (wasSent) {
            emitState(slot, false, true);
        }
        notifyConnectionEvent(null, initialScanning ? null : removedName);
    }

    private void submitSlot(SlotState slot, boolean immediate) {
        long now = SystemClock.uptimeMillis();
        long elapsed = now - slot.lastSendTimeMs;
        if (immediate || elapsed >= MIN_SEND_INTERVAL_MS) {
            cancelPendingFlush(slot);
            boolean reliable = !slot.connectedSent || slot.isNeutral();
            emitState(slot, true, reliable);
            scheduleHeartbeat();
            return;
        }
        if (!slot.flushScheduled) {
            slot.flushScheduled = true;
            long delay = Math.max(1L, MIN_SEND_INTERVAL_MS - elapsed);
            mainHandler.postDelayed(slot.flushTask, delay);
        }
    }

    private void emitState(SlotState slot, boolean connected, boolean reliable) {
        slot.sequence++;
        int buttons = connected ? (slot.combinedButtons() & BTN_KNOWN_MASK) : 0;
        int lx = connected ? slot.leftX : 0;
        int ly = connected ? slot.leftY : 0;
        int rx = connected ? slot.rightX : 0;
        int ry = connected ? slot.rightY : 0;
        int lt = connected ? slot.effectiveLeftTrigger() : 0;
        int rt = connected ? slot.effectiveRightTrigger() : 0;

        slot.connectedSent = connected;
        slot.lastSentButtons = buttons;
        slot.lastSentLeftX = lx;
        slot.lastSentLeftY = ly;
        slot.lastSentRightX = rx;
        slot.lastSentRightY = ry;
        slot.lastSentLeftTrigger = lt;
        slot.lastSentRightTrigger = rt;
        slot.lastSendTimeMs = SystemClock.uptimeMillis();

        if (sink != null) {
            sink.sendGamepadState(slot.slot, connected, slot.sequence, buttons,
                    lx, ly, rx, ry, lt, rt, reliable || !connected);
        }
    }

    private void scheduleHeartbeat() {
        if (!heartbeatScheduled) {
            heartbeatScheduled = true;
            mainHandler.postDelayed(heartbeatTask, HEARTBEAT_INTERVAL_MS);
        }
    }

    private void cancelHeartbeat() {
        if (heartbeatScheduled) {
            mainHandler.removeCallbacks(heartbeatTask);
            heartbeatScheduled = false;
        }
    }

    private void cancelPendingFlush(SlotState slot) {
        if (slot.flushScheduled) {
            mainHandler.removeCallbacks(slot.flushTask);
            slot.flushScheduled = false;
        }
    }

    private InputDevice getDevice(int deviceId) {
        if (deviceId < 0) return null;
        if (inputManager != null) {
            InputDevice device = inputManager.getInputDevice(deviceId);
            if (device != null) return device;
        }
        return InputDevice.getDevice(deviceId);
    }

    private SlotState findSlotByDeviceId(int deviceId) {
        if (deviceId < 0) return null;
        for (SlotState s : slots) {
            if (s.deviceId == deviceId) return s;
        }
        return null;
    }

    private SlotState ensureSlot(InputDevice device) {
        if (device == null) return null;
        SlotState existing = findSlotByDeviceId(device.getId());
        if (existing != null) return existing;
        for (SlotState s : slots) {
            if (s.deviceId < 0) {
                s.assignDevice(device);
                notifyConnectionEvent(initialScanning ? null : s.deviceName, null);
                return s;
            }
        }
        return null;
    }

    static boolean isPhysicalGamepad(InputDevice device) {
        if (device == null || device.isVirtual() || device.getId() < 0) return false;
        int sources = device.getSources();
        boolean isGamepad = (sources & InputDevice.SOURCE_GAMEPAD) == InputDevice.SOURCE_GAMEPAD;
        boolean isJoystick = (sources & InputDevice.SOURCE_JOYSTICK) == InputDevice.SOURCE_JOYSTICK;
        if (!isGamepad && !isJoystick) return false;
        if (!isGamepad) {
            boolean hasStick = hasJoystickRange(device, MotionEvent.AXIS_X)
                    && hasJoystickRange(device, MotionEvent.AXIS_Y);
            if (!hasStick && !hasAnyGamepadKey(device)) {
                return false;
            }
        }
        return true;
    }

    private static boolean hasJoystickRange(InputDevice device, int axis) {
        return device.getMotionRange(axis, InputDevice.SOURCE_JOYSTICK) != null
                || device.getMotionRange(axis) != null;
    }

    private static boolean hasAnyGamepadKey(InputDevice device) {
        boolean[] present = device.hasKeys(GAMEPAD_PROBE_KEYS);
        if (present == null) return false;
        for (boolean value : present) {
            if (value) return true;
        }
        return false;
    }

    private static float axisFlat(InputDevice device, int axis) {
        if (device == null) return 0f;
        InputDevice.MotionRange range = device.getMotionRange(axis, InputDevice.SOURCE_JOYSTICK);
        if (range == null) range = device.getMotionRange(axis);
        if (range == null) return 0f;
        float flat = range.getFlat();
        if (!Float.isFinite(flat) || flat <= 0f) return 0f;
        return Math.min(flat, MAX_HARDWARE_FLAT);
    }

    private static float safeTriggerAxis(MotionEvent event, int axis) {
        float value = event.getAxisValue(axis);
        return Float.isFinite(value) ? value : 0f;
    }

    private static float applyTriggerDeadzone(float raw) {
        if (!Float.isFinite(raw) || raw <= TRIGGER_DEADZONE) return 0f;
        if (raw >= 1f) return 1f;
        return (raw - TRIGGER_DEADZONE) / (1f - TRIGGER_DEADZONE);
    }

    static int[] applyRadialDeadzoneAndConvert(float rawX, float rawY, float deadzone) {
        if (!Float.isFinite(rawX)) rawX = 0f;
        if (!Float.isFinite(rawY)) rawY = 0f;
        double dz = Math.max(0.0, Math.min(MAX_HARDWARE_FLAT, deadzone));
        double magnitude = Math.hypot(rawX, rawY);
        if (magnitude <= dz || magnitude <= 1e-6) {
            return new int[]{0, 0};
        }
        double scale = (magnitude - dz) / ((1.0 - dz) * magnitude);
        float outX = clampFloat((float) (rawX * scale), -1f, 1f);
        // Android AXIS_Y / AXIS_RZ: -1 is up, +1 is down. Negate to match XInput (+32767 = up).
        float outY = clampFloat((float) (-rawY * scale), -1f, 1f);
        return new int[]{floatToAxis(outX), floatToAxis(outY)};
    }

    static int floatToAxis(float normalized) {
        if (!Float.isFinite(normalized)) return 0;
        float clamped = clampFloat(normalized, -1f, 1f);
        if (clamped >= 0f) {
            return clamp((int) Math.round(clamped * 32767.0), 0, 32767);
        }
        return clamp((int) Math.round(clamped * 32768.0), -32768, 0);
    }

    static int floatToTrigger(float normalized) {
        if (!Float.isFinite(normalized) || normalized <= 0f) return 0;
        float clamped = Math.min(1f, normalized);
        return clamp((int) Math.round(clamped * 255.0), 0, 255);
    }

    static int mapKeyCodeToButton(int keyCode) {
        return switch (keyCode) {
            case KeyEvent.KEYCODE_DPAD_UP -> BTN_DPAD_UP;
            case KeyEvent.KEYCODE_DPAD_DOWN -> BTN_DPAD_DOWN;
            case KeyEvent.KEYCODE_DPAD_LEFT -> BTN_DPAD_LEFT;
            case KeyEvent.KEYCODE_DPAD_RIGHT -> BTN_DPAD_RIGHT;
            case KeyEvent.KEYCODE_BUTTON_START -> BTN_START;
            case KeyEvent.KEYCODE_BUTTON_SELECT -> BTN_BACK;
            case KeyEvent.KEYCODE_BUTTON_THUMBL -> BTN_LEFT_THUMB;
            case KeyEvent.KEYCODE_BUTTON_THUMBR -> BTN_RIGHT_THUMB;
            case KeyEvent.KEYCODE_BUTTON_L1 -> BTN_LEFT_SHOULDER;
            case KeyEvent.KEYCODE_BUTTON_R1 -> BTN_RIGHT_SHOULDER;
            case KeyEvent.KEYCODE_BUTTON_MODE -> BTN_GUIDE;
            case KeyEvent.KEYCODE_BUTTON_A -> BTN_A;
            case KeyEvent.KEYCODE_BUTTON_B -> BTN_B;
            case KeyEvent.KEYCODE_BUTTON_X -> BTN_X;
            case KeyEvent.KEYCODE_BUTTON_Y -> BTN_Y;
            default -> 0;
        };
    }

    private static boolean isDpadKey(int keyCode) {
        return keyCode == KeyEvent.KEYCODE_DPAD_UP
                || keyCode == KeyEvent.KEYCODE_DPAD_DOWN
                || keyCode == KeyEvent.KEYCODE_DPAD_LEFT
                || keyCode == KeyEvent.KEYCODE_DPAD_RIGHT;
    }

    @SuppressWarnings("deprecation")
    private static boolean vibrateLegacyDevice(InputDevice device, int largeMotor, int smallMotor, int durationMs) {
        try {
            Vibrator vibrator = device.getVibrator();
            if (vibrator == null || !vibrator.hasVibrator()) return false;
            int amplitude = combineMotors(largeMotor, smallMotor, 1.0f);
            if (amplitude <= 0) return false;
            int effectAmp = vibrator.hasAmplitudeControl() ? amplitude : VibrationEffect.DEFAULT_AMPLITUDE;
            vibrator.vibrate(VibrationEffect.createOneShot(durationMs, effectAmp));
            return true;
        } catch (RuntimeException ignored) {
            return false;
        }
    }

    @SuppressWarnings("deprecation")
    private static void cancelLegacyDevice(InputDevice device) {
        try {
            Vibrator vibrator = device.getVibrator();
            if (vibrator != null && vibrator.hasVibrator()) {
                vibrator.cancel();
            }
        } catch (RuntimeException ignored) {
        }
    }

    private boolean hasVibratePermission() {
        try {
            return appContext.checkSelfPermission(Manifest.permission.VIBRATE)
                    == PackageManager.PERMISSION_GRANTED;
        } catch (RuntimeException ignored) {
            return false;
        }
    }

    private Vibrator getPhoneVibrator() {
        if (!hasVibratePermission()) return null;
        try {
            if (Build.VERSION.SDK_INT >= 31) {
                return Api31Rumble.defaultPhoneVibrator(appContext);
            }
            return appContext.getSystemService(Vibrator.class);
        } catch (RuntimeException ignored) {
            return null;
        }
    }

    private boolean vibratePhoneFallback(int largeMotor, int smallMotor, int durationMs) {
        Vibrator vibrator = getPhoneVibrator();
        if (vibrator == null) return false;
        try {
            if (!vibrator.hasVibrator()) return false;
            int amplitude = combineMotors(largeMotor, smallMotor, 0.65f);
            if (amplitude <= 0) return false;
            int effectAmp = vibrator.hasAmplitudeControl() ? amplitude : VibrationEffect.DEFAULT_AMPLITUDE;
            vibrator.vibrate(VibrationEffect.createOneShot(durationMs, effectAmp));
            return true;
        } catch (RuntimeException ignored) {
            return false;
        }
    }

    private void cancelPhoneVibrator() {
        Vibrator vibrator = getPhoneVibrator();
        if (vibrator == null) return;
        try {
            if (vibrator.hasVibrator()) {
                vibrator.cancel();
            }
        } catch (RuntimeException ignored) {
        }
    }

    private static int combineMotors(int largeMotor, int smallMotor, float scale) {
        int peak = Math.max(largeMotor, (smallMotor * 7) / 10);
        if (peak <= 0) return 0;
        return clamp(Math.round(peak * scale), 1, 255);
    }

    private static int clamp(int value, int min, int max) {
        return Math.max(min, Math.min(max, value));
    }

    private static float clampFloat(float value, float min, float max) {
        return Math.max(min, Math.min(max, value));
    }

    @TargetApi(31)
    private static final class Api31Rumble {
        private Api31Rumble() {}

        static boolean vibrate(InputDevice device, int largeMotor, int smallMotor, int durationMs) {
            try {
                VibratorManager manager = device.getVibratorManager();
                if (manager == null) return false;
                int[] ids = manager.getVibratorIds();
                if (ids == null || ids.length == 0) return false;

                CombinedVibration.ParallelCombination combination = CombinedVibration.startParallel();
                boolean added = false;
                if (ids.length >= 2) {
                    if (largeMotor > 0) {
                        Vibrator left = manager.getVibrator(ids[0]);
                        int amp = left.hasAmplitudeControl() ? largeMotor : VibrationEffect.DEFAULT_AMPLITUDE;
                        combination.addVibrator(ids[0], VibrationEffect.createOneShot(durationMs, amp));
                        added = true;
                    }
                    if (smallMotor > 0) {
                        Vibrator right = manager.getVibrator(ids[1]);
                        int amp = right.hasAmplitudeControl() ? smallMotor : VibrationEffect.DEFAULT_AMPLITUDE;
                        combination.addVibrator(ids[1], VibrationEffect.createOneShot(durationMs, amp));
                        added = true;
                    }
                } else {
                    int combined = combineMotors(largeMotor, smallMotor, 1.0f);
                    if (combined > 0) {
                        Vibrator single = manager.getVibrator(ids[0]);
                        int amp = single.hasAmplitudeControl() ? combined : VibrationEffect.DEFAULT_AMPLITUDE;
                        combination.addVibrator(ids[0], VibrationEffect.createOneShot(durationMs, amp));
                        added = true;
                    }
                }
                if (!added) {
                    manager.cancel();
                    return true;
                }
                manager.vibrate(combination.combine());
                return true;
            } catch (RuntimeException ignored) {
                return false;
            }
        }

        static void cancel(InputDevice device) {
            try {
                VibratorManager manager = device.getVibratorManager();
                if (manager != null) {
                    manager.cancel();
                }
            } catch (RuntimeException ignored) {
            }
        }

        static Vibrator defaultPhoneVibrator(Context context) {
            VibratorManager manager = context.getSystemService(VibratorManager.class);
            return manager != null ? manager.getDefaultVibrator() : null;
        }
    }

    private final class SlotState {
        final int slot;
        int deviceId = -1;
        String deviceName = "";
        int sequence;
        boolean connectedSent;

        boolean hasAnalogLTrigger;
        boolean hasAnalogRTrigger;
        boolean hasRightStickZ = true;

        int keyButtons;
        int hatButtons;
        int claimedDownButtons;
        boolean digitalL2;
        boolean digitalR2;
        boolean claimedDownL2;
        boolean claimedDownR2;
        int leftX;
        int leftY;
        int rightX;
        int rightY;
        int analogLeftTrigger;
        int analogRightTrigger;

        int lastSentButtons;
        int lastSentLeftX;
        int lastSentLeftY;
        int lastSentRightX;
        int lastSentRightY;
        int lastSentLeftTrigger;
        int lastSentRightTrigger;
        long lastSendTimeMs;

        boolean flushScheduled;
        Runnable rumbleWatchdog;

        final Runnable flushTask = () -> {
            flushScheduled = false;
            if (!passthroughEnabled || !isSessionActive()) {
                resetAll(false);
                return;
            }
            if (deviceId >= 0 && (inputChanged() || !connectedSent)) {
                emitState(this, true, !connectedSent || isNeutral());
                scheduleHeartbeat();
            }
        };

        SlotState(int slot) {
            this.slot = slot;
        }

        void assignDevice(InputDevice device) {
            clearInputs();
            deviceId = device.getId();
            String rawName = device.getName();
            deviceName = rawName == null ? "" : rawName.trim();
            connectedSent = false;
            refreshCapabilities(device);
        }

        void refreshCapabilities(InputDevice device) {
            if (device == null) return;
            hasAnalogLTrigger = hasJoystickRange(device, MotionEvent.AXIS_LTRIGGER)
                    || hasJoystickRange(device, MotionEvent.AXIS_BRAKE);
            hasAnalogRTrigger = hasJoystickRange(device, MotionEvent.AXIS_RTRIGGER)
                    || hasJoystickRange(device, MotionEvent.AXIS_GAS);
            boolean hasZ = hasJoystickRange(device, MotionEvent.AXIS_Z)
                    || hasJoystickRange(device, MotionEvent.AXIS_RZ);
            boolean hasRx = hasJoystickRange(device, MotionEvent.AXIS_RX)
                    || hasJoystickRange(device, MotionEvent.AXIS_RY);
            hasRightStickZ = hasZ || !hasRx;
        }

        void clearInputs() {
            keyButtons = 0;
            hatButtons = 0;
            digitalL2 = false;
            digitalR2 = false;
            leftX = 0;
            leftY = 0;
            rightX = 0;
            rightY = 0;
            analogLeftTrigger = 0;
            analogRightTrigger = 0;
        }

        void clearDevice() {
            clearInputs();
            claimedDownButtons = 0;
            claimedDownL2 = false;
            claimedDownR2 = false;
            deviceId = -1;
            deviceName = "";
            connectedSent = false;
            hasAnalogLTrigger = false;
            hasAnalogRTrigger = false;
            hasRightStickZ = true;
        }

        int combinedButtons() {
            return (keyButtons | hatButtons) & BTN_KNOWN_MASK;
        }

        int effectiveLeftTrigger() {
            if (analogLeftTrigger > 0 || hasAnalogLTrigger) return analogLeftTrigger;
            return digitalL2 ? 255 : 0;
        }

        int effectiveRightTrigger() {
            if (analogRightTrigger > 0 || hasAnalogRTrigger) return analogRightTrigger;
            return digitalR2 ? 255 : 0;
        }

        boolean isNeutral() {
            return combinedButtons() == 0
                    && leftX == 0 && leftY == 0
                    && rightX == 0 && rightY == 0
                    && effectiveLeftTrigger() == 0
                    && effectiveRightTrigger() == 0;
        }

        boolean inputChanged() {
            return combinedButtons() != lastSentButtons
                    || leftX != lastSentLeftX
                    || leftY != lastSentLeftY
                    || rightX != lastSentRightX
                    || rightY != lastSentRightY
                    || effectiveLeftTrigger() != lastSentLeftTrigger
                    || effectiveRightTrigger() != lastSentRightTrigger;
        }
    }
}
