# SPDX-License-Identifier: GPL-3.0-or-later

from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
BOOT_WAIT = ROOT / "app/src/dev/idroid/panel/BootWait.java"
GPU = ROOT / "app/src/dev/idroid/panel/Gpu.java"

HARNESS = """
package dev.idroid.panel;

import java.io.ByteArrayInputStream;
import java.io.ByteArrayOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.concurrent.atomic.AtomicInteger;

public class GpuConverterCleanupHarness {
    static final class TrackingInputStream extends ByteArrayInputStream {
        boolean closed;
        TrackingInputStream() { super(new byte[0]); }
        @Override public void close() throws IOException { closed = true; super.close(); }
    }

    static final class TrackingOutputStream extends ByteArrayOutputStream {
        boolean closed;
        @Override public void close() throws IOException { closed = true; super.close(); }
    }

    static final class FakeProcess extends Process {
        final TrackingInputStream stdout = new TrackingInputStream();
        final TrackingInputStream stderr = new TrackingInputStream();
        final TrackingOutputStream stdin = new TrackingOutputStream();
        final int code;
        final boolean exitOnForceKill;
        boolean alive;
        boolean destroyedForcibly;

        FakeProcess(int code, boolean exitNormally, boolean exitOnForceKill) {
            this.code = code;
            this.exitOnForceKill = exitOnForceKill;
            this.alive = !exitNormally;
        }

        @Override public OutputStream getOutputStream() { return stdin; }
        @Override public InputStream getInputStream() { return stdout; }
        @Override public InputStream getErrorStream() { return stderr; }
        @Override public int waitFor() { alive = false; return code; }
        @Override public boolean waitFor(long timeout, TimeUnit unit) throws InterruptedException {
            if (Thread.interrupted()) throw new InterruptedException("interrupted");
            if (!alive) return true;
            Thread.sleep(Math.min(20L, unit.toMillis(timeout)));
            return !alive;
        }
        @Override public int exitValue() {
            if (alive) throw new IllegalThreadStateException("still alive");
            return code;
        }
        @Override public void destroy() {}
        @Override public Process destroyForcibly() {
            destroyedForcibly = true;
            if (exitOnForceKill) alive = false;
            return this;
        }
        @Override public boolean isAlive() { return alive; }

        void assertStreamsClosed(String label) {
            if (!stdout.closed || !stderr.closed || !stdin.closed) {
                throw new AssertionError(label + ": streams not closed ("
                        + stdout.closed + "," + stderr.closed + "," + stdin.closed + ")");
            }
        }
    }

    public static void main(String[] args) throws Exception {
        AtomicInteger unreaped = new AtomicInteger();

        // 1. Clean zero exit closes streams and returns true.
        FakeProcess ok = new FakeProcess(0, true, true);
        if (!BootWait.awaitProcess(ok, 1, 1, unreaped::incrementAndGet)) {
            throw new AssertionError("expected true on exit 0");
        }
        if (ok.destroyedForcibly) throw new AssertionError("unexpected destroyForcibly on exit 0");
        if (unreaped.get() != 0) throw new AssertionError("unexpected unreaped callback on exit 0");
        ok.assertStreamsClosed("ok");

        // 2. Non-zero exit closes streams and returns false.
        FakeProcess fail = new FakeProcess(2, true, true);
        if (BootWait.awaitProcess(fail, 1, 1, unreaped::incrementAndGet)) {
            throw new AssertionError("expected false on exit 2");
        }
        if (fail.destroyedForcibly) throw new AssertionError("unexpected destroyForcibly on exit 2");
        if (unreaped.get() != 0) throw new AssertionError("unexpected unreaped callback on exit 2");
        fail.assertStreamsClosed("fail");

        // 3. Timeout forcibly destroys, reaps, and closes streams.
        FakeProcess hung = new FakeProcess(0, false, true);
        if (BootWait.awaitProcess(hung, 0, 1, unreaped::incrementAndGet)) {
            throw new AssertionError("expected false on timeout");
        }
        if (!hung.destroyedForcibly) throw new AssertionError("expected destroyForcibly on timeout");
        if (hung.isAlive()) throw new AssertionError("expected child reaped on timeout");
        if (unreaped.get() != 0) throw new AssertionError("unexpected unreaped callback when reaped");
        hung.assertStreamsClosed("timeout");

        // 4. Unreapable child invokes callback, returns false, and closes streams.
        FakeProcess stuck = new FakeProcess(0, false, false);
        if (BootWait.awaitProcess(stuck, 0, 0, unreaped::incrementAndGet)) {
            throw new AssertionError("expected false on stuck child");
        }
        if (!stuck.destroyedForcibly) throw new AssertionError("expected destroyForcibly on stuck child");
        if (unreaped.get() != 1) throw new AssertionError("expected unreaped callback once, got " + unreaped.get());
        stuck.assertStreamsClosed("stuck");

        // 5. Thread interruption stops, reaps, closes streams, and propagates InterruptedException.
        FakeProcess interruptedChild = new FakeProcess(0, false, true);
        AtomicBoolean caught = new AtomicBoolean();
        Thread t = new Thread(() -> {
            Thread.currentThread().interrupt();
            try {
                BootWait.awaitProcess(interruptedChild, 5, 1, unreaped::incrementAndGet);
            } catch (InterruptedException e) {
                caught.set(true);
            }
        });
        t.start();
        t.join(5000);
        if (!caught.get()) throw new AssertionError("expected InterruptedException to propagate");
        if (!interruptedChild.destroyedForcibly) throw new AssertionError("expected destroyForcibly on interrupt");
        if (interruptedChild.isAlive()) throw new AssertionError("expected child reaped on interrupt");
        interruptedChild.assertStreamsClosed("interrupt");
    }
}
"""


class GpuConverterCleanupTest(unittest.TestCase):
    def test_gpu_uses_await_process(self):
        source = GPU.read_text(encoding="utf-8")
        self.assertIn("BootWait.awaitProcess(", source)

    def test_await_process_cleanup(self):
        javac = shutil.which("javac")
        java = shutil.which("java")
        self.assertIsNotNone(javac, "javac not found")
        self.assertIsNotNone(java, "java not found")
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp) / "src"
            classes = Path(tmp) / "classes"
            classes.mkdir()
            harness = src / "dev/idroid/panel/GpuConverterCleanupHarness.java"
            harness.parent.mkdir(parents=True, exist_ok=True)
            harness.write_text(HARNESS, encoding="utf-8")
            compile_res = subprocess.run(
                [javac, "--release", "8", "-encoding", "UTF-8", "-Xlint:all", "-Xlint:-options",
                 "-Werror", "-d", str(classes), str(BOOT_WAIT), str(harness)],
                capture_output=True, text=True,
            )
            self.assertEqual(compile_res.returncode, 0, compile_res.stderr)
            run_res = subprocess.run(
                [java, "-cp", str(classes), "dev.idroid.panel.GpuConverterCleanupHarness"],
                capture_output=True, text=True,
            )
            self.assertEqual(run_res.returncode, 0, run_res.stderr + run_res.stdout)


if __name__ == "__main__":
    unittest.main()
