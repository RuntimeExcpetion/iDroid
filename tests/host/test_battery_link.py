# SPDX-License-Identifier: GPL-3.0-or-later
"""Verify BatteryLink sends battery records first and skips empty connects."""

from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
PANEL = ROOT / "app/src/dev/idroid/panel"

STUBS = {
    "android.content.Context": """
        public static final int RECEIVER_NOT_EXPORTED = 4;
        public java.io.File filesDir = new java.io.File(".");
        public final android.os.BatteryManager bm = new android.os.BatteryManager();
        public android.content.Intent stickyBattery;
        public Context getApplicationContext() { return this; }
        public java.io.File getFilesDir() { return filesDir; }
        public android.content.Intent registerReceiver(BroadcastReceiver r, IntentFilter f) {
            return r == null ? stickyBattery : null;
        }
        public android.content.Intent registerReceiver(BroadcastReceiver r, IntentFilter f, int flags) {
            return r == null ? stickyBattery : null;
        }
        public <T> T getSystemService(Class<T> type) {
            return type == android.os.BatteryManager.class ? type.cast(bm) : null;
        }
    """,
    "android.content.BroadcastReceiver": """
        public abstract void onReceive(Context context, Intent intent);
    """,
    "android.content.IntentFilter": "public IntentFilter(String action) {}",
    "android.content.Intent": """
        public static final String ACTION_BATTERY_CHANGED = "android.intent.action.BATTERY_CHANGED";
        public java.util.Map<String, Integer> ints = new java.util.HashMap<>();
        public int getIntExtra(String name, int fallback) {
            return ints.getOrDefault(name, fallback);
        }
        public boolean getBooleanExtra(String name, boolean fallback) { return fallback; }
    """,
    "android.os.BatteryManager": """
        public static final String EXTRA_LEVEL = "level";
        public static final String EXTRA_SCALE = "scale";
        public static final String EXTRA_STATUS = "status";
        public static final String EXTRA_PLUGGED = "plugged";
        public static final String EXTRA_PRESENT = "present";
        public static final String EXTRA_TEMPERATURE = "temperature";
        public static final String EXTRA_VOLTAGE = "voltage";
        public static final String EXTRA_CYCLE_COUNT = "cycle_count";
        public static final int BATTERY_STATUS_UNKNOWN = 1;
        public static final int BATTERY_STATUS_CHARGING = 2;
        public static final int BATTERY_STATUS_DISCHARGING = 3;
        public static final int BATTERY_PROPERTY_CURRENT_NOW = 2;
        public static final int BATTERY_PROPERTY_CHARGE_COUNTER = 1;
        public int getIntProperty(int id) { return 0; }
    """,
    "android.os.Build": """
        public static class VERSION { public static int SDK_INT = 35; }
    """,
    "android.os.Process": "public static int myUid() { return 1000; }",
    "android.net.Credentials": """
        private final int uid;
        public Credentials(int uid) { this.uid = uid; }
        public int getUid() { return uid; }
    """,
    "android.net.LocalSocketAddress": """
        public enum Namespace { FILESYSTEM }
        public LocalSocketAddress(String name, Namespace ns) {}
    """,
    "android.net.LocalSocket": """
        public static final Object gate = new Object();
        public static int connectAttempts;
        public static boolean failConnect;
        public static boolean holdConnect;
        public static boolean parkedInConnect;
        public static final java.util.List<byte[]> writes =
                java.util.Collections.synchronizedList(new java.util.ArrayList<>());
        private volatile boolean closed;
        private final java.io.ByteArrayOutputStream out = new java.io.ByteArrayOutputStream() {
            @Override public synchronized void flush() {
                byte[] data = toByteArray();
                if (data.length > 0) writes.add(data);
                reset();
            }
        };
        private final java.io.InputStream in = new java.io.InputStream() {
            @Override public synchronized int read() throws java.io.IOException {
                while (!closed) {
                    try { wait(50); } catch (InterruptedException e) { return -1; }
                }
                return -1;
            }
        };
        public void connect(LocalSocketAddress addr) throws java.io.IOException {
            synchronized (gate) {
                ++connectAttempts;
                parkedInConnect = true;
                gate.notifyAll();
                try {
                    while (holdConnect) {
                        try { gate.wait(); } catch (InterruptedException e) {
                            throw new java.io.IOException("interrupted", e);
                        }
                    }
                    if (failConnect) throw new java.io.IOException("not ready");
                } finally {
                    parkedInConnect = false;
                    gate.notifyAll();
                }
            }
        }
        public Credentials getPeerCredentials() { return new Credentials(1000); }
        public java.io.OutputStream getOutputStream() { return out; }
        public java.io.InputStream getInputStream() { return in; }
        public void shutdownInput() throws java.io.IOException {}
        public void shutdownOutput() throws java.io.IOException {}
        @Override public synchronized void close() throws java.io.IOException {
            closed = true;
            notifyAll();
        }
    """,
    "android.util.Log": """
        public static int w(String tag, String msg, Throwable t) { return 0; }
    """,
    "dev.idroid.panel.Device": """
        PHONE(true), WATCH(false), MAC(false);
        static volatile Device active = PHONE;
        private final boolean isIos;
        Device(boolean isIos) { this.isIos = isIos; }
        boolean ios() { return isIos; }
        static Device current(android.content.Context c) { return active; }
        java.io.File home(android.content.Context c) { return c.getFilesDir(); }
    """,
    "dev.idroid.panel.LocationLink": "static final int MAGIC = 0x434c4449;",
    "dev.idroid.panel.BootWait": "static long retryDelayMs(int attempt, long base) { return 50; }",
}

DRIVER = """package dev.idroid.panel;
import android.content.Context;
import android.content.Intent;
import android.net.LocalSocket;
import android.os.BatteryManager;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;

public class BatteryLinkReplay {
    static final int BATTERY_MAGIC = 0x54424449;

    static void check(boolean ok, String msg) {
        if (!ok) throw new AssertionError(msg);
    }

    static byte[] locationRecord(double lat) {
        ByteBuffer b = ByteBuffer.allocate(16).order(ByteOrder.LITTLE_ENDIAN);
        b.putInt(LocationLink.MAGIC);
        b.putDouble(lat);
        b.putInt(1);
        return b.array();
    }

    static Intent batteryIntent(int level) {
        Intent i = new Intent();
        i.ints.put(BatteryManager.EXTRA_LEVEL, level);
        i.ints.put(BatteryManager.EXTRA_SCALE, 100);
        i.ints.put(BatteryManager.EXTRA_STATUS, BatteryManager.BATTERY_STATUS_DISCHARGING);
        return i;
    }

    static byte[] waitForWrite(int count) throws Exception {
        for (int i = 0; i < 200; i++) {
            if (LocalSocket.writes.size() >= count) return LocalSocket.writes.get(count - 1);
            Thread.sleep(10);
        }
        throw new AssertionError("timed out waiting for write " + count + ", got " + LocalSocket.writes.size());
    }

    public static void main(String[] args) throws Exception {
        try {
            runChecks();
            System.out.println("BatteryLinkReplay: ok");
            System.exit(0);
        } catch (Throwable t) {
            t.printStackTrace(System.err);
            System.exit(1);
        }
    }

    static void runChecks() throws Exception {
        Context app = new Context();
        // 1. On watchOS, a queued location record is filtered out and must not trigger a 0-byte connect.
        Device.active = Device.WATCH;
        LocalSocket.failConnect = true;
        BatteryLink.post(app, locationRecord(31.2));
        app.stickyBattery = null;
        BatteryLink.start(app);
        Thread.sleep(150);
        check(LocalSocket.connectAttempts == 0,
                "filtered location record on Watch must not connect battery.sock (attempts="
                        + LocalSocket.connectAttempts + ")");

        // 2. Now switch to iOS and deliver battery AFTER location was inserted into `last`.
        // Hold the first connect attempt in LocalSocket.connect() so battery is guaranteed to be
        // inserted after location was popped and before reconnect runs (no timing race).
        Device.active = Device.PHONE;
        synchronized (LocalSocket.gate) {
            LocalSocket.failConnect = true;
            LocalSocket.holdConnect = true;
        }
        BatteryLink.post(app, locationRecord(31.3));
        synchronized (LocalSocket.gate) {
            long deadline = System.currentTimeMillis() + 5000;
            while (!LocalSocket.parkedInConnect || LocalSocket.connectAttempts < 1) {
                long left = deadline - System.currentTimeMillis();
                check(left > 0, "timed out waiting for first iOS connect attempt");
                LocalSocket.gate.wait(left);
            }
        }
        java.lang.reflect.Method pub = BatteryLink.class.getDeclaredMethod("publish", Intent.class);
        pub.setAccessible(true);
        java.lang.reflect.Field instField = BatteryLink.class.getDeclaredField("instance");
        instField.setAccessible(true);
        BatteryLink inst = (BatteryLink) instField.get(null);
        // Insert battery record into `last` while attempt #1 is parked, then fail attempt #1 so
        // lost(null) re-marks both cached records fresh for reconnect attempt #2.
        pub.invoke(inst, batteryIntent(77));
        synchronized (LocalSocket.gate) {
            LocalSocket.holdConnect = false;
            LocalSocket.gate.notifyAll();
            long deadline = System.currentTimeMillis() + 5000;
            while (LocalSocket.parkedInConnect) {
                long left = deadline - System.currentTimeMillis();
                check(left > 0, "timed out waiting for first connect attempt to fail");
                LocalSocket.gate.wait(left);
            }
            LocalSocket.failConnect = false;
        }
        BatteryLink.poke();

        byte[] first = waitForWrite(1);
        check(first.length == 56, "expected 40-byte battery + 16-byte location, got " + first.length);
        ByteBuffer buf = ByteBuffer.wrap(first).order(ByteOrder.LITTLE_ENDIAN);
        int firstMagic = buf.getInt(0);
        int secondMagic = buf.getInt(40);
        check(firstMagic == BATTERY_MAGIC,
                "battery record must be sent before location, got first magic 0x"
                        + Integer.toHexString(firstMagic));
        check(secondMagic == LocationLink.MAGIC,
                "location record must follow battery record, got second magic 0x"
                        + Integer.toHexString(secondMagic));
        check(buf.getInt(4) == 77, "expected battery level 77, got " + buf.getInt(4));

        // 3. Reconnect after losing the socket must preserve battery-first order.
        java.lang.reflect.Field sockField = BatteryLink.class.getDeclaredField("socket");
        sockField.setAccessible(true);
        LocalSocket live = (LocalSocket) sockField.get(inst);
        live.close();
        byte[] second = waitForWrite(2);
        check(second.length == 56, "expected 56 bytes on reconnect, got " + second.length);
        ByteBuffer buf2 = ByteBuffer.wrap(second).order(ByteOrder.LITTLE_ENDIAN);
        check(buf2.getInt(0) == BATTERY_MAGIC && buf2.getInt(40) == LocationLink.MAGIC,
                "reconnect must keep battery before location");
    }
}
"""


class BatteryLinkTest(unittest.TestCase):
    def test_battery_order_and_empty_connect(self):
        with tempfile.TemporaryDirectory() as tmp:
            folder = Path(tmp)
            abstracts = {"BroadcastReceiver"}
            enums = {"Device"}
            base = {"LocalSocket": " implements java.io.Closeable"}
            for qualified, body in STUBS.items():
                package, name = qualified.rsplit(".", 1)
                kind = "abstract class" if name in abstracts else "enum" if name in enums else "class"
                (folder / (name + ".java")).write_text(
                    f"package {package}; public {kind} {name}{base.get(name, '')} {{{body}}}\n"
                )
            (folder / "BatteryLinkReplay.java").write_text(DRIVER)
            sources = [PANEL / "BatteryLink.java", PANEL / "LocalSocketInput.java"]
            subprocess.run(
                ["javac", "--release", "8", "-Xlint:-options", "-d", tmp, *folder.glob("*.java"), *sources],
                check=True,
            )
            subprocess.run(
                ["java", "-cp", tmp, "dev.idroid.panel.BatteryLinkReplay"],
                check=True,
                timeout=15,
            )
