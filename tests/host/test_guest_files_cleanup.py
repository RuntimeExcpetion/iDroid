# SPDX-License-Identifier: GPL-3.0-or-later
"""Exercise GuestFiles.awaitHelper timeout and interrupt subprocess cleanup."""

from pathlib import Path
import subprocess
import tempfile
import unittest

from test_video_decoder_link import PANEL, write_stub

ANDROID_STUBS = {
    "android.content.Context": """
        public static final int MODE_PRIVATE = 0;
        public android.content.pm.ApplicationInfo getApplicationInfo() { return null; }
        public java.io.File getFilesDir() { return new java.io.File("."); }
        public SharedPreferences getSharedPreferences(String name, int mode) { return null; }
        public android.content.res.AssetManager getAssets() { return null; }
        public <T> T getSystemService(Class<T> c) { return null; }
    """,
    "android.content.res.AssetManager": "public java.io.InputStream open(String name) throws java.io.IOException { return null; }",
    "android.content.SharedPreferences": """
        public interface Editor {
            Editor putBoolean(String k, boolean v);
            void apply();
        }
        public Editor edit() { return null; }
    """,
    "android.content.pm.ApplicationInfo": "public String nativeLibraryDir; public String sourceDir;",
    "android.hardware.camera2.CameraAccessException": "extends Exception",
    "android.net.ConnectivityManager": """
        public android.net.Network getActiveNetwork() { return null; }
        public android.net.NetworkCapabilities getNetworkCapabilities(android.net.Network n) { return null; }
        public boolean isActiveNetworkMetered() { return false; }
    """,
    "android.net.Network": "",
    "android.net.NetworkCapabilities": """
        public static final int NET_CAPABILITY_INTERNET = 12;
        public boolean hasCapability(int cap) { return false; }
    """,
    "android.system.ErrnoException": """
        extends Exception {
        public final int errno = 0;
    }""",
    "android.system.Os": """
        public static void chmod(String path, int mode) throws ErrnoException {}
        public static byte[] getxattr(String path, String name) throws ErrnoException { return new byte[0]; }
        public static String readlink(String path) throws ErrnoException { return ""; }
        public static void rename(String oldPath, String newPath) throws ErrnoException {}
        public static void setxattr(String path, String name, byte[] value, int flags) throws ErrnoException {}
        public static void symlink(String oldPath, String newPath) throws ErrnoException {}
    """,
    "android.system.OsConstants": "public static final int ENODATA = 61;",
    "android.util.AtomicFile": """
        public AtomicFile(java.io.File file) {}
        public java.io.FileOutputStream startWrite() throws java.io.IOException { return null; }
        public void finishWrite(java.io.FileOutputStream out) {}
        public void failWrite(java.io.FileOutputStream out) {}
    """,
    "android.util.Log": """
        public static final java.util.List<String> WARNINGS = java.util.Collections.synchronizedList(new java.util.ArrayList<>());
        public static int i(String tag, String msg) { return 0; }
        public static int w(String tag, String msg) { WARNINGS.add(msg); return 0; }
        public static int w(String tag, String msg, Throwable t) { WARNINGS.add(msg); return 0; }
    """,
    "org.json.JSONException": "extends Exception",
    "org.json.JSONObject": """
        public int length() { return 0; }
        public boolean has(String name) { return false; }
    """,
}

PANEL_STUBS = {
    "BundleAssets": """
        public static java.io.File stampFile(java.io.File dir, String prefix, java.io.File to) { return null; }
        public interface ModeSetter { void set(java.io.File f, int mode) throws java.io.IOException; }
        public static int install(java.io.File apk, String prefix, java.io.File to, boolean a,
                                  ModeSetter m, java.io.File stamp) throws java.io.IOException { return 0; }
    """,
    "CameraLink": """
        public static final String HAS_WIDE = "hasWide", ULTRA_WIDE = "ultraWide";
        public static org.json.JSONObject capabilities(android.content.Context c)
                throws android.hardware.camera2.CameraAccessException, org.json.JSONException { return null; }
    """,
    "CarPlay": """
        public static boolean enabled(android.content.Context c) { return false; }
        public static void stop() {}
    """,
    "Device": """
        PHONE, MAC, TV, WATCH, VISION;
        public static Device current(android.content.Context c) { return PHONE; }
        public boolean installed(android.content.Context c) { return false; }
        public boolean ios() { return true; }
        public boolean tvos() { return false; }
        public String appCryptex() { return null; }
        public String deviceTree() { return "dt"; }
    """,
    "FirmwareDownload": """
        public static java.io.File file(android.content.Context c, String member) { return new java.io.File(member); }
        public static java.io.File dir(android.content.Context c) { return new java.io.File("."); }
        public static FirmwareDownload forMember(Device d, int a, int b, long deadline) { return null; }
        public boolean isStopped() { return false; }
        public boolean isTimedOut() { return false; }
        public void fetchMemberResumable(String member, java.io.File dst) throws java.io.IOException {}
        public void run() {}
        public void stop() {}
    """,
    "FirmwareInstall": "public static boolean deleteTree(java.io.File f) { return true; }",
    "MicLink": """
        public static void prepare(android.content.Context c, java.io.File home) {}
        public static boolean available(android.content.Context c) { return false; }
    """,
    "Pin": """
        public static String[] wrap(String... args) { return args; }
        public static void wrap(java.util.List<String> args) {}
    """,
    "Setup": "public static long freeStorage(android.content.Context c) { return 0; }",
}

DRIVER = """package dev.idroid.panel;

import android.util.Log;
import java.io.File;
import java.nio.file.Files;
import java.util.concurrent.atomic.AtomicBoolean;

public class Probe {
    static void check(boolean ok, String msg) {
        if (!ok) throw new AssertionError(msg);
    }

    static String waitPidFile(File pidFile) throws Exception {
        long deadline = System.currentTimeMillis() + 1000;
        while (System.currentTimeMillis() < deadline) {
            String pid = new String(Files.readAllBytes(pidFile.toPath()), "UTF-8").trim();
            if (!pid.isEmpty()) return pid;
            Thread.sleep(10);
        }
        return "";
    }

    static boolean pidAlive(String pid) throws Exception {
        return new ProcessBuilder("/bin/sh", "-c", "kill -0 " + pid + " 2>/dev/null").start().waitFor() == 0;
    }

    public static void main(String[] args) throws Exception {
        // Normal zero and non-zero exits pass through without warnings.
        Log.WARNINGS.clear();
        Process ok = new ProcessBuilder("/bin/sh", "-c", "exit 0").start();
        check(GuestFiles.awaitHelper(ok, 2, "ok timed out"), "expected true for exit 0");
        check(ok.exitValue() == 0, "expected exitValue 0");
        check(Log.WARNINGS.isEmpty(), "unexpected warning for exit 0: " + Log.WARNINGS);

        Process fail = new ProcessBuilder("/bin/sh", "-c", "exit 7").start();
        check(GuestFiles.awaitHelper(fail, 2, "fail timed out"), "expected true for exit 7");
        check(fail.exitValue() == 7, "expected exitValue 7");
        check(Log.WARNINGS.isEmpty(), "unexpected warning for exit 7: " + Log.WARNINGS);

        // Timed-out child ignoring SIGTERM must be forcibly killed and reaped.
        Log.WARNINGS.clear();
        File pidFile = File.createTempFile("guest-files-timeout", ".pid");
        pidFile.deleteOnExit();
        String cmd = "echo $$ > '" + pidFile.getAbsolutePath() + "'; trap '' TERM; exec sleep 10";
        long start = System.currentTimeMillis();
        Process hung = new ProcessBuilder("/bin/sh", "-c", cmd).start();
        check(!waitPidFile(pidFile).isEmpty(), "timeout child did not record pid");
        check(!GuestFiles.awaitHelper(hung, 1, 2, "helper timed out"), "expected false on timeout");
        long elapsed = System.currentTimeMillis() - start;
        check(elapsed < 3500, "timeout cleanup took too long: " + elapsed + "ms");
        check(!hung.isAlive(), "timed-out Process still alive");
        String pid = new String(Files.readAllBytes(pidFile.toPath()), "UTF-8").trim();
        check(!pid.isEmpty(), "timeout pid missing");
        check(!pidAlive(pid), "timed-out child still alive: pid=" + pid);
        check(Log.WARNINGS.contains("helper timed out"), "expected timeout warning, got " + Log.WARNINGS);

        // Interrupting the waiter must forcibly kill and reap the child without logging a timeout.
        Log.WARNINGS.clear();
        File intPidFile = File.createTempFile("guest-files-int", ".pid");
        intPidFile.deleteOnExit();
        String intCmd = "echo $$ > '" + intPidFile.getAbsolutePath() + "'; trap '' TERM; exec sleep 10";
        Process intProc = new ProcessBuilder("/bin/sh", "-c", intCmd).start();
        String intPid = waitPidFile(intPidFile);
        check(!intPid.isEmpty(), "interrupt child did not record pid");
        AtomicBoolean result = new AtomicBoolean(true);
        AtomicBoolean interruptedFlag = new AtomicBoolean(false);
        Thread waiter = new Thread(() -> {
            result.set(GuestFiles.awaitHelper(intProc, 10, 2, "should not log timeout"));
            interruptedFlag.set(Thread.currentThread().isInterrupted());
        });
        waiter.start();
        Thread.sleep(150);
        waiter.interrupt();
        waiter.join(3500);
        check(!waiter.isAlive(), "waiter thread did not exit after interrupt");
        check(!result.get(), "expected false when interrupted");
        check(interruptedFlag.get(), "expected interrupt flag to remain set");
        check(!intProc.isAlive(), "interrupted Process still alive");
        check(!pidAlive(intPid), "interrupted child still alive: pid=" + intPid);
        check(Log.WARNINGS.isEmpty(), "unexpected timeout warning on interrupt: " + Log.WARNINGS);

        System.out.println("GuestFiles awaitHelper OK");
    }
}
"""


class GuestFilesCleanupTest(unittest.TestCase):
    def test_await_helper_timeout_and_interrupt(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            for name, body in ANDROID_STUBS.items():
                if body.lstrip().startswith("extends Exception"):
                    pkg, cls = name.rsplit(".", 1)
                    d = root / Path(*pkg.split("."))
                    d.mkdir(parents=True, exist_ok=True)
                    src = f"package {pkg}; public class {cls} {body.strip()}"
                    if not src.endswith("}"):
                        src += " {}"
                    (d / f"{cls}.java").write_text(src + "\n", encoding="utf-8")
                else:
                    write_stub(root, name, body)
            pkg_dir = root / "dev/idroid/panel"
            pkg_dir.mkdir(parents=True, exist_ok=True)
            for cls, body in PANEL_STUBS.items():
                kind = "enum" if cls == "Device" else "class"
                (pkg_dir / f"{cls}.java").write_text(
                    f"package dev.idroid.panel; public {kind} {cls} {{\n{body}\n}}\n",
                    encoding="utf-8",
                )
            (pkg_dir / "Probe.java").write_text(DRIVER, encoding="utf-8")
            subprocess.run(
                ["javac", "--release", "8", "-encoding", "UTF-8", "-d", tmp,
                 *root.rglob("*.java"), PANEL / "BootWait.java", PANEL / "GuestFiles.java"],
                check=True, timeout=30,
            )
            subprocess.run(["java", "-cp", tmp, "dev.idroid.panel.Probe"], check=True, timeout=20)


if __name__ == "__main__":
    unittest.main()
