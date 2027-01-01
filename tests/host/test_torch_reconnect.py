# SPDX-License-Identifier: GPL-3.0-or-later
"""Reconnect the real torch writer after an LED release with no OFF callback."""
from pathlib import Path
import subprocess
import tempfile
import unittest

from test_panel_fallback_publication import block

PANEL = Path(__file__).resolve().parents[2] / "app/src/dev/idroid/panel"

JAVA = r"""
package dev.idroid.panel;
import java.io.*;
import java.nio.*;
import java.util.concurrent.*;

class TorchLink {
    __LINK__

    static class CameraAccessException extends Exception {}
    static class Log { static void w(String tag, String message, Exception e) { throw new AssertionError(e); } }
    static class Build { static class VERSION { static final int SDK_INT = 32; } }
    static class Handler { void post(Runnable job) { job.run(); } }
    void turnOnWithStrengthApi33(int level) { throw new AssertionError(); }

    final LocalSocket first = new LocalSocket(), next = new LocalSocket();
    final Thread writer = new Thread(this::run);
    LocalSocket connect() { return socket = next; }

    class LocalSocket extends ByteArrayOutputStream {
        final CountDownLatch written = new CountDownLatch(1);
        void shutdownInput() throws IOException {}
        void shutdownOutput() throws IOException {}
        OutputStream getOutputStream() {
            if (Thread.holdsLock(hwLock) || Thread.holdsLock(lock)) throw new AssertionError("locked socket I/O");
            return this;
        }
        public void flush() { written.countDown(); }
        void expect(boolean on) throws Exception {
            if (!written.await(3, TimeUnit.SECONDS)) throw new AssertionError("missing status");
            ByteBuffer b = ByteBuffer.wrap(toByteArray()).order(ByteOrder.LITTLE_ENDIAN);
            if (b.remaining() != 16 || b.getInt() != STATUS_MAGIC || ((b.getInt() & FLAG_ON) != 0) != on
                    || b.getFloat(12) != (on ? 1f : 0f)) throw new AssertionError("expected ON=" + on);
        }
    }

    class CameraManager {
        boolean lit;
        void setTorchMode(String id, boolean on) throws CameraAccessException {
            if (!on && callbackHandler != null) {
                // Hold OFF in flight until the awakened writer contends for the hardware lock.
                long start = System.nanoTime();
                while (writer.getState() != Thread.State.BLOCKED) {
                    if (next.size() != 0) throw new AssertionError("published during release");
                    if (System.nanoTime() - start > 2_000_000_000L) throw new AssertionError("no contention");
                    Thread.yield();
                }
            }
            lit = on;
        }
    }

    void check(boolean owned, boolean registered) throws Exception {
        cm = new CameraManager();
        callbackHandler = registered ? new Handler() : null;
        cameraId = "0";
        maxStrength = 1;
        state.configureHardware(true, maxStrength);
        socket = first;
        if (owned) applyRequest(first, REQUEST_ON, 1f);
        else {
            cm.lit = true;
            state.onTorchModeChanged(true, 1);
            publishStatus();
        }
        writer.start();
        try {
            first.expect(true);
            lost(first);
            if (cm.lit == owned) throw new AssertionError("incorrect LED release");
            next.expect(!owned);
        } finally {
            writer.interrupt();
            writer.join(3000);
            if (writer.isAlive()) throw new AssertionError("writer did not stop");
        }
    }

    public static void main(String[] args) throws Exception {
        new TorchLink().check(true, false);  // callback registration failed
        new TorchLink().check(true, true);   // delayed release, no OFF callback
        new TorchLink().check(false, true);  // another app owns the lit LED
    }
}
"""


class TorchReconnectTest(unittest.TestCase):
    def test_status_after_disconnect(self):
        src = (PANEL / "TorchLink.java").read_text(encoding="utf-8")
        # Keep the real state, request, release and writer paths. Stub just the Android endpoints.
        link = [src[src.index("private static final String TAG"):src.index("private final Context app")],
                src[src.index("private final Object lock"):src.index("private TorchLink(Context")],
                block(src, "static int levelToStrength("),
                src[src.index("private void publishStatus("):src.index("private LocalSocket connect(")],
                src[src.index("private void lost("):src.rindex("}")]]
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "TorchLink.java"
            path.write_text(JAVA.replace("__LINK__", "\n".join(link)), encoding="utf-8")
            subprocess.run(["javac", "--release", "8", "-encoding", "UTF-8", "-d", tmp,
                            path, PANEL / "TorchLinkState.java", PANEL / "BootWait.java"], check=True, timeout=30)
            subprocess.run(["java", "-cp", tmp, "dev.idroid.panel.TorchLink"], check=True, timeout=15)


if __name__ == "__main__":
    unittest.main()
