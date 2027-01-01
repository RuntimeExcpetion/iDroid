// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.content.Context;
import android.content.SharedPreferences;

import java.util.Map;
import java.util.TreeMap;

/**
 * The settings that iOS takes only as it boots, as they were at its last boot: how many differ
 * now is what the settings offer a restart for.
 */
final class BootedSettings {
    private static final String PREFS = "booted-settings";

    private BootedSettings() { }

    /** What of the settings a boot reads, each under a name of this class's own. */
    private static Map<String, String> now(Context c) {
        Map<String, String> now = new TreeMap<>();
        SharedPreferences panel = c.getSharedPreferences("panel", Context.MODE_PRIVATE);
        Device device = Device.current(c);
        if (device == Device.PHONE) {
            SharedPreferences display = c.getSharedPreferences(PhoneDisplay.PREFS, Context.MODE_PRIVATE);
            int width = display.getInt(PhoneDisplay.WIDTH, PhoneDisplay.DEFAULT_WIDTH);
            now.put("width", "" + width);
            now.put("scale", "" + display.getInt(PhoneDisplay.SCALE, PhoneDisplay.DEFAULT_SCALE));
            // The iPhone 14's own size stays as it is (PhoneDisplay).
            if (width != PhoneDisplay.IPHONE_14) now.put("immersive", "" + display.getBoolean(PhoneDisplay.IMMERSIVE, false));
            now.put("island", panel.getString(Kernel.DYNAMIC_ISLAND, "off"));
            now.put("lock", "" + panel.getBoolean(LockScreen.LOCK_PREF, false));
            // iOS has the microphone at once, but its camera only as the boot describes it (GuestFiles).
            now.put("camera", !panel.getBoolean(CameraLink.ENABLED, true) ? "off" : MicLink.enabled(c) ? "sound" : "silent");
            now.put("alarms", "" + panel.getBoolean(NativeAlarms.ENABLED, false));
            now.put("home_cores", "" + panel.getBoolean(Kernel.HOME_CORES, false));
        } else if (device == Device.MAC) {
            now.put("orientation", Device.MacOrientation.current(c).name());
            now.put("resolution", Device.MacResolutionCap.current(c).name());
            MacDesktop.Config desktop = MacDesktopPrefs.load(c);
            now.put("desktop", !desktop.enabled ? "off"
                    : desktop.preset + " " + desktop.customWidth + "x" + desktop.customHeight);
        }
        if (device.ios()) now.put("language", AppLanguage.guest(c));
        now.put("tweaks", "" + panel.getBoolean(DaemonClient.TWEAKS_ENABLED + device.model, false));
        now.put("serial", String.valueOf(Kernel.serial(c)));  // the user's own: the first boot makes the default
        if (device != Device.VISION) now.put("refresh", Gpu.RefreshMode.current(c).name());
        now.put("driver", Gpu.DriverMode.current(c).name());
        now.put("turnip", Gpu.TurnipMode.current(c).name());
        now.put("cpu", "" + Gpu.cpuChosen(c));
        return now;
    }

    private static String key(Context c, String name) {
        return Device.current(c).model + "/" + name;
    }

    /** Called as a boot begins, before it reads any of them. */
    static void remember(Context c) {
        SharedPreferences.Editor e = c.getSharedPreferences(PREFS, Context.MODE_PRIVATE).edit();
        now(c).forEach((name, value) -> e.putString(key(c, name), value));
        e.apply();
    }

    /**
     * How many wait for the next boot; 0 where nothing runs. A setting without a record, which a
     * boot by an earlier version leaves, does not count. Not for the main thread: it asks the
     * system whether it runs.
     */
    static int waiting(Context c) {
        if (!Kernel.running(c)) return 0;
        SharedPreferences booted = c.getSharedPreferences(PREFS, Context.MODE_PRIVATE);
        // Asked for once, and forgotten by the boot that does it.
        boolean icons = c.getSharedPreferences("panel", Context.MODE_PRIVATE)
                .getBoolean(IconCache.REBUILD + Device.current(c).model, false);
        int waiting = icons && Kernel.rebuildsIcons(c) ? 1 : 0;
        for (Map.Entry<String, String> setting : now(c).entrySet()) {
            String then = booted.getString(key(c, setting.getKey()), null);
            if (then != null && !then.equals(setting.getValue())) ++waiting;
        }
        return waiting;
    }
}
