// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.hardware.Sensor;
import android.hardware.SensorEventListener;
import android.os.Handler;
import java.lang.reflect.Field;
import java.lang.reflect.Method;

/**
 * Regression test for {@link GamepadExtras#listen()}:
 * - keeps listening false when every register call declines or throws so later
 *   start()/motionEnabled(true) calls retry registration
 * - keeps listening true on partial registration so stop() still unregisters the active sensor
 * - clears listening even if unregister throws
 */
public final class GamepadExtrasTest {
    private static int checks;
    private static int failures;

    private static void check(boolean ok, String what) {
        checks++;
        if (!ok) {
            System.err.println("FAIL " + what);
            failures++;
        } else {
            System.out.println("ok " + what);
        }
    }

    private static Object allocate(Class<?> cls) throws Exception {
        Class<?> unsafeClass = Class.forName("sun.misc.Unsafe");
        Field theUnsafe = unsafeClass.getDeclaredField("theUnsafe");
        theUnsafe.setAccessible(true);
        Object unsafe = theUnsafe.get(null);
        Method alloc = unsafeClass.getMethod("allocateInstance", Class.class);
        return alloc.invoke(unsafe, cls);
    }

    private static Sensor fakeSensor(int type) throws Exception {
        Sensor s = (Sensor) allocate(Sensor.class);
        Field f = Sensor.class.getDeclaredField("mType");
        f.setAccessible(true);
        f.setInt(s, type);
        return s;
    }

    private static boolean isListening(GamepadExtras ex) throws Exception {
        Field f = GamepadExtras.class.getDeclaredField("listening");
        f.setAccessible(true);
        return f.getBoolean(ex);
    }

    private static final class FakePort implements GamepadExtras.SensorPort {
        int registerCalls;
        int unregisterCalls;
        boolean accelOk = true;
        boolean gyroOk = true;
        RuntimeException accelThrow;
        RuntimeException gyroThrow;
        RuntimeException unregisterThrow;

        @Override public boolean register(SensorEventListener listener, Sensor sensor,
                                          int periodUs, Handler handler) {
            registerCalls++;
            if (sensor.getType() == Sensor.TYPE_ACCELEROMETER) {
                if (accelThrow != null) throw accelThrow;
                return accelOk;
            }
            if (gyroThrow != null) throw gyroThrow;
            return gyroOk;
        }

        @Override public void unregister(SensorEventListener listener) {
            unregisterCalls++;
            if (unregisterThrow != null) throw unregisterThrow;
        }
    }

    public static void main(String[] args) throws Exception {
        Sensor accel = fakeSensor(Sensor.TYPE_ACCELEROMETER);
        Sensor gyro = fakeSensor(Sensor.TYPE_GYROSCOPE);
        PanelLink dummyLink = (PanelLink) allocate(PanelLink.class);

        // 1. Both sensors declined: listening stays false and retries on next start().
        FakePort p1 = new FakePort();
        p1.accelOk = false;
        p1.gyroOk = false;
        GamepadExtras e1 = new GamepadExtras(p1, accel, gyro, 0, null);
        e1.start(dummyLink);
        check(!isListening(e1) && p1.registerCalls == 2,
                "all-declined registration leaves listening false");
        p1.accelOk = true;
        p1.gyroOk = true;
        e1.start(dummyLink);
        check(isListening(e1) && p1.registerCalls == 4,
                "subsequent start retries and succeeds after decline");

        // 2. Exception on register: listening stays false and retries cleanly.
        FakePort p2 = new FakePort();
        p2.accelThrow = new IllegalStateException("sensor service busy");
        GamepadExtras e2 = new GamepadExtras(p2, accel, gyro, 0, null);
        e2.start(dummyLink);
        check(!isListening(e2) && p2.registerCalls == 1,
                "throwing registration leaves listening false");
        p2.accelThrow = null;
        e2.motionEnabled(true);
        check(isListening(e2) && p2.registerCalls == 3,
                "motionEnabled(true) retries after exception");

        // 3. Partial success (accel ok, gyro throws): listening stays true so stop() unregisters.
        FakePort p3 = new FakePort();
        p3.accelOk = true;
        p3.gyroThrow = new SecurityException("gyro denied");
        GamepadExtras e3 = new GamepadExtras(p3, accel, gyro, 0, null);
        e3.start(dummyLink);
        check(isListening(e3),
                "partial registration keeps listening true");
        e3.stop(dummyLink);
        check(!isListening(e3) && p3.unregisterCalls == 1,
                "stop unregisters partially registered listener");

        // 4. unregister throws: listening is still cleared so later start() re-registers.
        FakePort p4 = new FakePort();
        p4.unregisterThrow = new IllegalStateException("binder dead");
        GamepadExtras e4 = new GamepadExtras(p4, accel, gyro, 0, null);
        e4.start(dummyLink);
        e4.stop(dummyLink);
        check(!isListening(e4) && p4.unregisterCalls == 1,
                "throwing unregister still clears listening");
        p4.unregisterThrow = null;
        e4.start(dummyLink);
        check(isListening(e4) && p4.registerCalls == 4,
                "start re-registers after throwing unregister");

        if (failures != 0) {
            System.err.println(failures + " failure(s) out of " + checks + " checks");
            System.exit(1);
        }
        System.out.println("GamepadExtrasTest: " + checks + "/" + checks + " checks passed");
    }
}
