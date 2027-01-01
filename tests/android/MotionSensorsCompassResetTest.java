// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;

import android.hardware.SensorManager;

import java.lang.reflect.Field;
import java.lang.reflect.Method;
import java.lang.reflect.Modifier;

/**
 * Verifies MotionSensors rejects unset compass timestamps and clears stale gyro, accel,
 * mag timestamps, buffers, and log state when resetCompassState() runs.
 */
public final class MotionSensorsCompassResetTest {
    private static void check(boolean ok, String label) {
        if (!ok) throw new AssertionError("FAIL: " + label);
        System.out.println("ok: " + label);
    }

    public static void main(String[] args) throws Exception {
        // Freshness helper rejects sentinel (-1) and expired samples, accepts in-window samples.
        check(!MotionSensors.isFreshCompassSample(50_000_000L, -1L, 100_000_000L),
                "unset -1 timestamp is never fresh near boot");
        check(MotionSensors.isFreshCompassSample(50_000_000L, 0L, 100_000_000L),
                "explicit zero timestamp is fresh within window");
        check(MotionSensors.isFreshCompassSample(10_000_000_000L, 9_950_000_000L, 100_000_000L),
                "sample 50 ms before rotation is fresh");
        check(!MotionSensors.isFreshCompassSample(10_000_000_000L, 9_899_000_000L, 100_000_000L),
                "sample 101 ms before rotation is stale");
        check(MotionSensors.isFreshCompassSample(10_000_000_000L, 9_600_000_000L, 500_000_000L),
                "mag sample 400 ms before rotation is fresh");
        check(!MotionSensors.isFreshCompassSample(10_000_000_000L, 9_499_000_000L, 500_000_000L),
                "mag sample 501 ms before rotation is stale");

        // Allocate MotionSensors without invoking SensorManager constructor so this runs
        // deterministically under host/ART without systemMain().
        Class<?> unsafeClass = Class.forName("sun.misc.Unsafe");
        Field theUnsafe = unsafeClass.getDeclaredField("theUnsafe");
        theUnsafe.setAccessible(true);
        Object unsafe = theUnsafe.get(null);
        Method alloc = unsafeClass.getMethod("allocateInstance", Class.class);
        MotionSensors ms = (MotionSensors) alloc.invoke(unsafe, MotionSensors.class);

        String[] arrays = {"compassRate", "compassAccel", "compassMagRaw", "compassMagBias"};
        for (String name : arrays) {
            Field f = MotionSensors.class.getDeclaredField(name);
            f.setAccessible(true);
            f.set(ms, new float[]{1.5f, -2.5f, 3.5f});
        }
        Field rateTime = MotionSensors.class.getDeclaredField("compassRateTime");
        Field accelTime = MotionSensors.class.getDeclaredField("compassAccelTime");
        Field magTime = MotionSensors.class.getDeclaredField("compassMagTime");
        Field logged = MotionSensors.class.getDeclaredField("loggedFirstCompass");
        Field hasMag = MotionSensors.class.getDeclaredField("hasCompassMag");
        Field hasCalMag = MotionSensors.class.getDeclaredField("hasCompassCalMag");
        Field calReg = MotionSensors.class.getDeclaredField("compassCalMagRegistered");
        Field calAcc = MotionSensors.class.getDeclaredField("compassCalMagAccuracy");
        Field rotAcc = MotionSensors.class.getDeclaredField("compassRotationAccuracy");
        for (Field f : new Field[]{rateTime, accelTime, magTime, logged, hasMag, hasCalMag, calReg, calAcc, rotAcc}) {
            f.setAccessible(true);
        }
        rateTime.setLong(ms, 10_000_000_000L);
        accelTime.setLong(ms, 10_000_000_000L);
        magTime.setLong(ms, 10_000_000_000L);
        logged.setBoolean(ms, true);
        hasMag.setBoolean(ms, true);
        hasCalMag.setBoolean(ms, true);
        calReg.setBoolean(ms, true);
        calAcc.setInt(ms, SensorManager.SENSOR_STATUS_ACCURACY_HIGH);
        rotAcc.setInt(ms, SensorManager.SENSOR_STATUS_ACCURACY_HIGH);

        ms.resetCompassState();

        // A rotation arriving 20 ms after reset must not treat previous session's gyro/accel as fresh.
        long reopenNs = 10_020_000_000L;
        check(!MotionSensors.isFreshCompassSample(reopenNs, rateTime.getLong(ms), 100_000_000L),
                "stale compassRateTime cleared across reset");
        check(!MotionSensors.isFreshCompassSample(reopenNs, accelTime.getLong(ms), 100_000_000L),
                "stale compassAccelTime cleared across reset");
        check(!MotionSensors.isFreshCompassSample(reopenNs, magTime.getLong(ms), 500_000_000L),
                "stale compassMagTime cleared across reset");
        check(rateTime.getLong(ms) == -1L && accelTime.getLong(ms) == -1L && magTime.getLong(ms) == -1L,
                "compass timestamps reset to -1");
        check(!logged.getBoolean(ms) && !hasMag.getBoolean(ms) && !hasCalMag.getBoolean(ms)
                && !calReg.getBoolean(ms), "compass flags cleared");
        check(calAcc.getInt(ms) == SensorManager.SENSOR_STATUS_NO_CONTACT
                && rotAcc.getInt(ms) == SensorManager.SENSOR_STATUS_NO_CONTACT,
                "compass accuracies reset to NO_CONTACT");
        for (String name : arrays) {
            Field f = MotionSensors.class.getDeclaredField(name);
            f.setAccessible(true);
            float[] arr = (float[]) f.get(ms);
            check(arr[0] == 0f && arr[1] == 0f && arr[2] == 0f, name + " zeroed");
        }
        check(Modifier.isStatic(MotionSensors.class.getDeclaredMethod(
                "isFreshCompassSample", long.class, long.class, long.class).getModifiers()),
                "isFreshCompassSample is static");
        System.out.println("MotionSensorsCompassResetTest passed");
    }
}
