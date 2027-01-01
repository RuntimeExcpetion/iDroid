# SPDX-License-Identifier: GPL-3.0-or-later

from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
BT_POWER = ROOT / "app/src/dev/idroid/panel/BluetoothPower.java"

STUBS = {
    "android/Manifest.java": """
package android;
public final class Manifest {
    public static final class permission {
        public static final String BLUETOOTH_SCAN = "android.permission.BLUETOOTH_SCAN";
        public static final String BLUETOOTH_CONNECT = "android.permission.BLUETOOTH_CONNECT";
    }
}
""",
    "android/app/Activity.java": """
package android.app;
import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.content.pm.PackageManager;
public class Activity extends Context {
    public boolean throwOnRegister;
    public boolean throwOnUnregister;
    public int registerCalls;
    public int unregisterCalls;
    public boolean isFinishing() { return false; }
    public boolean isDestroyed() { return false; }
    public String getPackageName() { return "dev.idroid.panel"; }
    public PackageManager getPackageManager() { return new PackageManager(); }
    public void requestPermissions(String[] p, int req) {}
    public void startActivityForResult(Intent i, int req) {}
    public void startActivity(Intent i) {}
    public boolean shouldShowRequestPermissionRationale(String p) { return false; }
    @Override public Intent registerReceiver(BroadcastReceiver r, IntentFilter f) {
        registerCalls++;
        if (throwOnRegister) throw new SecurityException("register denied");
        return null;
    }
    @Override public Intent registerReceiver(BroadcastReceiver r, IntentFilter f, int flags) {
        return registerReceiver(r, f);
    }
    @Override public void unregisterReceiver(BroadcastReceiver r) {
        unregisterCalls++;
        if (throwOnUnregister) throw new IllegalArgumentException("not registered");
    }
}
""",
    "android/bluetooth/BluetoothAdapter.java": """
package android.bluetooth;
public class BluetoothAdapter {
    public static final String ACTION_STATE_CHANGED = "android.bluetooth.adapter.action.STATE_CHANGED";
    public static final String ACTION_REQUEST_ENABLE = "android.bluetooth.adapter.action.REQUEST_ENABLE";
    public static final int STATE_OFF = 10;
    public int getState() { return 12; }
}
""",
    "android/content/BroadcastReceiver.java": """
package android.content;
public abstract class BroadcastReceiver {
    public abstract void onReceive(Context context, Intent intent);
}
""",
    "android/content/Context.java": """
package android.content;
public class Context {
    public static final int RECEIVER_EXPORTED = 2;
    public Intent registerReceiver(BroadcastReceiver r, IntentFilter f) { return null; }
    public Intent registerReceiver(BroadcastReceiver r, IntentFilter f, int flags) { return null; }
    public void unregisterReceiver(BroadcastReceiver r) {}
}
""",
    "android/content/DialogInterface.java": """
package android.content;
public interface DialogInterface {
    interface OnClickListener {
        void onClick(DialogInterface d, int which);
    }
}
""",
    "android/content/Intent.java": """
package android.content;
import android.content.pm.PackageManager;
import android.net.Uri;
public class Intent {
    private final String action;
    public Intent(String action) { this.action = action; }
    public Intent(String action, Uri uri) { this.action = action; }
    public String getAction() { return action; }
    public Object resolveActivity(PackageManager pm) { return null; }
}
""",
    "android/content/IntentFilter.java": """
package android.content;
public class IntentFilter {
    public IntentFilter(String action) {}
}
""",
    "android/content/pm/PackageManager.java": """
package android.content.pm;
public class PackageManager {}
""",
    "android/net/Uri.java": """
package android.net;
public class Uri {
    public static Uri fromParts(String s, String ssp, String f) { return new Uri(); }
}
""",
    "android/os/Build.java": """
package android.os;
public class Build {
    public static final class VERSION {
        public static final int SDK_INT = 35;
    }
}
""",
    "android/os/SystemClock.java": """
package android.os;
public class SystemClock {
    public static long elapsedRealtime() { return 1000L; }
}
""",
    "android/provider/Settings.java": """
package android.provider;
public class Settings {
    public static final String ACTION_APPLICATION_DETAILS_SETTINGS = "settings";
}
""",
    "android/R.java": """
package android;
public final class R {
    public static final class string {
        public static final int cancel = 1;
    }
}
""",
    "dev/idroid/panel/R.java": """
package dev.idroid.panel;
public final class R {
    public static final class string {
        public static final int bluetooth_permission_off = 1;
        public static final int settings_title = 2;
    }
}
""",
    "dev/idroid/panel/BluetoothDiscovery.java": """
package dev.idroid.panel;
final class BluetoothDiscovery {
    static final class AudioPeers<T> {
        void clear() {}
        void input(long now) {}
    }
}
""",
    "dev/idroid/panel/BluetoothLink.java": """
package dev.idroid.panel;
import android.app.Activity;
import android.bluetooth.BluetoothAdapter;
final class BluetoothLink {
    static BluetoothLink lastOpened;
    int closeCalls;
    static BluetoothLink open(Activity a, Runnable powerOn, Runnable reconcile, BluetoothPairing pairing) {
        lastOpened = new BluetoothLink();
        return lastOpened;
    }
    static Object scanner(Activity a) { return new Object(); }
    static boolean permitted(Activity a) { return true; }
    static BluetoothAdapter adapter(Activity a) { return new BluetoothAdapter(); }
    void close() { closeCalls++; }
    void input() {}
    void accessResult(boolean ok) {}
}
""",
    "dev/idroid/panel/BluetoothPairing.java": """
package dev.idroid.panel;
import android.app.Activity;
final class BluetoothPairing {
    final BluetoothDiscovery.AudioPeers<Object> audio = new BluetoothDiscovery.AudioPeers<>();
    BluetoothPairing(Activity a) {}
    void focus(boolean fg) {}
    void stopCarInquiry() {}
    void stop() {}
}
""",
    "dev/idroid/panel/Device.java": """
package dev.idroid.panel;
import android.content.Context;
enum Device {
    PHONE;
    static Device current(Context c) { return PHONE; }
}
""",
    "dev/idroid/panel/Dialogs.java": """
package dev.idroid.panel;
import android.content.Context;
import android.content.DialogInterface;
final class Dialogs {
    static Builder builder(Context c) { return new Builder(); }
    static class Builder {
        Builder setMessage(int id) { return this; }
        Builder setNegativeButton(int id, DialogInterface.OnClickListener l) { return this; }
        Builder setPositiveButton(int id, DialogInterface.OnClickListener l) { return this; }
        void show() {}
    }
}
""",
    "dev/idroid/panel/HomeReady.java": """
package dev.idroid.panel;
import android.content.Context;
final class HomeReady {
    static boolean isSince(Context c, long ms) { return false; }
}
""",
    "dev/idroid/panel/Installer.java": """
package dev.idroid.panel;
import android.content.Context;
final class Installer {
    static void quickAction(Context c, byte action) {}
}
""",
    "dev/idroid/panel/Kernel.java": """
package dev.idroid.panel;
final class Kernel {
    static int generation() { return 1; }
}
""",
}

HARNESS = """
package dev.idroid.panel;

import android.app.Activity;

public class BluetoothPowerReceiverHarness {
    public static void main(String[] args) {
        Activity activity = new Activity();
        BluetoothPower power = new BluetoothPower(activity);

        // 1. If registerReceiver throws, opened link must be closed immediately and stop() must not crash.
        activity.throwOnRegister = true;
        boolean threw = false;
        try {
            power.focus(true);
        } catch (SecurityException expected) {
            threw = true;
        }
        if (!threw) throw new AssertionError("expected SecurityException from registerReceiver");
        BluetoothLink leaked = BluetoothLink.lastOpened;
        if (leaked == null || leaked.closeCalls != 1) {
            throw new AssertionError("expected opened link closed on registerReceiver failure");
        }
        power.stop();
        if (activity.unregisterCalls != 0) {
            throw new AssertionError("must not unregister receiver that never registered");
        }

        // 2. Normal focus(true) -> focus(false) registers once, unregisters once, and closes link once.
        activity.throwOnRegister = false;
        power.focus(true);
        BluetoothLink live = BluetoothLink.lastOpened;
        if (live.closeCalls != 0) throw new AssertionError("live link should remain open");
        power.focus(false);
        if (activity.unregisterCalls != 1) throw new AssertionError("expected 1 unregister call");
        if (live.closeCalls != 1) throw new AssertionError("expected live link closed once");

        // 3. If unregisterReceiver throws IllegalArgumentException, closeLink must still close link.
        activity.throwOnUnregister = true;
        power.focus(true);
        BluetoothLink second = BluetoothLink.lastOpened;
        power.stop();
        if (second.closeCalls != 1) {
            throw new AssertionError("expected link closed even when unregisterReceiver throws");
        }
        // Calling stop() again is a no-op and does not double-close.
        power.stop();
        if (second.closeCalls != 1) throw new AssertionError("unexpected double close");
    }
}
"""


class BluetoothPowerReceiverTest(unittest.TestCase):
    def test_bluetooth_power_receiver_cleanup(self):
        javac = shutil.which("javac")
        java = shutil.which("java")
        self.assertIsNotNone(javac, "javac not found")
        self.assertIsNotNone(java, "java not found")
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp) / "src"
            classes = Path(tmp) / "classes"
            classes.mkdir()
            for rel, content in STUBS.items():
                path = src / rel
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_text(content, encoding="utf-8")
            harness = src / "dev/idroid/panel/BluetoothPowerReceiverHarness.java"
            harness.parent.mkdir(parents=True, exist_ok=True)
            harness.write_text(HARNESS, encoding="utf-8")
            sources = [str(p) for p in src.rglob("*.java")] + [str(BT_POWER)]
            compile_res = subprocess.run(
                [javac, "--release", "8", "-encoding", "UTF-8", "-Xlint:-options", "-nowarn",
                 "-d", str(classes), *sources],
                capture_output=True, text=True,
            )
            self.assertEqual(compile_res.returncode, 0, compile_res.stderr)
            run_res = subprocess.run(
                [java, "-cp", str(classes), "dev.idroid.panel.BluetoothPowerReceiverHarness"],
                capture_output=True, text=True,
            )
            self.assertEqual(run_res.returncode, 0, run_res.stderr + run_res.stdout)


if __name__ == "__main__":
    unittest.main()
