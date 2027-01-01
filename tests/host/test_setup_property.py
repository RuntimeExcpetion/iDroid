#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Host test for Setup.readProperty() helper stream cleanup and process reaping."""

from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
SETUP_JAVA = ROOT / "app/src/dev/idroid/panel/Setup.java"
BYTE_SIZE_JAVA = ROOT / "app/src/dev/idroid/panel/ByteSize.java"

STUBS = {
    "android/app/Activity.java": """\
// SPDX-License-Identifier: GPL-3.0-or-later
package android.app;
import android.content.Context;
import android.content.Intent;
public class Activity extends Context {
    public void startActivity(Intent i) {}
}
""",
    "android/app/ActivityManager.java": """\
// SPDX-License-Identifier: GPL-3.0-or-later
package android.app;
public class ActivityManager {
    public static class MemoryInfo { public long totalMem; }
    public void getMemoryInfo(MemoryInfo out) {}
}
""",
    "android/content/ContentResolver.java": """\
// SPDX-License-Identifier: GPL-3.0-or-later
package android.content;
public class ContentResolver {}
""",
    "android/content/Context.java": """\
// SPDX-License-Identifier: GPL-3.0-or-later
package android.content;
import android.content.pm.PackageManager;
public class Context {
    public static final int MODE_PRIVATE = 0;
    public SharedPreferences getSharedPreferences(String name, int mode) { return null; }
    public ContentResolver getContentResolver() { return new ContentResolver(); }
    public String getPackageName() { return "dev.idroid.panel"; }
    public <T> T getSystemService(Class<T> c) { return null; }
    public String getString(int id, Object... args) { return ""; }
    public PackageManager getPackageManager() { return null; }
}
""",
    "android/content/Intent.java": """\
// SPDX-License-Identifier: GPL-3.0-or-later
package android.content;
import android.net.Uri;
public class Intent {
    public Intent(String action) {}
    public Intent(String action, Uri uri) {}
}
""",
    "android/content/SharedPreferences.java": """\
// SPDX-License-Identifier: GPL-3.0-or-later
package android.content;
public interface SharedPreferences {
    interface Editor {
        Editor putBoolean(String k, boolean v);
        Editor remove(String k);
        void apply();
    }
    boolean getBoolean(String k, boolean def);
    Editor edit();
}
""",
    "android/content/pm/PackageManager.java": """\
// SPDX-License-Identifier: GPL-3.0-or-later
package android.content.pm;
public class PackageManager {}
""",
    "android/net/Uri.java": """\
// SPDX-License-Identifier: GPL-3.0-or-later
package android.net;
public class Uri {
    public static Uri parse(String s) { return new Uri(); }
}
""",
    "android/os/Build.java": """\
// SPDX-License-Identifier: GPL-3.0-or-later
package android.os;
public class Build {
    public static class VERSION { public static int SDK_INT = 35; }
    public static final String[] SUPPORTED_64_BIT_ABIS = {"arm64-v8a"};
}
""",
    "android/os/PowerManager.java": """\
// SPDX-License-Identifier: GPL-3.0-or-later
package android.os;
public class PowerManager {
    public boolean isIgnoringBatteryOptimizations(String pkg) { return true; }
}
""",
    "android/os/StatFs.java": """\
// SPDX-License-Identifier: GPL-3.0-or-later
package android.os;
public class StatFs {
    public StatFs(String path) {}
    public long getAvailableBytes() { return 0L; }
}
""",
    "android/provider/Settings.java": """\
// SPDX-License-Identifier: GPL-3.0-or-later
package android.provider;
import android.content.ContentResolver;
public class Settings {
    public static final class Global {
        public static final String DEVELOPMENT_SETTINGS_ENABLED = "development_settings_enabled";
        public static String getString(ContentResolver r, String name) { return null; }
        public static int getInt(ContentResolver r, String name, int def) { return def; }
    }
    public static final String ACTION_REQUEST_IGNORE_BATTERY_OPTIMIZATIONS = "a";
    public static final String ACTION_IGNORE_BATTERY_OPTIMIZATION_SETTINGS = "b";
    public static final String ACTION_SETTINGS = "c";
}
""",
    "android/system/ErrnoException.java": """\
// SPDX-License-Identifier: GPL-3.0-or-later
package android.system;
public class ErrnoException extends Exception {
    private static final long serialVersionUID = 1L;
    public int errno;
}
""",
    "android/system/Os.java": """\
// SPDX-License-Identifier: GPL-3.0-or-later
package android.system;
public class Os {
    public static long sysconf(int name) { return 4096L; }
    public static StructUtsname uname() { return new StructUtsname(); }
    public static int prctl(int o, long a2, long a3, long a4, long a5) throws ErrnoException { return 0; }
}
""",
    "android/system/OsConstants.java": """\
// SPDX-License-Identifier: GPL-3.0-or-later
package android.system;
public class OsConstants {
    public static final int _SC_PAGESIZE = 30;
    public static final int EINVAL = 22;
}
""",
    "android/system/StructUtsname.java": """\
// SPDX-License-Identifier: GPL-3.0-or-later
package android.system;
public class StructUtsname {
    public String release = "6.1.0";
}
""",
    "dev/idroid/panel/BatteryPrompt.java": """\
// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;
final class BatteryPrompt {
    static final class LaunchDecision {
        boolean clearDismissed;
        boolean showPrompt;
    }
    static LaunchDecision onLaunch(boolean u, boolean d, boolean s, boolean w) {
        return new LaunchDecision();
    }
}
""",
    "dev/idroid/panel/Device.java": """\
// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;
import android.content.Context;
enum Device {
    PHONE, MAC;
    final long storageNeeded = 0L;
    final long storageNeededLocal = 0L;
    static Device current(Context c) { return PHONE; }
    static Device[] listed() { return values(); }
    boolean installed(Context c) { return false; }
    boolean ios() { return this == PHONE; }
    String name = "iPhone";
}
""",
    "dev/idroid/panel/FirmwareDownload.java": """\
// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;
import android.content.Context;
final class FirmwareDownload {
    static long total(Context c) { return 0L; }
    static long have(Context c) { return 0L; }
    static boolean hasDownload(Context c) { return false; }
}
""",
    "dev/idroid/panel/Kernel.java": """\
// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;
import android.content.Context;
import java.io.File;
final class Kernel {
    static File home(Context c) { return new File("."); }
    static boolean hasFirmware(Context c) { return false; }
}
""",
    "dev/idroid/panel/PhantomGuide.java": """\
// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;
final class PhantomGuide {
    static boolean computerOnly(int sdk) { return false; }
}
""",
    "dev/idroid/panel/R.java": """\
// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;
public final class R {
    public static final class string {
        public static final int minutes = 1;
        public static final int hours_minutes = 2;
        public static final int firmware_resume = 3;
        public static final int firmware_download = 4;
        public static final int firmware_waiting_wifi = 5;
    }
}
""",
    "dev/idroid/panel/WatchActivity.java": """\
// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;
final class WatchActivity {
    static boolean companion;
}
""",
}

DRIVER = """\
// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;

import java.io.ByteArrayInputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.nio.charset.StandardCharsets;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.concurrent.atomic.AtomicInteger;

public class SetupPropertyTest {
    private static void check(boolean ok, String msg) {
        if (!ok) throw new AssertionError("FAIL: " + msg);
    }

    static final class FakeProcess extends Process {
        final InputStream in;
        final InputStream err;
        final OutputStream out;
        final AtomicBoolean inClosed = new AtomicBoolean();
        final AtomicBoolean errClosed = new AtomicBoolean();
        final AtomicBoolean outClosed = new AtomicBoolean();
        final AtomicInteger destroyCount = new AtomicInteger();
        final AtomicInteger destroyForciblyCount = new AtomicInteger();
        final AtomicInteger waitForCount = new AtomicInteger();
        volatile boolean alive = true;
        volatile boolean ignoreDestroy;
        volatile boolean throwInterruptOnFirstWait;
        volatile long firstWaitTimeoutMs = -1;
        volatile boolean forceAliveAfterForcible;
        private int exitCode;

        FakeProcess(byte[] stdout, boolean failRead) {
            this.in = failRead
                    ? new InputStream() {
                        @Override public int read() throws IOException {
                            throw new IOException("boom");
                        }
                        @Override public void close() { inClosed.set(true); }
                    }
                    : new ByteArrayInputStream(stdout) {
                        @Override public void close() throws IOException {
                            inClosed.set(true);
                            super.close();
                        }
                    };
            this.err = new ByteArrayInputStream(new byte[0]) {
                @Override public void close() throws IOException {
                    errClosed.set(true);
                    super.close();
                }
            };
            this.out = new OutputStream() {
                @Override public void write(int b) {}
                @Override public void close() { outClosed.set(true); }
            };
        }

        @Override public OutputStream getOutputStream() { return out; }
        @Override public InputStream getInputStream() { return in; }
        @Override public InputStream getErrorStream() { return err; }
        @Override public int waitFor() throws InterruptedException {
            waitForCount.incrementAndGet();
            if (throwInterruptOnFirstWait) {
                throwInterruptOnFirstWait = false;
                throw new InterruptedException("interrupted");
            }
            alive = false;
            return exitCode;
        }
        @Override public boolean waitFor(long timeout, TimeUnit unit) throws InterruptedException {
            int n = waitForCount.incrementAndGet();
            if (n == 1) firstWaitTimeoutMs = unit.toMillis(timeout);
            if (throwInterruptOnFirstWait) {
                throwInterruptOnFirstWait = false;
                throw new InterruptedException("interrupted");
            }
            if (alive) {
                if (ignoreDestroy && destroyForciblyCount.get() == 0) return false;
                if (forceAliveAfterForcible) return false;
            }
            alive = false;
            return true;
        }
        @Override public int exitValue() {
            if (alive) throw new IllegalThreadStateException("still alive");
            return exitCode;
        }
        @Override public void destroy() {
            destroyCount.incrementAndGet();
            if (!ignoreDestroy) alive = false;
        }
        @Override public Process destroyForcibly() {
            destroyForciblyCount.incrementAndGet();
            if (!forceAliveAfterForcible) alive = false;
            return this;
        }
        @Override public boolean isAlive() { return alive; }
    }

    public static void main(String[] args) throws Exception {
        // 1. Normal read trims output, closes all streams, and reaps helper.
        FakeProcess p1 = new FakeProcess("  false \\nsecond\\n".getBytes(StandardCharsets.UTF_8), false);
        check("false".equals(Setup.readProperty(p1, 200)), "trimmed first line");
        check(p1.inClosed.get() && p1.outClosed.get() && p1.errClosed.get(), "all streams closed");
        check(p1.waitForCount.get() >= 1 && !p1.isAlive(), "process reaped");

        // 2. Read failure closes all streams, destroys forcibly, and reaps helper.
        FakeProcess p2 = new FakeProcess(new byte[0], true);
        p2.ignoreDestroy = true;
        check(Setup.readProperty(p2, 200) == null, "IOException returns null");
        check(p2.inClosed.get() && p2.outClosed.get() && p2.errClosed.get(), "all streams closed on error");
        check(p2.destroyForciblyCount.get() == 1 && p2.destroyCount.get() == 0
                && p2.waitForCount.get() == 1 && !p2.isAlive(),
                "read failure destroyed forcibly and reaped");

        // 2b. Lingering helper ignoring destroy() times out on the short grace wait,
        // escalates to destroyForcibly(), and is reaped by the second waitFor().
        FakeProcess pTimeout = new FakeProcess("ok\\n".getBytes(StandardCharsets.UTF_8), false);
        pTimeout.ignoreDestroy = true;
        check("ok".equals(Setup.readProperty(pTimeout, 1000)), "value preserved on linger");
        check(pTimeout.inClosed.get() && pTimeout.outClosed.get() && pTimeout.errClosed.get(),
                "all streams closed on timeout");
        check(pTimeout.destroyCount.get() == 1 && pTimeout.firstWaitTimeoutMs <= 100L,
                "lingering helper gets destroy() and short grace wait");
        check(pTimeout.destroyForciblyCount.get() == 1 && pTimeout.waitForCount.get() == 2 && !pTimeout.isAlive(),
                "lingering helper escalated to destroyForcibly and reaped on second wait");

        // 3. Interrupt during waitFor destroys forcibly, retries reap, and restores interrupt flag.
        FakeProcess p3 = new FakeProcess("1\\n".getBytes(StandardCharsets.UTF_8), false);
        p3.throwInterruptOnFirstWait = true;
        Thread.interrupted();
        check("1".equals(Setup.readProperty(p3, 200)), "value preserved on wait interrupt");
        check(Thread.interrupted(), "interrupt flag restored");
        check(p3.destroyForciblyCount.get() == 1 && p3.waitForCount.get() == 2 && !p3.isAlive(),
                "interrupted wait forced stop and retried reap");
        check(p3.inClosed.get() && p3.outClosed.get() && p3.errClosed.get(), "all streams closed on interrupt");

        // 4. Empty output returns null and cleans up.
        FakeProcess p4 = new FakeProcess(new byte[0], false);
        check(Setup.readProperty(p4, 200) == null, "empty output returns null");
        check(p4.inClosed.get() && p4.outClosed.get() && p4.errClosed.get() && !p4.isAlive(),
                "empty output closed streams and reaped");
        System.out.println("SetupPropertyTest: ok");
    }
}
"""


def main_compile_check(setup_java: Path, driver_src: str) -> subprocess.CompletedProcess:
    with tempfile.TemporaryDirectory() as td:
        root = Path(td)
        src = root / "src"
        out = root / "out"
        out.mkdir()
        for rel, body in STUBS.items():
            p = src / rel
            p.parent.mkdir(parents=True, exist_ok=True)
            p.write_text(body, encoding="utf-8")
        driver = src / "dev/idroid/panel/SetupPropertyTest.java"
        driver.parent.mkdir(parents=True, exist_ok=True)
        driver.write_text(driver_src, encoding="utf-8")
        java_files = [str(p) for p in src.rglob("*.java")] + [str(setup_java), str(BYTE_SIZE_JAVA)]
        comp = subprocess.run(
            ["javac", "--release", "8", "-Xlint:all", "-Xlint:-options", "-encoding", "UTF-8", "-d", str(out), *java_files],
            capture_output=True,
            text=True,
        )
        if comp.returncode != 0:
            return comp
        return subprocess.run(
            ["java", "-cp", str(out), "dev.idroid.panel.SetupPropertyTest"],
            capture_output=True,
            text=True,
            timeout=15,
        )


class SetupPropertyTest(unittest.TestCase):
    def test_closes_streams_and_reaps_process(self) -> None:
        res = main_compile_check(SETUP_JAVA, DRIVER)
        self.assertEqual(res.returncode, 0, res.stdout + res.stderr)


if __name__ == "__main__":
    unittest.main()
