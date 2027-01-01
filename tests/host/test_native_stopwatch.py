# SPDX-License-Identifier: GPL-3.0-or-later
"""Verify NativeStopwatch synchronizes stop() with socket publication in link()."""

from pathlib import Path
import subprocess
import tempfile
import unittest


PANEL = Path(__file__).resolve().parents[2] / "app/src/dev/idroid/panel"

STUBS = {
    "android.content.Context": "",
    "android.util.Log": """
        public static int d(String tag, String msg, Throwable t) { return 0; }
        public static int i(String tag, String msg) { return 0; }
    """,
    "dev.idroid.panel.Device": """
        public enum Device {
            PHONE, WATCH;
            static java.io.File phoneHome, watchHome;
            java.io.File home(android.content.Context c) {
                return this == PHONE ? phoneHome : watchHome;
            }
        }
    """,
    "dev.idroid.panel.NativeCountdown": """
        implements Runnable
        NativeCountdown(android.content.Context c) {}
        public volatile int stopCount;
        public void run() {}
        void stop() { ++stopCount; }
    """,
    "dev.idroid.panel.NativeAlarms": """
        implements Runnable
        NativeAlarms(android.content.Context c) {}
        public volatile int stopCount;
        public void run() {}
        void stop() { ++stopCount; }
    """,
    "dev.idroid.panel.HostSocket": """
        implements java.io.Closeable
        public static volatile Runnable onSecondConnect;
        public static volatile Runnable onSecondSetSoTimeout;
        public static volatile Runnable onRead;
        public static volatile boolean failFirstRead;
        public static final java.util.List<HostSocket> created =
                java.util.Collections.synchronizedList(new java.util.ArrayList<>());
        public static final java.util.concurrent.atomic.AtomicInteger connectCount =
                new java.util.concurrent.atomic.AtomicInteger();
        public static final java.util.concurrent.atomic.AtomicInteger timeoutCount =
                new java.util.concurrent.atomic.AtomicInteger();
        public final java.util.concurrent.atomic.AtomicInteger closeCount =
                new java.util.concurrent.atomic.AtomicInteger();
        public final java.util.concurrent.atomic.AtomicInteger writeCount =
                new java.util.concurrent.atomic.AtomicInteger();
        public volatile Runnable onClose;
        public volatile boolean failRead;
        public volatile int timeoutMs;
        private final java.util.concurrent.CountDownLatch closed =
                new java.util.concurrent.CountDownLatch(1);
        private final java.io.InputStream in = new java.io.InputStream() {
            @Override public int read() throws java.io.IOException {
                byte[] b = new byte[1];
                int n = read(b, 0, 1);
                return n < 0 ? -1 : (b[0] & 0xff);
            }
            @Override public int read(byte[] b, int off, int len) throws java.io.IOException {
                if (failRead) throw new java.io.IOException("simulated peer failure");
                Runnable hook = onRead;
                if (hook != null) hook.run();
                try {
                    closed.await(5, java.util.concurrent.TimeUnit.SECONDS);
                } catch (InterruptedException e) {
                    Thread.currentThread().interrupt();
                }
                throw new java.io.IOException("socket closed");
            }
        };
        private final java.io.OutputStream out = new java.io.OutputStream() {
            @Override public void write(int b) { writeCount.incrementAndGet(); }
            @Override public void write(byte[] b, int off, int len) { writeCount.incrementAndGet(); }
        };
        public static HostSocket connect(java.io.File path) throws java.io.IOException {
            HostSocket s = new HostSocket();
            created.add(s);
            if (created.size() == 1 && failFirstRead) {
                failFirstRead = false;
                s.failRead = true;
            }
            if (connectCount.incrementAndGet() == 2) {
                Runnable hook = onSecondConnect;
                if (hook != null) {
                    onSecondConnect = null;
                    hook.run();
                }
            }
            return s;
        }
        public void setSoTimeout(int ms) {
            timeoutMs = ms;
            if (timeoutCount.incrementAndGet() == 2) {
                Runnable hook = onSecondSetSoTimeout;
                if (hook != null) {
                    onSecondSetSoTimeout = null;
                    hook.run();
                }
            }
        }
        public java.io.InputStream getInputStream() { return in; }
        public java.io.OutputStream getOutputStream() { return out; }
        public void close() throws java.io.IOException {
            closeCount.incrementAndGet();
            closed.countDown();
            Runnable hook = onClose;
            if (hook != null) {
                onClose = null;
                hook.run();
            }
        }
    """,
}

DRIVER = """package dev.idroid.panel;

import android.content.Context;
import java.io.File;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicBoolean;

public class NativeStopwatchStopTest {
    private static void check(boolean ok, String msg) {
        if (!ok) throw new AssertionError("FAIL: " + msg);
    }

    private static Thread findStopwatchThread(String name) {
        ThreadGroup g = Thread.currentThread().getThreadGroup();
        while (g.getParent() != null) g = g.getParent();
        Thread[] threads = new Thread[g.activeCount() + 16];
        int n = g.enumerate(threads, true);
        for (int i = 0; i < n; i++) {
            if (threads[i] != null && name.equals(threads[i].getName())) return threads[i];
        }
        return null;
    }

    public static void main(String[] args) throws Exception {
        Device.phoneHome = new File(args[0], "phone");
        Device.watchHome = new File(args[0], "watch");
        File pSock = new File(Device.phoneHome, "root/private/var/tmp/idroid-native-clock.sock");
        File wSock = new File(Device.watchHome, "root/private/var/tmp/idroid-native-clock.sock");
        pSock.getParentFile().mkdirs();
        wSock.getParentFile().mkdirs();
        pSock.createNewFile();
        wSock.createNewFile();

        // Case 1: stop() runs right after second connect returns and before link() publishes.
        HostSocket.created.clear();
        HostSocket.connectCount.set(0);
        CountDownLatch enteredSecondConnect = new CountDownLatch(1);
        CountDownLatch allowReturn = new CountDownLatch(1);
        AtomicBoolean stopDone = new AtomicBoolean();
        HostSocket.onSecondConnect = () -> {
            enteredSecondConnect.countDown();
            try {
                if (!allowReturn.await(5, TimeUnit.SECONDS)) {
                    throw new AssertionError("timed out waiting for stop()");
                }
            } catch (InterruptedException e) {
                Thread.currentThread().interrupt();
            }
        };
        NativeStopwatch.start(new Context(), false);
        check(enteredSecondConnect.await(5, TimeUnit.SECONDS), "second connect reached");
        Thread t1 = findStopwatchThread("native-stopwatch");
        check(t1 != null, "native-stopwatch thread started");
        NativeStopwatch.stop();
        stopDone.set(true);
        allowReturn.countDown();
        t1.join(5000);
        check(!t1.isAlive(), "native-stopwatch exited after stop() during connect");
        check(stopDone.get(), "stop completed");
        check(HostSocket.created.size() == 2, "two sockets connected");
        for (int i = 0; i < 2; i++) {
            HostSocket s = HostSocket.created.get(i);
            check(s.closeCount.get() >= 1, "socket " + i + " closed");
            check(s.timeoutMs == 0, "socket " + i + " was not configured after stop()");
            check(s.writeCount.get() == 0, "socket " + i + " sent no READ after stop()");
        }

        // Case 2: stop() interrupts an active link while both readers are blocked,
        // closing both sockets before stop() returns (before join() or follow() cleanup).
        HostSocket.created.clear();
        HostSocket.connectCount.set(0);
        HostSocket.timeoutCount.set(0);
        CountDownLatch enteredBothReads = new CountDownLatch(2);
        HostSocket.onRead = enteredBothReads::countDown;
        NativeStopwatch.start(new Context(), false);
        check(enteredBothReads.await(5, TimeUnit.SECONDS), "both follow() readers blocked in read");
        HostSocket.onRead = null;
        Thread t2 = findStopwatchThread("native-stopwatch");
        check(t2 != null, "second native-stopwatch thread started");
        NativeStopwatch.stop();
        check(HostSocket.created.size() == 2, "two sockets opened in case 2");
        for (int i = 0; i < 2; i++) {
            check(HostSocket.created.get(i).closeCount.get() >= 1,
                    "active socket " + i + " closed by stop() before join");
        }
        t2.join(5000);
        check(!t2.isAlive(), "second native-stopwatch exited promptly after stop()");

        // Case 3: stop() after setSoTimeout() and before worker startup must not start worker or send READ.
        HostSocket.created.clear();
        HostSocket.connectCount.set(0);
        HostSocket.timeoutCount.set(0);
        CountDownLatch afterTimeout = new CountDownLatch(1);
        CountDownLatch allowStart = new CountDownLatch(1);
        HostSocket.onSecondSetSoTimeout = () -> {
            afterTimeout.countDown();
            try {
                if (!allowStart.await(5, TimeUnit.SECONDS)) {
                    throw new AssertionError("timed out waiting for stop() in case 3");
                }
            } catch (InterruptedException e) {
                Thread.currentThread().interrupt();
            }
        };
        NativeStopwatch.start(new Context(), false);
        check(afterTimeout.await(5, TimeUnit.SECONDS), "second setSoTimeout reached");
        Thread t3 = findStopwatchThread("native-stopwatch");
        check(t3 != null, "third native-stopwatch thread started");
        NativeStopwatch.stop();
        allowStart.countDown();
        t3.join(5000);
        check(!t3.isAlive(), "third native-stopwatch exited after stop() before worker start");
        check(HostSocket.created.size() == 2, "two sockets opened in case 3");
        for (int i = 0; i < 2; i++) {
            HostSocket s = HostSocket.created.get(i);
            check(s.closeCount.get() >= 1, "case 3 socket " + i + " closed");
            check(s.writeCount.get() == 0, "case 3 socket " + i + " sent no READ after stop()");
        }

        // Case 4: stop() while disconnect() is paused closing phoneLink must still close watchLink immediately.
        HostSocket.created.clear();
        HostSocket.connectCount.set(0);
        HostSocket.timeoutCount.set(0);
        HostSocket.failFirstRead = true;
        CountDownLatch pausedInPhoneClose = new CountDownLatch(1);
        CountDownLatch releasePhoneClose = new CountDownLatch(1);
        CountDownLatch watchInRead = new CountDownLatch(1);
        HostSocket.onSecondConnect = () -> {
            HostSocket.created.get(0).onClose = () -> {
                pausedInPhoneClose.countDown();
                try {
                    if (!releasePhoneClose.await(5, TimeUnit.SECONDS)) {
                        throw new AssertionError("timed out waiting for stop() in case 4");
                    }
                } catch (InterruptedException e) {
                    Thread.currentThread().interrupt();
                }
            };
        };
        HostSocket.onRead = watchInRead::countDown;
        NativeStopwatch.start(new Context(), false);
        check(watchInRead.await(5, TimeUnit.SECONDS), "watch reader entered read in case 4");
        check(pausedInPhoneClose.await(5, TimeUnit.SECONDS), "disconnect paused closing phone socket");
        HostSocket.onRead = null;
        check(HostSocket.created.get(1).closeCount.get() == 0,
                "watch socket still open before stop() in case 4");
        Thread t4 = findStopwatchThread("native-stopwatch");
        check(t4 != null, "fourth native-stopwatch thread started");
        NativeStopwatch.stop();
        check(HostSocket.created.get(1).closeCount.get() >= 1,
                "watch socket closed by stop() while disconnect paused on phone socket");
        releasePhoneClose.countDown();
        t4.join(5000);
        check(!t4.isAlive(), "fourth native-stopwatch exited promptly after stop()");
        System.out.println("NativeStopwatchStopTest: ok");
    }
}
"""


def write_stub(root: Path, fqcn: str, body: str) -> None:
    parts = fqcn.split(".")
    pkg = ".".join(parts[:-1])
    cls = parts[-1]
    stripped = body.strip()
    if stripped.startswith(f"public enum {cls}"):
        out = root / Path(*parts[:-1]) / f"{cls}.java"
        out.parent.mkdir(parents=True, exist_ok=True)
        out.write_text(f"package {pkg};\n{stripped}\n", encoding="utf-8")
        return
    header = f"public class {cls}"
    if stripped.startswith("extends ") or stripped.startswith("implements "):
        first, *rest = stripped.split("\n", 1)
        header = f"{header} {first.strip()}"
        stripped = rest[0].strip() if rest else ""
    out = root / Path(*parts[:-1]) / f"{cls}.java"
    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_text(f"package {pkg};\n{header} {{\n{stripped}\n}}\n", encoding="utf-8")


class NativeStopwatchStopTest(unittest.TestCase):
    def test_stop_synchronization(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            src = root / "src"
            out = root / "out"
            home = root / "home"
            out.mkdir()
            home.mkdir()
            for fqcn, body in STUBS.items():
                write_stub(src, fqcn, body)
            driver = src / "dev/idroid/panel/NativeStopwatchStopTest.java"
            driver.parent.mkdir(parents=True, exist_ok=True)
            driver.write_text(DRIVER, encoding="utf-8")
            java_files = [str(p) for p in src.rglob("*.java")]
            java_files.append(str(PANEL / "NativeStopwatch.java"))
            java_files.append(str(PANEL / "StopwatchPair.java"))
            comp = subprocess.run(
                [
                    "javac",
                    "--release",
                    "8",
                    "-Xlint:all",
                    "-Xlint:-options",
                    "-encoding",
                    "UTF-8",
                    "-d",
                    str(out),
                    *java_files,
                ],
                capture_output=True,
                text=True,
            )
            self.assertEqual(comp.returncode, 0, comp.stdout + comp.stderr)
            run = subprocess.run(
                ["java", "-cp", str(out), "dev.idroid.panel.NativeStopwatchStopTest", str(home)],
                capture_output=True,
                text=True,
                timeout=15,
            )
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)


if __name__ == "__main__":
    unittest.main()
