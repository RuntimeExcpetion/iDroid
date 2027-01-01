# SPDX-License-Identifier: GPL-3.0-or-later
"""Verify BluetoothOutput defers AudioTrack.release() until active play() exits."""

from pathlib import Path
import subprocess
import tempfile
import unittest


PANEL = Path(__file__).resolve().parents[2] / "app/src/dev/idroid/panel"

STUBS = {
    "android.bluetooth.BluetoothAdapter": """
        public static boolean checkBluetoothAddress(String address) { return true; }
        public android.bluetooth.BluetoothDevice getRemoteDevice(String addr) { return null; }
        public int getProfileConnectionState(int profile) { return 2; }
    """,
    "android.bluetooth.BluetoothDevice": """
        public static final int TRANSPORT_BREDR = 1;
        private final String address;
        public BluetoothDevice(String address) { this.address = address; }
        public String getAddress() { return address; }
        public Object getBondStatus(int transport) { return Boolean.TRUE; }
        public android.bluetooth.EncryptionStatus getEncryptionStatus(int transport) {
            return new android.bluetooth.EncryptionStatus();
        }
    """,
    "android.bluetooth.BluetoothProfile": """
        public static final int A2DP = 2;
        public static final int STATE_CONNECTED = 2;
    """,
    "android.bluetooth.EncryptionStatus": """
        public int getKeySize() { return 16; }
    """,
    "android.content.Context": """
        public static android.media.AudioManager audioManager;
        public Context getApplicationContext() { return this; }
        @SuppressWarnings("unchecked")
        public <T> T getSystemService(Class<T> c) {
            return c == android.media.AudioManager.class ? (T) audioManager : null;
        }
    """,
    "android.media.AudioAttributes": """
        public static class Builder {
            public static final int USAGE_MEDIA = 1;
            public static final int CONTENT_TYPE_MUSIC = 2;
            public Builder setUsage(int u) { return this; }
            public Builder setContentType(int t) { return this; }
            public AudioAttributes build() { return new AudioAttributes(); }
        }
        public static final int USAGE_MEDIA = 1;
        public static final int CONTENT_TYPE_MUSIC = 2;
    """,
    "android.media.AudioDeviceInfo": """
        public static final int TYPE_BLUETOOTH_A2DP = 8;
        private final String address;
        public AudioDeviceInfo(String address) { this.address = address; }
        public int getType() { return TYPE_BLUETOOTH_A2DP; }
        public String getAddress() { return address; }
    """,
    "android.media.AudioFormat": """
        public static final int ENCODING_PCM_16BIT = 2;
        public static final int CHANNEL_OUT_STEREO = 12;
        public static class Builder {
            public Builder setEncoding(int e) { return this; }
            public Builder setChannelMask(int m) { return this; }
            public Builder setSampleRate(int r) { return this; }
            public AudioFormat build() { return new AudioFormat(); }
        }
    """,
    "android.media.AudioManager": """
        public static final int GET_DEVICES_OUTPUTS = 2;
        public AudioDeviceInfo[] outputs = new AudioDeviceInfo[0];
        public AudioDeviceInfo[] getDevices(int flags) { return outputs; }
    """,
    "android.media.AudioTrack": """
        public static final int MODE_STREAM = 1;
        public static final java.util.List<AudioTrack> created =
                java.util.Collections.synchronizedList(new java.util.ArrayList<>());
        public static volatile boolean nextSetPreferredResult = true;
        public static volatile boolean nextPlayThrows;
        public static volatile AudioDeviceInfo routed;
        public static volatile Runnable onGetRouted;
        public static volatile Runnable onWrite;
        public static volatile Runnable onPause;
        public final java.util.concurrent.atomic.AtomicInteger pauseCount =
                new java.util.concurrent.atomic.AtomicInteger();
        public final java.util.concurrent.atomic.AtomicInteger flushCount =
                new java.util.concurrent.atomic.AtomicInteger();
        public final java.util.concurrent.atomic.AtomicInteger releaseCount =
                new java.util.concurrent.atomic.AtomicInteger();
        public final java.util.concurrent.atomic.AtomicInteger releasedDuringCall =
                new java.util.concurrent.atomic.AtomicInteger();
        public boolean setPreferredDevice(AudioDeviceInfo info) { return nextSetPreferredResult; }
        public void play() {
            if (nextPlayThrows) throw new IllegalStateException("play failed");
        }
        public java.util.List<AudioDeviceInfo> getRoutedDevices() {
            Runnable hook = onGetRouted;
            if (hook != null) {
                onGetRouted = null;
                hook.run();
            }
            if (releaseCount.get() > 0) releasedDuringCall.incrementAndGet();
            return routed == null
                    ? java.util.Collections.<AudioDeviceInfo>emptyList()
                    : java.util.Collections.singletonList(routed);
        }
        public int write(short[] audioData, int offsetInShorts, int sizeInShorts) {
            Runnable hook = onWrite;
            if (hook != null) {
                onWrite = null;
                hook.run();
            }
            if (releaseCount.get() > 0) releasedDuringCall.incrementAndGet();
            return sizeInShorts;
        }
        public void pause() {
            pauseCount.incrementAndGet();
            Runnable hook = onPause;
            if (hook != null) {
                onPause = null;
                hook.run();
            }
        }
        public void flush() { flushCount.incrementAndGet(); }
        public void release() { releaseCount.incrementAndGet(); }
        public static class Builder {
            public Builder setAudioAttributes(AudioAttributes a) { return this; }
            public Builder setAudioFormat(AudioFormat f) { return this; }
            public Builder setTransferMode(int m) { return this; }
            public AudioTrack build() {
                AudioTrack t = new AudioTrack();
                created.add(t);
                return t;
            }
        }
    """,
    "android.net.LocalSocket": """
        implements java.io.Closeable
        public java.io.FileDescriptor getFileDescriptor() { return new java.io.FileDescriptor(); }
        public void close() throws java.io.IOException {}
    """,
    "android.os.SystemClock": """
        public static long elapsedRealtime() { return 0; }
    """,
    "android.system.ErrnoException": """
        extends Exception
        private static final long serialVersionUID = 1L;
    """,
    "android.system.Os": """
        public static int poll(StructPollfd[] fds, int timeoutMs) throws ErrnoException { return 0; }
        public static int read(java.io.FileDescriptor fd, byte[] b, int off, int len) throws ErrnoException { return 0; }
        public static int write(java.io.FileDescriptor fd, byte[] b, int off, int len) throws ErrnoException { return len; }
    """,
    "android.system.OsConstants": """
        public static final int POLLIN = 1;
    """,
    "android.system.StructPollfd": """
        public java.io.FileDescriptor fd;
        public short events;
        public short revents;
    """,
    "dev.idroid.panel.BluetoothCarPlay": """
        static final class Session {
            boolean joining() { return false; }
            void attachOwner() {}
            void pump() {}
            boolean consumeReattachNeeded() { return false; }
            boolean hasAttachedSocket() { return false; }
            int keySize() { return 16; }
            void close() {}
        }
    """,
    "dev.idroid.panel.BluetoothLink": """
        static android.bluetooth.BluetoothAdapter adapter(android.content.Context c) { return null; }
        static boolean permitted(android.content.Context c) { return false; }
    """,
    "dev.idroid.panel.BluetoothSink": """
        static final int MTU = 1000;
        interface Output {
            void send(byte[] pdu) throws java.io.IOException;
            void play(int rate, short[] samples, int count) throws java.io.IOException;
            void pause();
        }
        BluetoothSink(Output o) {}
        BluetoothSink(Output o, Object car, boolean audio) {}
        void startCarPlayClient() {}
        void restartCarPlayClient() {}
        void receive(byte[] pdu) {}
        void close() {}
    """,
    "dev.idroid.panel.CarPlay": """
        static boolean enabled(android.content.Context c) { return false; }
    """,
    "dev.idroid.panel.Kernel": """
        static int generation() { return 1; }
        static boolean carPlayBluetooth() { return false; }
    """,
}

DRIVER = """package dev.idroid.panel;

import android.bluetooth.BluetoothDevice;
import android.content.Context;
import android.media.AudioDeviceInfo;
import android.media.AudioManager;
import android.media.AudioTrack;
import android.net.LocalSocket;
import java.io.IOException;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicReference;

public class BluetoothOutputReleaseTest {
    private static void check(boolean ok, String msg) {
        if (!ok) throw new AssertionError("FAIL: " + msg);
    }

    private static void reset() {
        AudioTrack.created.clear();
        AudioTrack.nextSetPreferredResult = true;
        AudioTrack.nextPlayThrows = false;
        AudioTrack.onGetRouted = null;
        AudioTrack.onWrite = null;
        AudioTrack.onPause = null;
    }

    public static void main(String[] args) throws Exception {
        String addr = "AA:BB:CC:DD:EE:FF";
        AudioManager am = new AudioManager();
        AudioDeviceInfo devInfo = new AudioDeviceInfo(addr);
        am.outputs = new AudioDeviceInfo[] {devInfo};
        Context.audioManager = am;
        AudioTrack.routed = devInfo;
        BluetoothDevice bt = new BluetoothDevice(addr);
        short[] pcm = new short[32];

        // Case 1: pause() runs concurrently while play() is inside getRoutedDevices().
        reset();
        BluetoothOutput out1 = new BluetoothOutput(new Context(), bt, new LocalSocket(), null);
        CountDownLatch inRouted = new CountDownLatch(1);
        CountDownLatch allowPlayExit = new CountDownLatch(1);
        AtomicReference<Throwable> err1 = new AtomicReference<>();
        AudioTrack.onGetRouted = () -> {
            inRouted.countDown();
            try {
                if (!allowPlayExit.await(5, TimeUnit.SECONDS)) {
                    throw new AssertionError("timed out waiting for pause()");
                }
            } catch (InterruptedException e) {
                Thread.currentThread().interrupt();
            }
        };
        Thread writer1 = new Thread(() -> {
            try {
                out1.play(48000, pcm, pcm.length);
            } catch (Throwable t) {
                err1.set(t);
            }
        });
        writer1.start();
        check(inRouted.await(5, TimeUnit.SECONDS), "play() reached getRoutedDevices()");
        AudioTrack t1 = AudioTrack.created.get(0);
        out1.pause();
        check(t1.pauseCount.get() == 1, "pause() paused active track immediately");
        check(t1.flushCount.get() == 1, "pause() flushed active track immediately");
        check(t1.releaseCount.get() == 0, "release() deferred while play() still holds track");
        allowPlayExit.countDown();
        writer1.join(5000);
        check(!writer1.isAlive(), "writer1 finished");
        check(err1.get() == null, "writer1 succeeded: " + err1.get());
        check(t1.releasedDuringCall.get() == 0, "track was never released during play()");
        check(t1.releaseCount.get() == 1, "track released exactly once after play() exited");

        // Case 2: pause() runs while play() is blocked inside write().
        reset();
        BluetoothOutput out2 = new BluetoothOutput(new Context(), bt, new LocalSocket(), null);
        CountDownLatch inWrite = new CountDownLatch(1);
        CountDownLatch paused = new CountDownLatch(1);
        AtomicReference<Throwable> err2 = new AtomicReference<>();
        AudioTrack.onWrite = () -> {
            inWrite.countDown();
            try {
                if (!paused.await(5, TimeUnit.SECONDS)) {
                    throw new AssertionError("timed out waiting for pause() wakeup");
                }
            } catch (InterruptedException e) {
                Thread.currentThread().interrupt();
            }
        };
        AudioTrack.onPause = paused::countDown;
        Thread writer2 = new Thread(() -> {
            try {
                out2.play(48000, pcm, pcm.length);
            } catch (Throwable t) {
                err2.set(t);
            }
        });
        writer2.start();
        check(inWrite.await(5, TimeUnit.SECONDS), "play() reached write()");
        AudioTrack t2 = AudioTrack.created.get(0);
        out2.pause();
        writer2.join(5000);
        check(err2.get() == null, "writer2 succeeded: " + err2.get());
        check(t2.releasedDuringCall.get() == 0, "track was never released during write()");
        check(t2.releaseCount.get() == 1, "track released exactly once after write() exited");

        // Case 3: Replacing a retiring track with a new track isolates refcounts.
        reset();
        BluetoothOutput out3 = new BluetoothOutput(new Context(), bt, new LocalSocket(), null);
        CountDownLatch inFirstWrite = new CountDownLatch(1);
        CountDownLatch finishFirst = new CountDownLatch(1);
        AudioTrack.onWrite = () -> {
            inFirstWrite.countDown();
            try {
                finishFirst.await(5, TimeUnit.SECONDS);
            } catch (InterruptedException e) {
                Thread.currentThread().interrupt();
            }
        };
        Thread oldWriter = new Thread(() -> {
            try { out3.play(48000, pcm, pcm.length); } catch (IOException ignored) {}
        });
        oldWriter.start();
        check(inFirstWrite.await(5, TimeUnit.SECONDS), "oldWriter entered write()");
        AudioTrack oldTrack = AudioTrack.created.get(0);
        out3.pause();
        check(oldTrack.releaseCount.get() == 0, "oldTrack still held by oldWriter");
        out3.play(48000, pcm, pcm.length);
        check(AudioTrack.created.size() == 2, "new play() created replacement track");
        AudioTrack newTrack = AudioTrack.created.get(1);
        check(newTrack.releaseCount.get() == 0, "newTrack active");
        finishFirst.countDown();
        oldWriter.join(5000);
        check(oldTrack.releaseCount.get() == 1, "oldTrack released once");
        check(newTrack.releaseCount.get() == 0, "newTrack unaffected by oldTrack release");
        out3.stop();
        check(newTrack.releaseCount.get() == 1, "newTrack released once on stop()");

        // Case 4: setPreferredDevice failure releases created AudioTrack without storing it.
        reset();
        BluetoothOutput out4 = new BluetoothOutput(new Context(), bt, new LocalSocket(), null);
        AudioTrack.nextSetPreferredResult = false;
        boolean threw = false;
        try {
            out4.play(48000, pcm, pcm.length);
        } catch (IOException expected) {
            threw = true;
        }
        check(threw, "setPreferredDevice=false threw IOException");
        check(AudioTrack.created.size() == 1 && AudioTrack.created.get(0).releaseCount.get() == 1,
                "failed AudioTrack released immediately");
        AudioTrack.nextSetPreferredResult = true;
        out4.play(48000, pcm, pcm.length);
        check(AudioTrack.created.size() == 2, "subsequent play() created a fresh track");
        out4.pause();
        check(AudioTrack.created.get(1).releaseCount.get() == 1, "fresh track released on pause()");

        // Case 5: idle pause() releases synchronously.
        check(AudioTrack.created.get(1).pauseCount.get() == 1
                && AudioTrack.created.get(1).flushCount.get() == 1,
                "idle pause() paused and flushed");
        System.out.println("BluetoothOutputReleaseTest: ok");
    }
}
"""


def write_stub(root: Path, fqcn: str, body: str) -> None:
    parts = fqcn.split(".")
    pkg = ".".join(parts[:-1])
    cls = parts[-1]
    stripped = body.strip()
    if stripped.startswith("interface "):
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


class BluetoothOutputReleaseTest(unittest.TestCase):
    def test_release_waits_for_active_play(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            src = root / "src"
            out = root / "out"
            out.mkdir()
            for fqcn, body in STUBS.items():
                write_stub(src, fqcn, body)
            driver = src / "dev/idroid/panel/BluetoothOutputReleaseTest.java"
            driver.parent.mkdir(parents=True, exist_ok=True)
            driver.write_text(DRIVER, encoding="utf-8")
            java_files = [str(p) for p in src.rglob("*.java")]
            java_files.append(str(PANEL / "BluetoothOutput.java"))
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
                ["java", "-cp", str(out), "dev.idroid.panel.BluetoothOutputReleaseTest"],
                capture_output=True,
                text=True,
                timeout=15,
            )
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)


if __name__ == "__main__":
    unittest.main()
