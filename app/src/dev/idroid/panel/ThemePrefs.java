// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.content.Context;
import android.content.SharedPreferences;
import android.content.res.Configuration;

/**
 * User-selected appearance. The framework activities are not AppCompat, so an explicit
 * light/dark choice is applied by overriding the activity configuration in
 * {@link #wrap(Context)}; resource qualifiers and {@code getColor()} then agree.
 */
final class ThemePrefs {
    static final int SYSTEM = 0;
    static final int LIGHT = 1;
    static final int DARK = 2;

    private static final String PREFS = "panel";
    private static final String KEY = "ui_mode";

    private ThemePrefs() {
    }

    static int mode(Context context) {
        return WatchSettings.mode(context, KEY, SYSTEM);
    }

    static void setMode(Context context, int mode) {
        prefs(context).edit().putInt(KEY, mode).apply();
    }

    static boolean isDark(Context context) {
        return isDark(context, mode(context));
    }

    /** The system's own light or dark is the application's: an activity's is what {@link #wrap} made it. */
    static boolean isDark(Context context, int mode) {
        if (mode != SYSTEM) return mode == DARK;
        int night = context.getApplicationContext().getResources().getConfiguration().uiMode
                & Configuration.UI_MODE_NIGHT_MASK;
        return night == Configuration.UI_MODE_NIGHT_YES;
    }

    static Context wrap(Context base) {
        int mode = mode(base);
        if (mode == SYSTEM) return base;

        // Start from an empty override so density, screen size, keyboard and other
        // configuration changes keep propagating from the system/base context.
        Configuration override = new Configuration();
        int baseUiMode = base.getResources().getConfiguration().uiMode;
        override.uiMode = (baseUiMode & Configuration.UI_MODE_TYPE_MASK)
                | (mode == LIGHT ? Configuration.UI_MODE_NIGHT_NO : Configuration.UI_MODE_NIGHT_YES);
        return base.createConfigurationContext(override);
    }

    private static SharedPreferences prefs(Context context) {
        return context.getSharedPreferences(PREFS, Context.MODE_PRIVATE);
    }
}
