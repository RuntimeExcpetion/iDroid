# SPDX-License-Identifier: GPL-3.0-or-later

import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
LOCALES = ROOT / "app/src/dev/idroid/panel/Locales.java"
BOOT_WAIT = ROOT / "app/src/dev/idroid/panel/BootWait.java"

STUBS = {
    "android/app/UiModeManager.java": """
package android.app;
public class UiModeManager {
    public static final int MODE_NIGHT_YES = 2;
    public static final int MODE_NIGHT_NO = 1;
    public int getNightMode() { return 0; }
}
""",
    "android/content/ContentResolver.java": """
package android.content;
public class ContentResolver {}
""",
    "android/content/Context.java": """
package android.content;
import android.content.res.Resources;
public class Context {
    public ApplicationInfo getApplicationInfo() { return new ApplicationInfo(); }
    public Context getApplicationContext() { return this; }
    public ContentResolver getContentResolver() { return new ContentResolver(); }
    public Resources getResources() { return new Resources(); }
    public <T> T getSystemService(Class<T> cls) { return null; }
}
""",
    "android/content/ApplicationInfo.java": """
package android.content;
public class ApplicationInfo {
    public String nativeLibraryDir = "";
}
""",
    "android/content/ContextWrapper.java": """
package android.content;
public class ContextWrapper extends Context {
    public Context getBaseContext() { return this; }
}
""",
    "android/content/res/Configuration.java": """
package android.content.res;
public class Configuration {
    public static final int FONT_WEIGHT_ADJUSTMENT_UNDEFINED = Integer.MAX_VALUE;
    public float fontScale = 1f;
    public int fontWeightAdjustment = FONT_WEIGHT_ADJUSTMENT_UNDEFINED;
}
""",
    "android/content/res/Resources.java": """
package android.content.res;
public class Resources {
    public Configuration getConfiguration() { return new Configuration(); }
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
    "android/os/LocaleList.java": """
package android.os;
import java.util.Locale;
public class LocaleList {
    public boolean isEmpty() { return true; }
    public int size() { return 0; }
    public Locale get(int i) { throw new IndexOutOfBoundsException(); }
}
""",
    "android/provider/Settings.java": """
package android.provider;
import android.content.ContentResolver;
public class Settings {
    public static final class Global {
        public static final String ANIMATOR_DURATION_SCALE = "animator_duration_scale";
        public static float getFloat(ContentResolver cr, String name, float def) { return def; }
    }
}
""",
    "android/text/format/DateFormat.java": """
package android.text.format;
import android.content.Context;
public class DateFormat {
    public static boolean is24HourFormat(Context c) { return true; }
}
""",
    "android/util/Log.java": """
package android.util;
import java.util.ArrayList;
import java.util.List;
public class Log {
    public static final List<String> warnings = new ArrayList<>();
    public static int w(String tag, String msg) {
        synchronized (warnings) { warnings.add(msg); }
        return 0;
    }
    public static int w(String tag, String msg, Throwable t) {
        synchronized (warnings) { warnings.add(msg + ": " + t); }
        return 0;
    }
    public static void clear() {
        synchronized (warnings) { warnings.clear(); }
    }
    public static boolean hasWarning(String needle) {
        synchronized (warnings) {
            for (String s : warnings) if (s.contains(needle)) return true;
        }
        return false;
    }
}
""",
    "org/json/JSONException.java": """
package org.json;
public class JSONException extends Exception {}
""",
    "org/json/JSONObject.java": """
package org.json;
public class JSONObject {
    public JSONObject(String s) throws JSONException {}
    public String optString(String k, String def) { return def; }
}
""",
    "dev/idroid/panel/AppLanguage.java": """
package dev.idroid.panel;
import android.content.Context;
import android.os.LocaleList;
final class AppLanguage {
    static LocaleList guestLocales(Context c) { return new LocaleList(); }
}
""",
    "dev/idroid/panel/Pin.java": """
package dev.idroid.panel;
import java.util.List;
final class Pin {
    static List<String> wrap(List<String> cmd) { return cmd; }
}
""",
}

TEST_MAIN = r"""
package dev.idroid.panel;

import android.util.Log;
import java.io.ByteArrayInputStream;
import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.concurrent.atomic.AtomicInteger;

public final class LocalesCleanupProbe {
    private static void check(boolean cond, String msg) {
        if (!cond) throw new AssertionError(msg);
    }

    private static final class StubProcess extends Process {
        volatile boolean alive = true;
        final boolean ignoreFirstWait;
        final boolean stayAliveAfterForce;
        final boolean interruptOnReapWaitOnce;
        final AtomicInteger forced = new AtomicInteger();
        final AtomicInteger destroyed = new AtomicInteger();
        final AtomicInteger reapWaits = new AtomicInteger();
        final AtomicBoolean interruptedReap = new AtomicBoolean();
        int exitCode = 0;

        StubProcess(boolean ignoreFirstWait, boolean stayAliveAfterForce, boolean interruptOnReapWaitOnce) {
            this.ignoreFirstWait = ignoreFirstWait;
            this.stayAliveAfterForce = stayAliveAfterForce;
            this.interruptOnReapWaitOnce = interruptOnReapWaitOnce;
        }

        @Override public OutputStream getOutputStream() { return new ByteArrayOutputStream(); }
        @Override public InputStream getInputStream() { return new ByteArrayInputStream(new byte[0]); }
        @Override public InputStream getErrorStream() { return new ByteArrayInputStream(new byte[0]); }
        @Override public int waitFor() { alive = false; return exitCode; }
        @Override public boolean waitFor(long timeout, TimeUnit unit) throws InterruptedException {
            if (forced.get() == 0 && ignoreFirstWait) {
                throw new InterruptedException("simulated wait interrupt");
            }
            if (forced.get() > 0) {
                int n = reapWaits.incrementAndGet();
                if (interruptOnReapWaitOnce && interruptedReap.compareAndSet(false, true)) {
                    throw new InterruptedException("simulated reap interrupt");
                }
                if (stayAliveAfterForce) {
                    Thread.sleep(Math.min(5, unit.toMillis(timeout)));
                    return false;
                }
                alive = false;
                return true;
            }
            return !alive;
        }
        @Override public int exitValue() {
            if (alive) throw new IllegalThreadStateException("still alive");
            return exitCode;
        }
        @Override public void destroy() { destroyed.incrementAndGet(); }
        @Override public Process destroyForcibly() {
            forced.incrementAndGet();
            if (!stayAliveAfterForce) alive = false;
            return this;
        }
        @Override public boolean isAlive() { return alive; }
    }

    private static boolean waitGone(long pid, long timeoutMs) throws InterruptedException {
        long deadline = System.nanoTime() + TimeUnit.MILLISECONDS.toNanos(timeoutMs);
        File proc = new File("/proc/" + pid);
        if (proc.exists()) {
            while (System.nanoTime() < deadline) {
                if (!proc.exists()) return true;
                Thread.sleep(20);
            }
            return !proc.exists();
        }
        while (System.nanoTime() < deadline) {
            try {
                Process probe = new ProcessBuilder("kill", "-0", String.valueOf(pid)).start();
                if (probe.waitFor() != 0) return true;
            } catch (IOException e) {
                return true;
            }
            Thread.sleep(20);
        }
        return false;
    }

    private static long readPid(File pidFile, long timeoutMs) throws Exception {
        long deadline = System.nanoTime() + TimeUnit.MILLISECONDS.toNanos(timeoutMs);
        while (System.nanoTime() < deadline) {
            if (pidFile.isFile()) {
                String text = new String(Files.readAllBytes(pidFile.toPath()), StandardCharsets.US_ASCII).trim();
                if (!text.isEmpty()) return Long.parseLong(text);
            }
            Thread.sleep(20);
        }
        throw new AssertionError("child did not write pid file: " + pidFile);
    }

    public static void main(String[] args) throws Exception {
        File tmpDir = new File(args[0]);

        // 1. Normal zero and nonzero exits.
        Log.clear();
        File logZero = new File(tmpDir, "zero.log");
        Locales.run(new ArrayList<>(Arrays.asList("sh", "-c", "exit 0")), ProcessBuilder.Redirect.to(logZero), 5, 2);
        check(!Log.hasWarning("failed"), "zero exit should not log failure");
        check(!Log.hasWarning("timed out"), "zero exit should not log timeout");

        Log.clear();
        File logFail = new File(tmpDir, "fail.log");
        Locales.run(new ArrayList<>(Arrays.asList("sh", "-c", "echo boom; exit 7")),
                ProcessBuilder.Redirect.to(logFail), 5, 2);
        check(Log.hasWarning("fwprep locale failed"), "nonzero exit should log failure");
        String out = new String(Files.readAllBytes(logFail.toPath()), StandardCharsets.UTF_8);
        check(out.contains("boom"), "merged output should be written to log file");

        // 2. Stub: interrupted initial wait + interrupted reap wait -> forces termination, retries reap, keeps flag.
        Log.clear();
        Thread.interrupted();
        StubProcess p1 = new StubProcess(true, false, true);
        boolean ok1 = Locales.awaitHelper(p1, 5, 2);
        boolean flag1 = Thread.interrupted();
        check(!ok1, "interrupted helper must return false");
        check(p1.forced.get() == 1, "interrupted helper must call destroyForcibly");
        check(!p1.alive && p1.reapWaits.get() >= 2, "must retry reap wait after interrupt");
        check(flag1, "interrupt flag must be preserved");
        check(!Log.hasWarning("timed out"), "interrupt should not log timeout");
        check(!Log.hasWarning("did not exit"), "reaped child should not log un-reaped warning");

        // 3. Stub: survives forced termination past reap deadline -> logs warning.
        Log.clear();
        StubProcess p2 = new StubProcess(false, true, false);
        p2.alive = true;
        boolean ok2 = Locales.awaitHelper(p2, 0, 0);
        check(!ok2, "timed-out helper must return false");
        check(p2.forced.get() == 1, "timed-out helper must call destroyForcibly");
        check(Log.hasWarning("fwprep locale timed out"), "timeout must log timeout warning");
        check(Log.hasWarning("did not exit after forced termination"), "surviving child must log warning");

        // 4. Real OS process ignoring SIGTERM: timeout forces kill and reaps PID.
        Log.clear();
        File pidTimeout = new File(tmpDir, "timeout.pid");
        File logTimeout = new File(tmpDir, "timeout.log");
        long t0 = System.nanoTime();
        Locales.run(new ArrayList<>(Arrays.asList("sh", "-c",
                "trap '' TERM; echo $$ > \"$1\"; exec sleep 30", "sh", pidTimeout.getPath())),
                ProcessBuilder.Redirect.to(logTimeout), 1, 3);
        long elapsedMs = TimeUnit.NANOSECONDS.toMillis(System.nanoTime() - t0);
        long pid1 = readPid(pidTimeout, 1000);
        check(Log.hasWarning("fwprep locale timed out"), "real timeout must log timeout warning");
        check(waitGone(pid1, 2000), "SIGTERM-ignoring child must be gone after timeout cleanup, pid=" + pid1);
        check(elapsedMs < 8000, "timeout cleanup should stay bounded, took " + elapsedMs + "ms");

        // 5. Real OS process ignoring SIGTERM: thread interrupt kills child and preserves interrupt flag.
        Log.clear();
        File pidInt = new File(tmpDir, "interrupt.pid");
        File logInt = new File(tmpDir, "interrupt.log");
        AtomicBoolean sawInterrupt = new AtomicBoolean();
        AtomicBoolean finished = new AtomicBoolean();
        Thread runner = new Thread(() -> {
            Locales.run(new ArrayList<>(Arrays.asList("sh", "-c",
                    "trap '' TERM; echo $$ > \"$1\"; exec sleep 30", "sh", pidInt.getPath())),
                    ProcessBuilder.Redirect.to(logInt), 15, 3);
            sawInterrupt.set(Thread.currentThread().isInterrupted());
            finished.set(true);
        });
        runner.start();
        long pid2 = readPid(pidInt, 3000);
        runner.interrupt();
        runner.join(5000);
        check(finished.get(), "interrupted runner must return promptly");
        check(sawInterrupt.get(), "interrupted runner must preserve interrupt status");
        check(waitGone(pid2, 2000), "SIGTERM-ignoring child must be gone after interrupt cleanup, pid=" + pid2);

        System.out.println("LocalesCleanupProbe: OK");
    }
}
"""


class LocalesCleanupTest(unittest.TestCase):
    def test_locales_helper_cleanup(self):
        javac = shutil.which("javac")
        java = shutil.which("java")
        if not javac or not java:
            self.skipTest("javac/java not available")

        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = Path(tmp)
            src_dir = tmp_path / "src"
            cls_dir = tmp_path / "classes"
            work_dir = tmp_path / "work"
            cls_dir.mkdir()
            work_dir.mkdir()

            for rel, content in STUBS.items():
                dest = src_dir / rel
                dest.parent.mkdir(parents=True, exist_ok=True)
                dest.write_text(content, encoding="utf-8")

            test_src = src_dir / "dev/idroid/panel/LocalesCleanupProbe.java"
            test_src.parent.mkdir(parents=True, exist_ok=True)
            test_src.write_text(TEST_MAIN, encoding="utf-8")

            shutil.copy2(LOCALES, src_dir / "dev/idroid/panel/Locales.java")
            shutil.copy2(BOOT_WAIT, src_dir / "dev/idroid/panel/BootWait.java")

            java_files = sorted(str(p) for p in src_dir.rglob("*.java"))
            compile_res = subprocess.run(
                [javac, "--release", "8", "-Xlint:all", "-Xlint:-options", "-d", str(cls_dir), *java_files],
                text=True,
                capture_output=True,
            )
            self.assertEqual(compile_res.returncode, 0, compile_res.stderr + compile_res.stdout)

            run_res = subprocess.run(
                [java, "-cp", str(cls_dir), "dev.idroid.panel.LocalesCleanupProbe", str(work_dir)],
                text=True,
                capture_output=True,
                timeout=30,
            )
            self.assertEqual(run_res.returncode, 0, run_res.stderr + run_res.stdout)
            self.assertIn("LocalesCleanupProbe: OK", run_res.stdout)


if __name__ == "__main__":
    unittest.main()
