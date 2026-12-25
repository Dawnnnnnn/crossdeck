package cn.crossdesk.mobile;

import android.app.Activity;
import android.content.SharedPreferences;
import android.content.pm.ActivityInfo;
import android.content.res.Configuration;

final class RemoteOrientation {
    enum Mode { AUTO, LANDSCAPE, PORTRAIT }

    private static final String AUTO_ROTATE = "autoRotate";
    private static final String LOCKED_LANDSCAPE = "lockedLandscape";

    static boolean enabled(SharedPreferences profile, SharedPreferences global) {
        // Older versions only stored a global landscape lock, including for device profiles.
        return profile.getBoolean(AUTO_ROTATE, !global.getBoolean("autoLandscape", false));
    }

    private static boolean lockedLandscape(SharedPreferences profile, SharedPreferences global) {
        // A saved autoRotate=false had no direction. Only the older explicit landscape option implies landscape.
        return profile.getBoolean(LOCKED_LANDSCAPE,
                !profile.contains(AUTO_ROTATE) && global.getBoolean("autoLandscape", false));
    }

    static Mode mode(SharedPreferences profile, SharedPreferences global) {
        if (enabled(profile, global)) return Mode.AUTO;
        return lockedLandscape(profile, global) ? Mode.LANDSCAPE : Mode.PORTRAIT;
    }

    static void setMode(SharedPreferences profile, Mode mode) {
        Mode target = mode == null ? Mode.AUTO : mode;
        profile.edit()
                .putBoolean(AUTO_ROTATE, target == Mode.AUTO)
                .putBoolean(LOCKED_LANDSCAPE, target == Mode.LANDSCAPE)
                .apply();
    }

    static Mode flipOrientation(Activity activity, SharedPreferences profile, SharedPreferences global) {
        Mode current = mode(profile, global);
        Mode next;
        if (current == Mode.LANDSCAPE) {
            next = Mode.PORTRAIT;
        } else if (current == Mode.PORTRAIT) {
            next = Mode.LANDSCAPE;
        } else {
            next = isLandscape(activity) ? Mode.PORTRAIT : Mode.LANDSCAPE;
        }
        setMode(profile, next);
        return next;
    }

    static String[] modeLabels() {
        return new String[]{L10n.tr("自动"), L10n.tr("横屏"), L10n.tr("竖屏")};
    }

    static void copyDefaults(SharedPreferences global, SharedPreferences.Editor profile) {
        profile.putBoolean(AUTO_ROTATE, enabled(global, global))
                .putBoolean(LOCKED_LANDSCAPE, lockedLandscape(global, global));
    }

    private static boolean isLandscape(Activity activity) {
        return activity.getResources().getConfiguration().orientation == Configuration.ORIENTATION_LANDSCAPE;
    }

    static void setEnabled(Activity activity, SharedPreferences profile, boolean enabled) {
        SharedPreferences.Editor edit = profile.edit().putBoolean(AUTO_ROTATE, enabled);
        if (!enabled) edit.putBoolean(LOCKED_LANDSCAPE, isLandscape(activity));
        edit.apply();
    }

    static void apply(Activity activity, SharedPreferences profile, SharedPreferences global, boolean fullScreenPhone) {
        int orientation;
        if (!fullScreenPhone) {
            orientation = ActivityInfo.SCREEN_ORIENTATION_FULL_USER;
        } else {
            Mode current = mode(profile, global);
            if (current == Mode.AUTO) {
                // Rotate this session independently of the phone's rotation lock.
                orientation = ActivityInfo.SCREEN_ORIENTATION_FULL_SENSOR;
            } else if (current == Mode.LANDSCAPE) {
                orientation = ActivityInfo.SCREEN_ORIENTATION_SENSOR_LANDSCAPE;
            } else {
                orientation = ActivityInfo.SCREEN_ORIENTATION_SENSOR_PORTRAIT;
            }
        }
        if (activity.getRequestedOrientation() != orientation) activity.setRequestedOrientation(orientation);
    }
}
