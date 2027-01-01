# SPDX-License-Identifier: GPL-3.0-or-later
"""Verify RichTapHaptics stops replaced tap players and serializes tap() with stopTap()."""

from pathlib import Path
import subprocess
import tempfile
import unittest


PANEL = Path(__file__).resolve().parents[2] / "app/src/dev/idroid/panel"

PURE_SOURCES = [
    "HapticDetector.java",
    "Haptics.java",
    "RichTapHaptics.java",
    "RichTapWorker.java",
]

STUBS = {
    "android.content.Context": """
        public static final String VIBRATOR_SERVICE = "vibrator";
        public Object getSystemService(String name) { return new android.os.Vibrator(); }
    """,
    "android.media.AudioAttributes": """
        public static final int USAGE_GAME = 14;
        public static final int CONTENT_TYPE_SONIFICATION = 4;
        public static final class Builder {
            public Builder setUsage(int u) { return this; }
            public Builder setContentType(int c) { return this; }
            public AudioAttributes build() { return new AudioAttributes(); }
        }
    """,
    "android.os.Build": """
        public static String DEVICE = "haotian";
        public static String MANUFACTURER = "Xiaomi";
        public static final class VERSION { public static final int SDK_INT = 37; }
    """,
    "android.os.DynamicEffect": """
        public final String json;
        private DynamicEffect(String json) { this.json = json; }
        public static DynamicEffect create(String json) {
            if (android.os.HapticPlayer.failCreate != null) throw android.os.HapticPlayer.failCreate;
            return new DynamicEffect(json);
        }
    """,
    "android.os.Handler": """
        public static final java.util.List<Runnable> pending = new java.util.ArrayList<>();
        public Handler(Looper looper) {}
        public void removeCallbacks(Runnable r) { pending.remove(r); }
        public boolean postDelayed(Runnable r, long delayMs) { pending.add(r); return true; }
    """,
    "android.os.HapticPlayer": """
        public static java.util.concurrent.ExecutorService mExcutor;
        public static final java.util.List<HapticPlayer> created =
                java.util.Collections.synchronizedList(new java.util.ArrayList<>());
        public static final java.util.List<String> events =
                java.util.Collections.synchronizedList(new java.util.ArrayList<>());
        public static volatile RuntimeException failCreate;
        public static volatile RuntimeException failStop;
        public static volatile java.util.concurrent.CountDownLatch inNewPlayer;
        public static volatile java.util.concurrent.CountDownLatch inStart;
        public static volatile java.util.concurrent.CountDownLatch allowStart;
        public static volatile boolean hookOnConstruct;
        public static volatile boolean hookOnStart;
        public android.os.VibrationAttributes mAttributes;
        public final int id;
        public volatile int startCount;
        public volatile int stopCount;
        public HapticPlayer(DynamicEffect effect) {
            this.id = created.size() + 1;
            created.add(this);
            if (hookOnConstruct && inNewPlayer != null) {
                hookOnConstruct = false;
                inNewPlayer.countDown();
                try {
                    if (allowStart != null) allowStart.await(5, java.util.concurrent.TimeUnit.SECONDS);
                } catch (InterruptedException e) {
                    Thread.currentThread().interrupt();
                }
            }
        }
        public static boolean isAvailable() { return true; }
        public static String getVersion() { return "1.0"; }
        public void start(int loop, int interval, int amplitude) {
            startCount++;
            events.add("start:" + id);
            if (hookOnStart && inStart != null) {
                hookOnStart = false;
                inStart.countDown();
                try {
                    if (allowStart != null) allowStart.await(5, java.util.concurrent.TimeUnit.SECONDS);
                } catch (InterruptedException e) {
                    Thread.currentThread().interrupt();
                }
            }
        }
        public void stop() {
            if (failStop != null) throw failStop;
            stopCount++;
            events.add("stop:" + id);
        }
    """,
    "android.os.Looper": """
        public static Looper myLooper() { return new Looper(); }
    """,
    "android.os.SystemClock": """
        public static long now;
        public static long uptimeMillis() { return now; }
    """,
    "android.os.VibrationAttributes": """
        public static final int USAGE_HARDWARE_FEEDBACK = 50;
        public static final class Builder {
            public Builder setUsage(int u) { return this; }
            public VibrationAttributes build() { return new VibrationAttributes(); }
        }
    """,
    "android.os.VibrationEffect": """
        public static final int EFFECT_TICK = 0, EFFECT_CLICK = 1, EFFECT_HEAVY_CLICK = 2;
        public static final int DEFAULT_AMPLITUDE = -1;
        public static final class Composition {
            public static final int PRIMITIVE_CLICK = 1, PRIMITIVE_TICK = 7;
            public Composition addPrimitive(int id, float scale) { return this; }
            public VibrationEffect compose() { return new VibrationEffect(); }
        }
        public static Composition startComposition() { return new Composition(); }
        public static VibrationEffect createPredefined(int effectId) { return new VibrationEffect(); }
        public static VibrationEffect createOneShot(long ms, int amp) { return new VibrationEffect(); }
    """,
    "android.os.Vibrator": """
        public static int vibrateCalls;
        public static final int VIBRATION_EFFECT_SUPPORT_YES = 1;
        public boolean hasVibrator() { return true; }
        public boolean hasAmplitudeControl() { return true; }
        public boolean areAllPrimitivesSupported(int... ids) { return false; }
        public int[] areEffectsSupported(int... ids) { return new int[ids.length]; }
        public void vibrate(VibrationEffect e, android.media.AudioAttributes a) { vibrateCalls++; }
        public void cancel() {}
    """,
    "android.util.Log": """
        public static int i(String t, String s) { return 0; }
        public static int w(String t, String s) { return 0; }
        public static int w(String t, String s, Throwable e) { return 0; }
    """,
    "dev.idroid.panel.LinearMotorHaptics": """
        static Haptics create(android.content.Context c) { return null; }
    """,
    "org.lsposed.hiddenapibypass.HiddenApiBypass": """
        public static java.util.List<java.lang.reflect.Field> getStaticFields(Class<?> c) {
            return java.util.Arrays.asList(c.getDeclaredFields());
        }
        public static java.util.List<java.lang.reflect.Field> getInstanceFields(Class<?> c) {
            return java.util.Arrays.asList(c.getDeclaredFields());
        }
    """,
}

DRIVER = r"""
package dev.idroid.panel;

import android.content.Context;
import android.os.Handler;
import android.os.HapticPlayer;
import android.os.Vibrator;
import java.lang.reflect.Field;
import java.util.Arrays;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicReference;

public final class RichTapHapticsHostTest {
    private static void reset() {
        HapticPlayer.created.clear();
        HapticPlayer.events.clear();
        HapticPlayer.failCreate = null;
        HapticPlayer.failStop = null;
        HapticPlayer.inNewPlayer = null;
        HapticPlayer.inStart = null;
        HapticPlayer.allowStart = null;
        HapticPlayer.hookOnConstruct = false;
        HapticPlayer.hookOnStart = false;
        HapticPlayer.mExcutor = null;
        Handler.pending.clear();
        Vibrator.vibrateCalls = 0;
    }

    private static boolean isFailed(RichTapHaptics h) throws Exception {
        Field f = RichTapHaptics.class.getDeclaredField("failed");
        f.setAccessible(true);
        return f.getBoolean(h);
    }

    private static Object tapPlayerOf(RichTapHaptics h) throws Exception {
        Field f = RichTapHaptics.class.getDeclaredField("tapPlayer");
        f.setAccessible(true);
        return f.get(h);
    }

    private static void assertEq(String msg, Object want, Object got) {
        if (want == null ? got != null : !want.equals(got)) {
            throw new AssertionError(msg + ": want=" + want + " got=" + got);
        }
    }

    public static void main(String[] args) throws Exception {
        Context ctx = new Context();

        // 1. Rapid back-to-back tap() stops the previous player before starting the next.
        reset();
        RichTapHaptics h = RichTapHaptics.create(ctx);
        if (h == null) throw new AssertionError("RichTapHaptics.create returned null");
        h.tap(0.5f, 120f);
        h.tap(0.8f, 160f);
        assertEq("rapid events", Arrays.asList("start:1", "stop:1", "start:2"), HapticPlayer.events);
        assertEq("fallback count", 0, Vibrator.vibrateCalls);
        h.sustainEnd();
        assertEq("after sustainEnd", Arrays.asList("start:1", "stop:1", "start:2", "stop:2"), HapticPlayer.events);
        assertEq("failed flag", false, isFailed(h));

        // 2. Concurrent sustainEnd() while newPlayer() is running cannot NPE or poison failed.
        reset();
        h = RichTapHaptics.create(ctx);
        h.tap(0.5f, 120f);  // player 1 active
        CountDownLatch inCtor = new CountDownLatch(1);
        CountDownLatch release = new CountDownLatch(1);
        HapticPlayer.inNewPlayer = inCtor;
        HapticPlayer.allowStart = release;
        HapticPlayer.hookOnConstruct = true;
        AtomicReference<Throwable> error = new AtomicReference<>();
        RichTapHaptics target = h;
        Thread tapThread = new Thread(() -> {
            try { target.tap(0.7f, 150f); } catch (Throwable t) { error.set(t); }
        });
        tapThread.start();
        if (!inCtor.await(5, TimeUnit.SECONDS)) throw new AssertionError("did not reach ctor");
        // sustainEnd() stops player 1 concurrently before tap() acquires monitor to start player 2.
        h.sustainEnd();
        release.countDown();
        tapThread.join(5000);
        if (error.get() != null) throw new AssertionError("tap threw", error.get());
        assertEq("concurrent failed flag", false, isFailed(h));
        assertEq("concurrent fallback", 0, Vibrator.vibrateCalls);
        h.sustainEnd();
        assertEq("player 1 stopped once", 1, HapticPlayer.created.get(0).stopCount);
        assertEq("player 2 stopped once", 1, HapticPlayer.created.get(1).stopCount);
        assertEq("tapPlayer cleared", null, tapPlayerOf(h));

        // 3. Failure while stopping the previous player skips starting next and falls back.
        reset();
        h = RichTapHaptics.create(ctx);
        h.tap(0.5f, 120f);
        HapticPlayer.failStop = new IllegalStateException("stop failed");
        h.tap(0.6f, 140f);
        assertEq("failed flag after stop error", true, isFailed(h));
        assertEq("player 2 not started", 0, HapticPlayer.created.get(1).startCount);
        assertEq("fallback used once", 1, Vibrator.vibrateCalls);
        assertEq("tapPlayer cleared on stop error", null, tapPlayerOf(h));

        // 4. Direct newPlayer failure marks failed, stops active player, and falls back.
        reset();
        h = RichTapHaptics.create(ctx);
        h.tap(0.5f, 120f);
        HapticPlayer.failCreate = new IllegalStateException("create failed");
        h.tap(0.6f, 140f);
        assertEq("failed flag after create error", true, isFailed(h));
        assertEq("player 1 stopped on create error", 1, HapticPlayer.created.get(0).stopCount);
        assertEq("fallback used once on create error", 1, Vibrator.vibrateCalls);
        assertEq("tapPlayer cleared on create error", null, tapPlayerOf(h));

        // 5. Subsequent tap after failure still uses fallback cleanly.
        HapticPlayer.failCreate = null;
        h.tap(0.4f, 120f);
        assertEq("fallback used twice", 2, Vibrator.vibrateCalls);

        // 6. Concurrent sustainEnd() after tapPlayer assignment while start() holds monitor.
        reset();
        h = RichTapHaptics.create(ctx);
        h.tap(0.5f, 120f);  // player 1 active
        CountDownLatch enteredStart = new CountDownLatch(1);
        CountDownLatch finishStart = new CountDownLatch(1);
        CountDownLatch stopReturned = new CountDownLatch(1);
        HapticPlayer.inStart = enteredStart;
        HapticPlayer.allowStart = finishStart;
        HapticPlayer.hookOnStart = true;
        AtomicReference<Throwable> startErr = new AtomicReference<>();
        AtomicReference<Throwable> stopErr = new AtomicReference<>();
        RichTapHaptics startTarget = h;
        Thread tTap = new Thread(() -> {
            try { startTarget.tap(0.7f, 150f); } catch (Throwable t) { startErr.set(t); }
        });
        tTap.start();
        if (!enteredStart.await(5, TimeUnit.SECONDS)) throw new AssertionError("did not reach start");
        assertEq("tapPlayer assigned before start returns", HapticPlayer.created.get(1), tapPlayerOf(h));
        Thread tStop = new Thread(() -> {
            try {
                startTarget.sustainEnd();
            } catch (Throwable t) {
                stopErr.set(t);
            } finally {
                stopReturned.countDown();
            }
        });
        tStop.start();
        if (stopReturned.await(150, TimeUnit.MILLISECONDS)) {
            throw new AssertionError("sustainEnd bypassed monitor while start() was in flight");
        }
        finishStart.countDown();
        tTap.join(5000);
        tStop.join(5000);
        if (startErr.get() != null) throw new AssertionError("tap threw", startErr.get());
        if (stopErr.get() != null) throw new AssertionError("sustainEnd threw", stopErr.get());
        assertEq("serialized events", Arrays.asList("start:1", "stop:1", "start:2", "stop:2"), HapticPlayer.events);
        assertEq("serialized failed flag", false, isFailed(h));
        assertEq("serialized fallback", 0, Vibrator.vibrateCalls);
        assertEq("serialized tapPlayer cleared", null, tapPlayerOf(h));

        // 7. Worker failure during newPlayer() still stops previous player before falling back.
        reset();
        java.util.concurrent.ExecutorService worker = java.util.concurrent.Executors.newSingleThreadExecutor();
        try {
            HapticPlayer.mExcutor = worker;
            h = RichTapHaptics.create(ctx);
            h.tap(0.5f, 120f);  // player 1 active
            Field guardField = RichTapHaptics.class.getDeclaredField("guard");
            guardField.setAccessible(true);
            RichTapWorker guard = (RichTapWorker) guardField.get(h);
            Field failedField = RichTapWorker.class.getDeclaredField("failed");
            failedField.setAccessible(true);
            CountDownLatch enteredCtor = new CountDownLatch(1);
            CountDownLatch releaseCtor = new CountDownLatch(1);
            HapticPlayer.inNewPlayer = enteredCtor;
            HapticPlayer.allowStart = releaseCtor;
            HapticPlayer.hookOnConstruct = true;
            RichTapHaptics guardTarget = h;
            AtomicReference<Throwable> guardErr = new AtomicReference<>();
            Thread tGuardTap = new Thread(() -> {
                try { guardTarget.tap(0.6f, 140f); } catch (Throwable t) { guardErr.set(t); }
            });
            tGuardTap.start();
            if (!enteredCtor.await(5, TimeUnit.SECONDS)) throw new AssertionError("did not reach ctor for guard test");
            ((java.util.concurrent.atomic.AtomicBoolean) failedField.get(guard)).set(true);
            releaseCtor.countDown();
            tGuardTap.join(5000);
            if (guardErr.get() != null) throw new AssertionError("guard tap threw", guardErr.get());
            assertEq("prev player stopped on worker fail", 1, HapticPlayer.created.get(0).stopCount);
            assertEq("next player not started on worker fail", 0, HapticPlayer.created.get(1).startCount);
            assertEq("fallback used on worker fail", 1, Vibrator.vibrateCalls);
            assertEq("tapPlayer cleared on worker fail", null, tapPlayerOf(h));
            assertEq("pending callbacks cleared on worker fail", 0, Handler.pending.size());
        } finally {
            worker.shutdownNow();
        }
        System.out.println("RichTapHapticsHostTest: ok");
    }
}
"""


def write_stub(root: Path, fqcn: str, body: str) -> None:
    parts = fqcn.split(".")
    pkg = ".".join(parts[:-1])
    cls = parts[-1]
    out = root / Path(*parts[:-1]) / f"{cls}.java"
    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_text(f"package {pkg};\npublic final class {cls} {{\n{body}\n}}\n", encoding="utf-8")


class RichTapHapticsTest(unittest.TestCase):
    def test_tap_lifecycle_and_stop_serialization(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            src = root / "src"
            out = root / "out"
            out.mkdir()
            for fqcn, body in STUBS.items():
                write_stub(src, fqcn, body)
            driver = src / "dev/idroid/panel/RichTapHapticsHostTest.java"
            driver.parent.mkdir(parents=True, exist_ok=True)
            driver.write_text(DRIVER, encoding="utf-8")
            java_files = [str(p) for p in src.rglob("*.java")]
            java_files.extend(str(PANEL / name) for name in PURE_SOURCES)
            comp = subprocess.run(
                ["javac", "--release", "8", "-encoding", "UTF-8", "-Xlint:all", "-Xlint:-options",
                 "-d", str(out), *java_files],
                capture_output=True,
                text=True,
            )
            self.assertEqual(comp.returncode, 0, comp.stdout + comp.stderr)
            run = subprocess.run(
                ["java", "-cp", str(out), "dev.idroid.panel.RichTapHapticsHostTest"],
                capture_output=True,
                text=True,
                timeout=15,
            )
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)


if __name__ == "__main__":
    unittest.main()
