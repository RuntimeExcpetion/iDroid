#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Host test for MacApps.unpack() helper process termination, reaping, and stream cleanup."""

from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
MAC_APPS_JAVA = ROOT / "app/src/dev/idroid/panel/MacApps.java"

STUBS = {
    "android/app/Activity.java": """\
// SPDX-License-Identifier: GPL-3.0-or-later
package android.app;
public class Activity extends android.content.Context {
    public boolean isFinishing() { return false; }
    public boolean isDestroyed() { return false; }
    public void runOnUiThread(Runnable r) { r.run(); }
    public String getString(int id, Object... args) { return ""; }
    public android.content.Context getApplicationContext() { return null; }
    public android.content.pm.ApplicationInfo getApplicationInfo() {
        return new android.content.pm.ApplicationInfo();
    }
    public android.content.ContentResolver getContentResolver() {
        return new android.content.ContentResolver();
    }
    public void startActivity(android.content.Intent i) {}
}
""",
    "android/R.java": """\
// SPDX-License-Identifier: GPL-3.0-or-later
package android;
public final class R {
    public static final class string {
        public static final int cancel = 1;
        public static final int ok = 2;
    }
}
""",
    "android/content/ActivityNotFoundException.java": """\
// SPDX-License-Identifier: GPL-3.0-or-later
package android.content;
public class ActivityNotFoundException extends RuntimeException {
    private static final long serialVersionUID = 1L;
}
""",
    "android/content/ContentResolver.java": """\
// SPDX-License-Identifier: GPL-3.0-or-later
package android.content;
import android.net.Uri;
public class ContentResolver {
    public void notifyChange(Uri uri, Object observer, boolean sync) {}
}
""",
    "android/content/Context.java": """\
// SPDX-License-Identifier: GPL-3.0-or-later
package android.content;
public class Context {}
""",
    "android/content/DialogInterface.java": """\
// SPDX-License-Identifier: GPL-3.0-or-later
package android.content;
public interface DialogInterface {
    interface OnClickListener { void onClick(DialogInterface d, int w); }
}
""",
    "android/content/Intent.java": """\
// SPDX-License-Identifier: GPL-3.0-or-later
package android.content;
import android.net.Uri;
public class Intent {
    public static final String ACTION_VIEW = "android.intent.action.VIEW";
    public static final int FLAG_GRANT_READ_URI_PERMISSION = 1;
    public Intent(String action) {}
    public Intent setDataAndType(Uri uri, String type) { return this; }
    public Intent addFlags(int flags) { return this; }
}
""",
    "android/content/pm/ApplicationInfo.java": """\
// SPDX-License-Identifier: GPL-3.0-or-later
package android.content.pm;
public class ApplicationInfo {
    public String nativeLibraryDir = "";
}
""",
    "android/net/Uri.java": """\
// SPDX-License-Identifier: GPL-3.0-or-later
package android.net;
public class Uri {}
""",
    "android/provider/DocumentsContract.java": """\
// SPDX-License-Identifier: GPL-3.0-or-later
package android.provider;
import android.net.Uri;
public class DocumentsContract {
    public static final class Document {
        public static final String MIME_TYPE_DIR = "vnd.android.document/directory";
    }
    public static Uri buildDocumentUri(String auth, String id) { return new Uri(); }
    public static Uri buildChildDocumentsUri(String auth, String id) { return new Uri(); }
}
""",
    "android/util/Log.java": """\
// SPDX-License-Identifier: GPL-3.0-or-later
package android.util;
import java.util.ArrayList;
import java.util.List;
public class Log {
    public static final List<String> WARNINGS = new ArrayList<>();
    public static int w(String tag, String msg) {
        WARNINGS.add(tag + ": " + msg);
        return 0;
    }
}
""",
    "android/widget/Toast.java": """\
// SPDX-License-Identifier: GPL-3.0-or-later
package android.widget;
import android.content.Context;
public class Toast {
    public static final int LENGTH_SHORT = 0;
    public static final int LENGTH_LONG = 1;
    public static Toast makeText(Context c, int id, int d) { return new Toast(); }
    public static Toast makeText(Context c, String s, int d) { return new Toast(); }
    public void show() {}
}
""",
    "dev/idroid/panel/Pin.java": """\
// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;
final class Pin {
    static String[] wrap(String... cmd) { return cmd; }
}
""",
    "dev/idroid/panel/IosFiles.java": """\
// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;
import android.app.Activity;
import java.io.File;
final class IosFiles {
    static final String AUTHORITY = "dev.idroid.panel.files";
    static final String MAC_DOWNLOADS = "mac-downloads";
    static File macDownloads(Activity a) { return null; }
}
""",
    "dev/idroid/panel/Dialogs.java": """\
// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;
import android.app.Activity;
import android.content.DialogInterface;
final class Dialogs {
    static final class Modal { void dismiss() {} }
    static final class Builder {
        Builder setTitle(int id) { return this; }
        Builder setMessage(int id) { return this; }
        Builder setMessage(String s) { return this; }
        Builder setPositiveButton(int id, DialogInterface.OnClickListener l) { return this; }
        Builder setNegativeButton(int id, DialogInterface.OnClickListener l) { return this; }
        Builder setItems(String[] items, DialogInterface.OnClickListener l) { return this; }
        Modal show() { return new Modal(); }
    }
    static Builder builder(Activity a) { return new Builder(); }
}
""",
    "dev/idroid/panel/Device.java": """\
// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;
import android.app.Activity;
import java.io.File;
enum Device {
    MAC;
    static Device current(Activity a) { return MAC; }
    File home(Activity a) { return new File("."); }
}
""",
    "dev/idroid/panel/Installer.java": """\
// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;
final class Installer {
    static void enqueue(Runnable r) { r.run(); }
}
""",
    "dev/idroid/panel/R.java": """\
// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;
final class R {
    static final class string {
        static final int files_mac_downloads = 1;
        static final int mac_downloads_help = 2;
        static final int mac_dmg = 3;
        static final int mac_dmg_busy = 4;
        static final int mac_dmg_none = 5;
        static final int mac_dmg_pick = 6;
        static final int mac_dmg_working = 7;
        static final int mac_dmg_done = 8;
        static final int mac_dmg_exists = 9;
        static final int mac_dmg_unsupported = 10;
        static final int mac_dmg_no_apps = 11;
        static final int mac_dmg_space = 12;
        static final int mac_dmg_failed = 13;
    }
}
""",
    "dev/idroid/panel/MacAppsTest.java": """\
// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;

import android.util.Log;
import java.io.ByteArrayInputStream;
import java.io.File;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.concurrent.atomic.AtomicInteger;

public final class MacAppsTest {
    private static void check(boolean ok, String msg) {
        if (!ok) throw new AssertionError(msg);
    }

    private static final class FakeProcess extends Process {
        private final InputStream in;
        private final OutputStream out;
        private final InputStream err;
        private final boolean throwOnWait;
        private final boolean stayAliveAfterForce;
        private final int exitCode;
        final AtomicBoolean outClosed = new AtomicBoolean();
        final AtomicBoolean inClosed = new AtomicBoolean();
        final AtomicBoolean errClosed = new AtomicBoolean();
        final AtomicInteger destroyCalls = new AtomicInteger();
        final AtomicInteger destroyForciblyCalls = new AtomicInteger();
        volatile boolean alive = true;
        final CountDownLatch enteredWait = new CountDownLatch(1);

        FakeProcess(String output, boolean failRead, boolean throwOnWait,
                    boolean stayAliveAfterForce, int exitCode) {
            byte[] bytes = output.getBytes(StandardCharsets.UTF_8);
            this.in = new InputStream() {
                private final ByteArrayInputStream delegate = new ByteArrayInputStream(bytes);
                @Override public int read() throws IOException {
                    if (failRead) throw new IOException("pipe broken");
                    return delegate.read();
                }
                @Override public int read(byte[] b, int off, int len) throws IOException {
                    if (failRead) throw new IOException("pipe broken");
                    return delegate.read(b, off, len);
                }
                @Override public void close() { inClosed.set(true); }
            };
            this.out = new OutputStream() {
                @Override public void write(int b) {}
                @Override public void close() { outClosed.set(true); }
            };
            this.err = new InputStream() {
                @Override public int read() { return -1; }
                @Override public void close() { errClosed.set(true); }
            };
            this.throwOnWait = throwOnWait;
            this.stayAliveAfterForce = stayAliveAfterForce;
            this.exitCode = exitCode;
        }

        @Override public OutputStream getOutputStream() { return out; }
        @Override public InputStream getInputStream() { return in; }
        @Override public InputStream getErrorStream() { return err; }
        @Override public boolean isAlive() { return alive; }
        @Override public int exitValue() {
            if (alive) throw new IllegalThreadStateException();
            return exitCode;
        }
        @Override public int waitFor() throws InterruptedException {
            enteredWait.countDown();
            if (throwOnWait) throw new InterruptedException("interrupted wait");
            alive = false;
            return exitCode;
        }
        @Override public boolean waitFor(long timeout, TimeUnit unit) throws InterruptedException {
            if (Thread.interrupted()) throw new InterruptedException("preset interrupt");
            if (!alive) return true;
            Thread.sleep(Math.min(unit.toMillis(timeout), 25L));
            return !alive;
        }
        @Override public void destroy() { destroyCalls.incrementAndGet(); }
        @Override public Process destroyForcibly() {
            destroyForciblyCalls.incrementAndGet();
            if (!stayAliveAfterForce) alive = false;
            return this;
        }
    }

    public static void main(String[] args) throws Exception {
        // 1) Normal success closes all streams without forced termination.
        Log.WARNINGS.clear();
        FakeProcess ok = new FakeProcess("dmg ok\\n", false, false, false, 0);
        check(MacApps.runUnpack(ok, 2) == R.string.mac_dmg_done, "expected mac_dmg_done");
        check(ok.outClosed.get() && ok.inClosed.get() && ok.errClosed.get(), "streams not closed on success");
        check(ok.destroyForciblyCalls.get() == 0, "must not force-kill exited process");
        check(Log.WARNINGS.isEmpty(), "unexpected warnings on success");

        // 2) Status mappings preserved.
        check(MacApps.runUnpack(new FakeProcess("dmg exists\\n", false, false, false, 1), 2)
                == R.string.mac_dmg_exists, "exists status");
        check(MacApps.runUnpack(new FakeProcess("dmg unsupported\\n", false, false, false, 1), 2)
                == R.string.mac_dmg_unsupported, "unsupported status");
        check(MacApps.runUnpack(new FakeProcess("dmg empty\\n", false, false, false, 1), 2)
                == R.string.mac_dmg_no_apps, "empty status");
        check(MacApps.runUnpack(new FakeProcess("dmg space\\n", false, false, false, 1), 2)
                == R.string.mac_dmg_space, "space status");
        check(MacApps.runUnpack(new FakeProcess("other\\n", false, false, false, 1), 2)
                == R.string.mac_dmg_failed, "fallback status");

        // 3) IOException while helper is still alive closes streams and forcibly reaps it.
        FakeProcess ioFail = new FakeProcess("", true, false, false, 1);
        check(MacApps.runUnpack(ioFail, 2) == R.string.mac_dmg_failed, "ioFail return");
        check(ioFail.outClosed.get() && ioFail.inClosed.get() && ioFail.errClosed.get(),
                "streams not closed on IOException");
        check(ioFail.destroyForciblyCalls.get() == 1 && !ioFail.isAlive(),
                "IOException must forcibly stop and reap");

        // 4) InterruptedException in waitFor forcibly stops/reaps and preserves interrupt status.
        Log.WARNINGS.clear();
        FakeProcess interrupted = new FakeProcess("dmg ok\\n", false, true, false, 0);
        int res = MacApps.runUnpack(interrupted, 2);
        boolean wasInterrupted = Thread.interrupted();
        check(res == R.string.mac_dmg_failed, "interrupted return");
        check(wasInterrupted, "interrupt flag must be preserved");
        check(interrupted.destroyForciblyCalls.get() == 1 && !interrupted.isAlive(),
                "InterruptedException must forcibly stop and reap");
        check(interrupted.outClosed.get() && interrupted.inClosed.get() && interrupted.errClosed.get(),
                "streams not closed on InterruptedException");
        check(Log.WARNINGS.isEmpty(), "reaped child must not warn");

        // 5) Unreapable helper times out within reapSeconds, logs warning, preserves interrupt flag.
        Log.WARNINGS.clear();
        FakeProcess stuck = new FakeProcess("", false, true, true, 0);
        long start = System.nanoTime();
        int stuckRes = MacApps.runUnpack(stuck, 1);
        long elapsedMs = TimeUnit.NANOSECONDS.toMillis(System.nanoTime() - start);
        boolean stuckInterrupted = Thread.interrupted();
        check(stuckRes == R.string.mac_dmg_failed, "stuck return");
        check(stuckInterrupted, "stuck interrupt flag must be preserved");
        check(stuck.destroyForciblyCalls.get() == 1, "stuck must call destroyForcibly");
        check(elapsedMs >= 900 && elapsedMs < 5000, "unexpected reap bound ms=" + elapsedMs);
        check(!Log.WARNINGS.isEmpty(), "unreapable helper must log warning");

        // 6) Real subprocess ignoring SIGTERM is killed and reaped when stdout read fails.
        File dir = Files.createTempDirectory("macapps-cleanup").toFile();
        File pidFile = new File(dir, "child.pid");
        Process real = new ProcessBuilder("/bin/sh", "-c",
                "trap '' TERM; echo $$ > '" + pidFile.getAbsolutePath() + "'; sleep 30")
                .redirectErrorStream(true).start();
        String pid = "";
        try {
            long deadline = System.currentTimeMillis() + 5000;
            while ((!pidFile.exists() || pidFile.length() == 0) && System.currentTimeMillis() < deadline) {
                Thread.sleep(10);
            }
            pid = new String(Files.readAllBytes(pidFile.toPath()), StandardCharsets.UTF_8).trim();
            check(!pid.isEmpty(), "child pid file missing");
            real.getInputStream().close();
            int realRes = MacApps.runUnpack(real, 5);
            check(realRes == R.string.mac_dmg_failed, "real child return");
            check(!real.isAlive(), "real SIGTERM-ignoring child must be dead before return");
            int killCheck = new ProcessBuilder("/bin/kill", "-0", pid).start().waitFor();
            check(killCheck != 0, "SIGTERM-ignoring child PID " + pid + " still alive");
        } finally {
            real.destroyForcibly();
            if (!pid.isEmpty()) {
                new ProcessBuilder("/bin/kill", "-9", pid).start().waitFor();
            }
            pidFile.delete();
            dir.delete();
        }

        // 7) Real subprocess ignoring SIGTERM that closes stdout before exiting:
        //    waitFor() throws InterruptedException; child must be force-killed/reaped
        //    and the caller's interrupt flag preserved.
        File dir2 = Files.createTempDirectory("macapps-cleanup-int").toFile();
        File pidFile2 = new File(dir2, "child.pid");
        Process real2 = new ProcessBuilder("/bin/sh", "-c",
                "trap '' TERM; echo $$ > '" + pidFile2.getAbsolutePath() + "'; exec >&- 2>&-; sleep 30")
                .redirectErrorStream(true).start();
        String pid2 = "";
        try {
            long deadline = System.currentTimeMillis() + 5000;
            while ((!pidFile2.exists() || pidFile2.length() == 0) && System.currentTimeMillis() < deadline) {
                Thread.sleep(10);
            }
            pid2 = new String(Files.readAllBytes(pidFile2.toPath()), StandardCharsets.UTF_8).trim();
            check(!pid2.isEmpty(), "child2 pid file missing");
            Thread.currentThread().interrupt();
            int realRes2 = MacApps.runUnpack(real2, 5);
            boolean realInt2 = Thread.interrupted();
            check(realRes2 == R.string.mac_dmg_failed, "real child2 return");
            check(realInt2, "real child2 interrupt flag must survive");
            check(!real2.isAlive(), "real SIGTERM-ignoring child2 must be dead before return");
            int killCheck2 = new ProcessBuilder("/bin/kill", "-0", pid2).start().waitFor();
            check(killCheck2 != 0, "SIGTERM-ignoring child2 PID " + pid2 + " still alive");
        } finally {
            real2.destroyForcibly();
            if (!pid2.isEmpty()) {
                new ProcessBuilder("/bin/kill", "-9", pid2).start().waitFor();
            }
            pidFile2.delete();
            dir2.delete();
        }

        System.out.println("MACAPPS_CLEANUP_TEST_OK");
    }
}
""",
}


class MacAppsCleanupTest(unittest.TestCase):
    def test_cleanup_behavior(self) -> None:
        with tempfile.TemporaryDirectory(prefix="macapps-test-") as tmp:
            tmp_path = Path(tmp)
            src = tmp_path / "src"
            out = tmp_path / "out"
            out.mkdir()
            for rel, content in STUBS.items():
                p = src / rel
                p.parent.mkdir(parents=True, exist_ok=True)
                p.write_text(content, encoding="utf-8")
            java_files = sorted(str(p) for p in src.rglob("*.java"))
            java_files.append(str(MAC_APPS_JAVA))
            cp_res = subprocess.run(
                ["javac", "--release", "8", "-encoding", "UTF-8", "-Xlint:all", "-Xlint:-options",
                 "-d", str(out), *java_files],
                capture_output=True, text=True,
            )
            self.assertEqual(cp_res.returncode, 0, cp_res.stderr)
            run_res = subprocess.run(
                ["java", "-cp", str(out), "dev.idroid.panel.MacAppsTest"],
                capture_output=True, text=True, timeout=30,
            )
            self.assertEqual(run_res.returncode, 0, run_res.stdout + run_res.stderr)
            self.assertIn("MACAPPS_CLEANUP_TEST_OK", run_res.stdout)


if __name__ == "__main__":
    unittest.main()
