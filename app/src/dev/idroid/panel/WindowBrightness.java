// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;

import android.app.Activity;
import android.content.SharedPreferences;
import android.view.Window;
import android.view.WindowManager;

/** Overrides only the panel's own window. No WRITE_SETTINGS or global changes. */
final class WindowBrightness {
    static final String GUEST = "windowBrightnessGuest";
    private static final String KEY = "windowBrightness";

    private static final String FOLLOW = "windowBrightnessFollowSystem";

    private static SharedPreferences prefs(Activity a) {
        return a.getSharedPreferences("panel", Activity.MODE_PRIVATE);
    }

    private static void set(Window w, int value) {
        WindowManager.LayoutParams p = w.getAttributes();
        float level = value < 0 ? WindowManager.LayoutParams.BRIGHTNESS_OVERRIDE_NONE
                : Math.max(.04f, value / 100f);
        if (p.screenBrightness == level) return;
        p.screenBrightness = level;
        w.setAttributes(p);
    }

    private static boolean followsSystem(SharedPreferences prefs) {
        // 兼容旧版仅保存自定义亮度的配置。
        return prefs.getBoolean(FOLLOW, !prefs.contains(KEY));
    }

    static void apply(Activity a, int guest) {
        if (guest >= 0 && prefs(a).getBoolean(GUEST, false) && Device.current(a) == Device.PHONE)
            set(a.getWindow(), guest);
        else apply(a);
    }

    static void apply(Activity a) {
        SharedPreferences p = prefs(a);
        set(a.getWindow(), followsSystem(p) ? -1 : p.getInt(KEY, 50));
    }

    // The same choice for a page that draws its own switch and slider (DisplayPage).

    static boolean follows(Activity a) {
        return followsSystem(prefs(a));
    }

    static void follow(Activity a, boolean system) {
        prefs(a).edit().putBoolean(FOLLOW, system).apply();
        apply(a);
    }

    /** The user's own brightness, 0 to 100; it stays known while the system's is followed. */
    static int level(Activity a) {
        return prefs(a).getInt(KEY, 50);
    }

    static void level(Activity a, int value) {
        prefs(a).edit().putInt(KEY, value).apply();
        apply(a);
    }

    /** Dims only the phone window to minimum during external-display OLED blackout, or restores it. */
    static void setBlackout(Activity a, boolean blackout) {
        if (!blackout) {
            apply(a);
            return;
        }
        Window w = a.getWindow();
        WindowManager.LayoutParams p = w.getAttributes();
        if (p.screenBrightness == 0.01f) return;
        p.screenBrightness = 0.01f;
        w.setAttributes(p);
    }
}
