# SPDX-License-Identifier: GPL-3.0-or-later

from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
MOTION_LINK = ROOT / "app/src/dev/idroid/panel/MotionLink.java"
MOTION_AXES = ROOT / "app/src/dev/idroid/panel/MotionAxes.java"

STUBS = {
    "android/content/Context.java": """
package android.content;
public class Context {
    public Context getApplicationContext() { return this; }
    public <T> T getSystemService(Class<T> cls) { return null; }
}
""",
    "android/hardware/Sensor.java": """
package android.hardware;
public class Sensor {
    public static final int TYPE_ACCELEROMETER = 1;
    public static final int TYPE_MAGNETIC_FIELD = 2;
    public static final int TYPE_GYROSCOPE = 4;
    public static final int TYPE_GRAVITY = 9;
    public static final int TYPE_LINEAR_ACCELERATION = 10;
    public static final int TYPE_ROTATION_VECTOR = 11;
    public static final int TYPE_GAME_ROTATION_VECTOR = 15;
    private final int type;
    public Sensor(int type) { this.type = type; }
    public int getType() { return type; }
}
""",
    "android/hardware/SensorEvent.java": """
package android.hardware;
public class SensorEvent {
    public Sensor sensor;
    public int accuracy;
    public long timestamp;
    public final float[] values;
    public SensorEvent(Sensor sensor, long timestamp, int accuracy, float... values) {
        this.sensor = sensor;
        this.timestamp = timestamp;
        this.accuracy = accuracy;
        this.values = values;
    }
}
""",
    "android/hardware/SensorEventListener.java": """
package android.hardware;
public interface SensorEventListener {
    void onSensorChanged(SensorEvent event);
    void onAccuracyChanged(Sensor sensor, int accuracy);
}
""",
    "android/hardware/SensorManager.java": """
package android.hardware;
import android.os.Handler;
public class SensorManager {
    public boolean allowRegistration = true;
    public boolean allowRotationVector = true;
    public int registerCalls;
    public int unregisterCalls;

    public Sensor getDefaultSensor(int type) { return new Sensor(type); }
    public boolean registerListener(SensorEventListener l, Sensor s, int periodUs, Handler h) {
        registerCalls++;
        if (!allowRegistration) return false;
        if (s.getType() == Sensor.TYPE_ROTATION_VECTOR && !allowRotationVector) return false;
        return true;
    }
    public void unregisterListener(SensorEventListener l) { unregisterCalls++; }
    public static void getQuaternionFromVector(float[] Q, float[] rv) {
        Q[0] = 1f; Q[1] = 0f; Q[2] = 0f; Q[3] = 0f;
    }
    public static void getRotationMatrixFromVector(float[] R, float[] rotationVector) {
        R[0] = 1f; R[4] = 1f; R[8] = 1f;
    }
    public static float[] getOrientation(float[] R, float[] values) {
        values[0] = 0f; values[1] = 0f; values[2] = 0f;
        return values;
    }
}
""",
    "android/net/Credentials.java": """
package android.net;
public class Credentials {
    public int getUid() { return 0; }
}
""",
    "android/net/LocalServerSocket.java": """
package android.net;
import java.io.IOException;
public class LocalServerSocket {
    public LocalServerSocket(String name) throws IOException {}
    public LocalSocket accept() throws IOException {
        try { Thread.sleep(60000); } catch (InterruptedException ignored) {}
        throw new IOException("closed");
    }
}
""",
    "android/net/LocalSocket.java": """
package android.net;
import java.io.ByteArrayOutputStream;
import java.io.Closeable;
import java.io.IOException;
import java.io.OutputStream;
public class LocalSocket implements Closeable {
    public Credentials getPeerCredentials() throws IOException { return new Credentials(); }
    public OutputStream getOutputStream() throws IOException { return new ByteArrayOutputStream(); }
    @Override public void close() throws IOException {}
}
""",
    "android/os/Handler.java": """
package android.os;
public class Handler {
    private final Looper looper;
    public Handler(Looper looper) { this.looper = looper; }
    public Looper getLooper() { return looper; }
    public boolean postDelayed(Runnable r, long delayMs) { return true; }
    public void removeCallbacks(Runnable r) {}
}
""",
    "android/os/HandlerThread.java": """
package android.os;
public class HandlerThread {
    public static int created;
    public static int quitCalls;
    private final Looper looper = new Looper();
    public HandlerThread(String name) { created++; }
    public void start() {}
    public Looper getLooper() { return looper; }
}
""",
    "android/os/Looper.java": """
package android.os;
public class Looper {
    public static Looper current;
    public boolean quit;
    public static Looper myLooper() { return current; }
    public void quitSafely() { quit = true; HandlerThread.quitCalls++; }
}
""",
    "android/os/Process.java": """
package android.os;
public class Process {
    public static int myUid() { return 0; }
}
""",
    "android/os/SystemClock.java": """
package android.os;
public class SystemClock {
    public static long uptime = 1000L;
    public static long elapsedNanos = 1_000_000_000L;
    public static long uptimeMillis() { return uptime; }
    public static long elapsedRealtimeNanos() { return elapsedNanos; }
}
""",
    "android/util/Log.java": """
package android.util;
public class Log {
    public static int w(String tag, String msg, Throwable t) { return 0; }
}
""",
    "android/view/Display.java": """
package android.view;
public class Display {
    public int getRotation() { return 0; }
}
""",
    "dev/idroid/panel/MotionSensors.java": """
package dev.idroid.panel;
import android.content.Context;
import android.view.Display;
final class MotionSensors {
    static Display currentDisplay(Context c) { return null; }
    static int portraitSensorRotation(Display d) { return 0; }
}
""",
}

HARNESS = """
package dev.idroid.panel;

import android.hardware.Sensor;
import android.hardware.SensorEvent;
import android.hardware.SensorManager;
import android.net.LocalServerSocket;
import android.os.Handler;
import android.os.HandlerThread;
import android.os.Looper;
import java.lang.reflect.Constructor;
import java.lang.reflect.Field;
import java.lang.reflect.Method;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;

public class MotionLinkResetHarness {
    private static float readHeadingError(byte[] data) {
        return ByteBuffer.wrap(data).order(ByteOrder.LITTLE_ENDIAN).getFloat(144);
    }

    private static int readMask(byte[] data) {
        return ByteBuffer.wrap(data).order(ByteOrder.LITTLE_ENDIAN).getInt(0);
    }

    public static void main(String[] args) {
        try {
            run();
            System.exit(0);
        } catch (Throwable t) {
            t.printStackTrace();
            System.exit(1);
        }
    }

    private static void run() throws Exception {
        SensorManager sm = new SensorManager();
        Constructor<MotionLink> ctor = MotionLink.class.getDeclaredConstructor(
                SensorManager.class, LocalServerSocket.class);
        ctor.setAccessible(true);
        MotionLink link = ctor.newInstance(sm, new LocalServerSocket("test"));
        Method sample = MotionLink.class.getDeclaredMethod("sample");
        sample.setAccessible(true);
        Method stop = MotionLink.class.getDeclaredMethod("stop");
        stop.setAccessible(true);
        Field workerField = MotionLink.class.getDeclaredField("worker");
        workerField.setAccessible(true);

        // 1. Initial sample before any rotation-vector event must report headingError == -1.
        byte[] first = (byte[]) sample.invoke(link);
        if (first == null) throw new AssertionError("expected initial sample");
        float initialErr = readHeadingError(first);
        if (initialErr != -1f) {
            throw new AssertionError("expected initial headingError -1, got " + initialErr);
        }

        // 2. Deliver a rotation-vector event with heading accuracy (radians -> degrees).
        Handler w = (Handler) workerField.get(link);
        Looper.current = w.getLooper();
        link.onSensorChanged(new SensorEvent(
                new Sensor(Sensor.TYPE_ROTATION_VECTOR), 1_000_000_001L, 3,
                0f, 0f, 0f, 1f, (float) Math.toRadians(15.0)));
        byte[] afterEvent = (byte[]) sample.invoke(link);
        float liveErr = readHeadingError(afterEvent);
        if (Math.abs(liveErr - 15f) > 0.01f) {
            throw new AssertionError("expected headingError ~15, got " + liveErr);
        }

        // 3. stop() must clear headingError back to -1 and magnetic back to false.
        stop.invoke(link);
        byte[] afterRestart = (byte[]) sample.invoke(link);
        float restartedErr = readHeadingError(afterRestart);
        if (restartedErr != -1f) {
            throw new AssertionError("expected headingError -1 after stop/restart, got " + restartedErr);
        }

        // 4. If rotation vector fails after stop(), north-reference bit (bit 6) must not linger.
        stop.invoke(link);
        sm.allowRotationVector = false;
        byte[] gameOnly = (byte[]) sample.invoke(link);
        if ((readMask(gameOnly) & (1 << 6)) != 0) {
            throw new AssertionError("expected north-reference bit cleared when rotation vector unavailable");
        }

        // 5. If all registrations fail in sample(), worker HandlerThread must be quit and cleared.
        stop.invoke(link);
        link.release();
        // Reset users back to 0->1 cleanly via release/start not needed; call sample directly with worker == null.
        workerField.set(link, null);
        int quitsBefore = HandlerThread.quitCalls;
        sm.allowRegistration = false;
        byte[] failed = (byte[]) sample.invoke(link);
        if (failed != null) throw new AssertionError("expected null when all sensor registrations fail");
        if (workerField.get(link) != null) {
            throw new AssertionError("expected worker cleared when all sensor registrations fail");
        }
        if (HandlerThread.quitCalls != quitsBefore + 1) {
            throw new AssertionError("expected worker looper quit when registration fails");
        }
        System.exit(0);
    }
}
"""


class MotionLinkResetTest(unittest.TestCase):
    def test_motion_link_resets_heading_error_and_worker(self):
        javac = shutil.which("javac")
        java = shutil.which("java")
        self.assertIsNotNone(javac, "javac not found")
        self.assertIsNotNone(java, "java not found")
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp) / "src"
            classes = Path(tmp) / "classes"
            classes.mkdir()
            for rel, content in STUBS.items():
                path = src / rel
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_text(content, encoding="utf-8")
            harness = src / "dev/idroid/panel/MotionLinkResetHarness.java"
            harness.parent.mkdir(parents=True, exist_ok=True)
            harness.write_text(HARNESS, encoding="utf-8")
            sources = [str(p) for p in src.rglob("*.java")] + [str(MOTION_AXES), str(MOTION_LINK)]
            compile_res = subprocess.run(
                [javac, "--release", "8", "-encoding", "UTF-8", "-Xlint:-options", "-nowarn",
                 "-d", str(classes), *sources],
                capture_output=True, text=True,
            )
            self.assertEqual(compile_res.returncode, 0, compile_res.stderr)
            run_res = subprocess.run(
                [java, "-cp", str(classes), "dev.idroid.panel.MotionLinkResetHarness"],
                capture_output=True, text=True,
            )
            self.assertEqual(run_res.returncode, 0, run_res.stderr + run_res.stdout)


if __name__ == "__main__":
    unittest.main()
