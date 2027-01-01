# SPDX-License-Identifier: GPL-3.0-or-later
"""Exercise WatchTimerWake.readFired subprocess cleanup and output handling."""

from pathlib import Path
import subprocess
import tempfile
import unittest

from test_video_decoder_link import PANEL, write_stub

STUBS = {
    "android.content.Context": "public android.content.pm.ApplicationInfo getApplicationInfo() { return null; }",
    "android.content.pm.ApplicationInfo": "public String nativeLibraryDir;",
    "android.os.FileObserver": """
        public static final int MOVED_TO = 128, CLOSE_WRITE = 8;
        public FileObserver(String path, int mask) {}
        public void startWatching() {}
        public void stopWatching() {}
        public void onEvent(int event, String path) {}
    """,
    "android.os.Handler": """
        public Handler(Looper l) {}
        public boolean post(Runnable r) { r.run(); return true; }
        public boolean postDelayed(Runnable r, long ms) { return true; }
        public void removeCallbacks(Runnable r) {}
        public void removeCallbacksAndMessages(Object t) {}
    """,
    "android.os.Looper": "public static Looper getMainLooper() { return new Looper(); }",
    "android.util.Log": "public static int i(String tag, String msg) { return 0; }",
    "dev.idroid.panel.Device": """
        WATCH;
        public java.io.File home(android.content.Context c) { return new java.io.File("."); }
    """,
    "dev.idroid.panel.PanelView": "public boolean isPanelOn() { return false; }",
    "dev.idroid.panel.PanelLink": "public void keyPair(int p, int u1, boolean d1, int u2, boolean d2) {}",
    "dev.idroid.panel.Pin": """
        public static String[] wrap(String... args) { return args; }
        public static String[] wrap(boolean pin, String... args) { return args; }
    """,
}

DRIVER = """package dev.idroid.panel;
import java.io.File;
import java.nio.file.Files;

public class Probe {
    static int openFds() {
        File dir = new File("/proc/self/fd");
        if (!dir.isDirectory()) dir = new File("/dev/fd");
        String[] list = dir.list();
        return list == null ? -1 : list.length;
    }

    static void check(boolean ok, String msg) {
        if (!ok) throw new AssertionError(msg);
    }

    public static void main(String[] args) throws Exception {
        File f = File.createTempFile("watch-timer", ".plist");
        f.deleteOnExit();
        Files.write(f.toPath(), new byte[]{'x'});

        Long ok = WatchTimerWake.readFired(new String[]{"/bin/sh", "-c", "echo 1700000000123"}, f, 2000);
        check(Long.valueOf(1700000000123L).equals(ok), "expected valid timestamp, got " + ok);

        Long bad = WatchTimerWake.readFired(new String[]{"/bin/sh", "-c", "echo nope"}, f, 2000);
        check(bad == null, "expected null on malformed timestamp");

        // Noisy stderr (> 128 KiB) must not stall waitFor.
        Long noisy = WatchTimerWake.readFired(new String[]{"/bin/sh", "-c",
                "head -c 131072 /dev/zero >&2; echo 1700000000456"}, f, 2000);
        check(Long.valueOf(1700000000456L).equals(noisy), "expected timestamp despite large stderr, got " + noisy);

        // Repeated non-zero exits must not leak pipe descriptors.
        WatchTimerWake.readFired(new String[]{"/bin/sh", "-c", "exit 2"}, f, 2000);
        int before = openFds();
        for (int i = 0; i < 16; i++) {
            check(WatchTimerWake.readFired(new String[]{"/bin/sh", "-c", "exit 2"}, f, 2000) == null,
                    "expected null on non-zero exit");
        }
        int after = openFds();
        if (before >= 0 && after >= 0) {
            check(after - before <= 2, "fd count grew after non-zero exits: " + before + " -> " + after);
        }

        // Timed-out child ignoring SIGTERM must be forcibly terminated and reaped.
        long start = System.currentTimeMillis();
        File pidFile = File.createTempFile("watch-timer-pid", ".txt");
        pidFile.deleteOnExit();
        String trap = "echo $$ > '" + pidFile.getAbsolutePath() + "'; trap '' TERM; exec sleep 10";
        check(WatchTimerWake.readFired(new String[]{"/bin/sh", "-c", trap}, f, 200) == null,
                "expected null on timeout");
        long elapsed = System.currentTimeMillis() - start;
        check(elapsed < 4000, "timeout did not forcibly terminate child in time: " + elapsed + "ms");
        String pid = new String(Files.readAllBytes(pidFile.toPath()), "UTF-8").trim();
        check(!pid.isEmpty(), "timeout probe did not record child pid");
        int rc = new ProcessBuilder("/bin/sh", "-c", "kill -0 " + pid + " 2>/dev/null").start().waitFor();
        check(rc != 0, "timed-out child still alive: pid=" + pid);
    }
}
"""


class WatchTimerWakeTest(unittest.TestCase):
    def test_read_fired_cleanup(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            for name, body in STUBS.items():
                if name.startswith("dev.idroid.panel."):
                    pkg_dir = root / "dev/idroid/panel"
                    pkg_dir.mkdir(parents=True, exist_ok=True)
                    cls = name.rsplit(".", 1)[1]
                    kind = "enum" if cls == "Device" else "class"
                    (pkg_dir / f"{cls}.java").write_text(
                        f"package dev.idroid.panel; public {kind} {cls} {{\n{body}\n}}\n",
                        encoding="utf-8",
                    )
                else:
                    write_stub(root, name, body)
            (root / "Probe.java").write_text(DRIVER, encoding="utf-8")
            subprocess.run(["javac", "--release", "8", "-encoding", "UTF-8", "-d", tmp,
                            *root.rglob("*.java"), PANEL / "WatchTimerWake.java"],
                           check=True, timeout=30)
            subprocess.run(["java", "-cp", tmp, "dev.idroid.panel.Probe"], check=True, timeout=15)


if __name__ == "__main__":
    unittest.main()
