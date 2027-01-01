# SPDX-License-Identifier: GPL-3.0-or-later
"""Compile and test LogShare.collectLogcat pipe closing and bounded reaping."""

from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
LOG_SHARE = ROOT / "app/src/dev/idroid/panel/LogShare.java"

STUBS = {
    "android/app/Activity.java": """
package android.app;
import android.content.Context;
public class Activity extends Context {}
""",
    "android/content/ClipData.java": """
package android.content;
import android.net.Uri;
public class ClipData {
    public static ClipData newPlainText(CharSequence l, CharSequence t) { return new ClipData(); }
    public static ClipData newRawUri(CharSequence l, Uri u) { return new ClipData(); }
}
""",
    "android/content/ComponentName.java": """
package android.content;
public class ComponentName {
    public ComponentName(Context c, Class<?> cls) {}
}
""",
    "android/content/res/AssetManager.java": """
package android.content.res;
import java.io.IOException;
import java.io.InputStream;
public class AssetManager {
    public InputStream open(String name) throws IOException { throw new IOException("missing"); }
}
""",
    "android/text/TextUtils.java": """
package android.text;
public class TextUtils {
    public static boolean isEmpty(CharSequence s) { return s == null || s.length() == 0; }
}
""",
    "android/content/Context.java": """
package android.content;
import android.content.res.AssetManager;
public class Context {
    public AssetManager getAssets() { return new AssetManager(); }
    public <T> T getSystemService(Class<T> c) { return null; }
    public String getString(int id) { return ""; }
    public void startActivity(Intent i) {}
}
""",
    "android/content/Intent.java": """
package android.content;
import android.net.Uri;
import android.os.Parcelable;
public class Intent {
    public static final String ACTION_SEND = "send";
    public static final String EXTRA_STREAM = "stream";
    public static final String EXTRA_SUBJECT = "subject";
    public static final String EXTRA_TEXT = "text";
    public static final String EXTRA_EXCLUDE_COMPONENTS = "exclude";
    public static final int FLAG_GRANT_READ_URI_PERMISSION = 1;
    public Intent(String a) {}
    public Intent setType(String t) { return this; }
    public Intent putExtra(String k, String v) { return this; }
    public Intent putExtra(String k, Uri v) { return this; }
    public Intent putExtra(String k, ComponentName[] v) { return this; }
    public Intent setClipData(ClipData c) { return this; }
    public Intent addFlags(int f) { return this; }
    public static Intent createChooser(Intent i, CharSequence t) { return i; }
}
""",
    "android/os/Parcelable.java": """
package android.os;
public interface Parcelable {}
""",
    "android/system/ErrnoException.java": """
package android.system;
public class ErrnoException extends Exception {
    private static final long serialVersionUID = 1L;
}
""",
    "android/system/StructStat.java": """
package android.system;
public class StructStat {
    public long st_mtime;
}
""",
    "android/system/Os.java": """
package android.system;
import java.io.FileDescriptor;
public class Os {
    public static StructStat fstat(FileDescriptor fd) throws ErrnoException { return new StructStat(); }
}
""",
    "android/net/Uri.java": """
package android.net;
public class Uri {}
""",
    "android/os/Build.java": """
package android.os;
public class Build {
    public static String MANUFACTURER = "";
    public static String MODEL = "";
    public static String DEVICE = "";
    public static String SOC_MANUFACTURER = "";
    public static String SOC_MODEL = "";
    public static String HARDWARE = "";
    public static String DISPLAY = "";
    public static class VERSION {
        public static int SDK_INT = 35;
        public static String RELEASE = "";
    }
}
""",
    "android/os/PowerManager.java": """
package android.os;
public class PowerManager {
    public int getCurrentThermalStatus() { return 0; }
}
""",
    "dev/idroid/panel/Device.java": """
package dev.idroid.panel;
import android.content.Context;
import java.io.File;
enum Device {
    PHONE("iOS");
    final String system;
    Device(String s) { this.system = s; }
    static Device current(Context c) { return PHONE; }
    File home(Context c) { return new File("."); }
}
""",
    "dev/idroid/panel/ExitReport.java": """
package dev.idroid.panel;
import android.content.Context;
class ExitReport {
    static String archiveDetail(Context c, String s) { return ""; }
}
""",
    "dev/idroid/panel/Gpu.java": """
package dev.idroid.panel;
import android.content.Context;
import java.io.File;
class Gpu {
    static String driverSummary(Context c, File h) { return ""; }
}
""",
    "dev/idroid/panel/Kernel.java": """
package dev.idroid.panel;
import android.content.Context;
import java.io.File;
class Kernel {
    static File home(Context c) { return new File("."); }
    static boolean hasFirmware(Context c) { return false; }
}
""",
    "dev/idroid/panel/Setup.java": """
package dev.idroid.panel;
import android.content.Context;
class Setup {
    static final class CpuCheck {
        String missingRequired;
        String emulated;
    }
    static String kernelRelease() { return ""; }
    static String bytes(long n) { return ""; }
    static long totalMemory(Context c) { return 0; }
    static CpuCheck checkCpu() { return new CpuCheck(); }
    static boolean needed(Context c) { return false; }
    static String phantomSummary(Context c) { return ""; }
}
""",
    "dev/idroid/panel/UpdateCheck.java": """
package dev.idroid.panel;
import android.content.Context;
class UpdateCheck {
    static String currentVersion(Context c) { return "0"; }
}
""",
    "dev/idroid/panel/InstallActivity.java": """
package dev.idroid.panel;
class InstallActivity {}
""",
    "dev/idroid/panel/LogProvider.java": """
package dev.idroid.panel;
import android.content.Context;
import android.net.Uri;
import java.io.File;
class LogProvider {
    static File dir(Context c) { return new File("."); }
    static Uri uri(File f) { return null; }
}
""",
    "dev/idroid/panel/NetworkSummary.java": """
package dev.idroid.panel;
import java.io.File;
class NetworkSummary {
    static String ipv4(File f) { return ""; }
}
""",
    "dev/idroid/panel/R.java": """
package dev.idroid.panel;
final class R {
    static final class string {
        static final int exit_title = 1;
        static final int settings_logs = 2;
    }
}
""",
    "dev/idroid/panel/SettingsActivity.java": """
package dev.idroid.panel;
import android.content.Context;
class SettingsActivity {
    static String device(Context c) { return ""; }
}
""",
    "dev/idroid/panel/ThermalSnapshot.java": """
package dev.idroid.panel;
import java.io.File;
class ThermalSnapshot {
    static String describe(File f, int s) { return ""; }
}
""",
}

DRIVER = """
package dev.idroid.panel;

import java.io.ByteArrayInputStream;
import java.io.ByteArrayOutputStream;
import java.io.FilterInputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.nio.charset.StandardCharsets;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.concurrent.atomic.AtomicInteger;
import java.util.zip.ZipEntry;
import java.util.zip.ZipInputStream;
import java.util.zip.ZipOutputStream;

public class LogShareCleanupTest {
    private static final class FakeProcess extends Process {
        private final InputStream in;
        private final AtomicBoolean inClosed = new AtomicBoolean();
        private final AtomicBoolean errClosed = new AtomicBoolean();
        private final AtomicBoolean outClosed = new AtomicBoolean();
        private final AtomicInteger destroys = new AtomicInteger();
        private final AtomicInteger forceDestroys = new AtomicInteger();
        private final AtomicInteger waits = new AtomicInteger();
        private final boolean ignoreDestroy;
        private final boolean waitUntilDestroy;
        private volatile boolean alive = true;
        private volatile boolean interruptOnce;

        FakeProcess(byte[] bytes, boolean ignoreDestroy, boolean waitUntilDestroy) {
            this.in = new FilterInputStream(new ByteArrayInputStream(bytes)) {
                @Override public void close() throws IOException {
                    inClosed.set(true);
                    super.close();
                }
            };
            this.ignoreDestroy = ignoreDestroy;
            this.waitUntilDestroy = waitUntilDestroy;
        }

        @Override public OutputStream getOutputStream() {
            return new OutputStream() {
                @Override public void write(int b) {}
                @Override public void close() { outClosed.set(true); }
            };
        }

        @Override public InputStream getInputStream() { return in; }

        @Override public InputStream getErrorStream() {
            return new FilterInputStream(new ByteArrayInputStream(new byte[0])) {
                @Override public void close() throws IOException {
                    errClosed.set(true);
                    super.close();
                }
            };
        }

        @Override public int waitFor() {
            waits.incrementAndGet();
            alive = false;
            return 0;
        }

        @Override public boolean waitFor(long timeout, TimeUnit unit) throws InterruptedException {
            waits.incrementAndGet();
            if (interruptOnce) {
                interruptOnce = false;
                throw new InterruptedException("injected");
            }
            if (!alive) return true;
            if (waitUntilDestroy) return false;
            alive = false;
            return true;
        }

        @Override public int exitValue() {
            if (alive) throw new IllegalThreadStateException();
            return 0;
        }

        @Override public void destroy() {
            destroys.incrementAndGet();
            if (!ignoreDestroy) alive = false;
        }

        @Override public Process destroyForcibly() {
            forceDestroys.incrementAndGet();
            alive = false;
            return this;
        }

        @Override public boolean isAlive() { return alive; }
    }

    private static void check(boolean ok, String what) {
        if (!ok) throw new AssertionError(what);
    }

    private static void testNormalExit() throws Exception {
        byte[] log = "01-01 09:00:00.001 line1\\n".getBytes(StandardCharsets.UTF_8);
        FakeProcess p = new FakeProcess(log, false, false);
        ByteArrayOutputStream zip = new ByteArrayOutputStream();
        try (ZipOutputStream out = new ZipOutputStream(zip)) {
            LogShare.collectLogcat(out, p, 200L);
        }
        check(p.inClosed.get() && p.errClosed.get() && p.outClosed.get(),
                "normal exit closes all streams");
        check(p.waits.get() >= 1 && !p.isAlive(), "normal exit reaps child");
        check(p.destroys.get() == 0 && p.forceDestroys.get() == 0,
                "normal exit does not kill exiting child");
        try (ZipInputStream in = new ZipInputStream(new ByteArrayInputStream(zip.toByteArray()))) {
            ZipEntry e1 = in.getNextEntry();
            check(e1 != null && "logcat.txt".equals(e1.getName()), "logcat.txt entry");
            ZipEntry e2 = in.getNextEntry();
            check(e2 != null && "logcat-coverage.txt".equals(e2.getName()), "coverage entry");
        }
    }

    private static void testZipWriteFailureEscalates() throws Exception {
        FakeProcess p = new FakeProcess("abc\\n".getBytes(StandardCharsets.UTF_8), true, true);
        ByteArrayOutputStream zip = new ByteArrayOutputStream();
        ZipOutputStream failing = new ZipOutputStream(zip) {
            @Override public void putNextEntry(ZipEntry e) throws IOException {
                throw new IOException("disk full");
            }
        };
        boolean threw = false;
        try {
            LogShare.collectLogcat(failing, p, 50L);
        } catch (IOException expected) {
            threw = true;
        }
        check(threw, "write failure propagates");
        check(p.inClosed.get() && p.errClosed.get() && p.outClosed.get(),
                "failure closes all streams");
        check(p.destroys.get() == 1 && p.forceDestroys.get() == 1,
                "failure escalates from destroy to destroyForcibly");
        check(p.waits.get() >= 2 && !p.isAlive(), "failure reaps child");
    }

    private static void testInterruptedCallerRestoresFlag() throws Exception {
        FakeProcess p = new FakeProcess("line\\n".getBytes(StandardCharsets.UTF_8), true, false);
        p.interruptOnce = true;
        ByteArrayOutputStream zip = new ByteArrayOutputStream();
        Thread.currentThread().interrupt();
        try (ZipOutputStream out = new ZipOutputStream(zip)) {
            LogShare.collectLogcat(out, p, 200L);
        } finally {
            boolean wasInterrupted = Thread.interrupted();
            check(wasInterrupted, "interrupt flag restored");
        }
        check(p.inClosed.get() && p.errClosed.get() && p.outClosed.get(),
                "interrupted caller closes all streams");
        check(!p.isAlive() && p.waits.get() >= 1, "interrupted caller reaps child");
    }

    private static void testRealIgnoringSigtermProcess() throws Exception {
        // Close stdout/stderr after emitting a line so writeLogcat reaches putNextEntry while
        // the exact exec'd sleep process remains alive and ignores SIGTERM.
        Process p = new ProcessBuilder("/bin/sh", "-c", "trap '' TERM; echo ready; exec 1>&- 2>&-; exec sleep 30")
                .redirectErrorStream(true).start();
        try {
            ByteArrayOutputStream zip = new ByteArrayOutputStream();
            ZipOutputStream failing = new ZipOutputStream(zip) {
                @Override public void putNextEntry(ZipEntry e) throws IOException {
                    throw new IOException("injected failure");
                }
            };
            long start = System.nanoTime();
            boolean threw = false;
            try {
                LogShare.collectLogcat(failing, p, 150L);
            } catch (IOException expected) {
                threw = true;
            }
            long elapsedMs = TimeUnit.NANOSECONDS.toMillis(System.nanoTime() - start);
            check(threw, "real process failure propagates");
            check(!p.isAlive(), "real SIGTERM-ignoring process terminated and reaped");
            check(elapsedMs < 2000L, "bounded reap completed promptly: " + elapsedMs + "ms");
        } finally {
            if (p.isAlive()) {
                p.destroyForcibly();
                p.waitFor(2, TimeUnit.SECONDS);
            }
        }
    }

    public static void main(String[] args) throws Exception {
        testNormalExit();
        testZipWriteFailureEscalates();
        testInterruptedCallerRestoresFlag();
        testRealIgnoringSigtermProcess();
        System.out.println("LogShareCleanupTest: ok");
    }
}
"""


class LogShareCleanupTest(unittest.TestCase):
    def test_log_share_cleanup(self):
        javac = shutil.which("javac")
        java = shutil.which("java")
        if not javac or not java:
            self.skipTest("javac/java not available")
        with tempfile.TemporaryDirectory() as td:
            base = Path(td)
            src = base / "src"
            classes = base / "classes"
            classes.mkdir()
            for rel, code in STUBS.items():
                path = src / rel
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_text(code, encoding="utf-8")
            driver = src / "dev/idroid/panel/LogShareCleanupTest.java"
            driver.write_text(DRIVER, encoding="utf-8")
            java_files = [str(LOG_SHARE)] + [str(p) for p in sorted(src.rglob("*.java"))]
            comp = subprocess.run(
                [javac, "--release", "8", "-encoding", "UTF-8", "-Xlint:all", "-Xlint:-options",
                 "-d", str(classes), *java_files],
                text=True, capture_output=True,
            )
            self.assertEqual(comp.returncode, 0, comp.stdout + comp.stderr)
            run = subprocess.run(
                [java, "-cp", str(classes), "dev.idroid.panel.LogShareCleanupTest"],
                text=True, capture_output=True, timeout=15,
            )
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
            self.assertIn("LogShareCleanupTest: ok", run.stdout)


if __name__ == "__main__":
    unittest.main()
