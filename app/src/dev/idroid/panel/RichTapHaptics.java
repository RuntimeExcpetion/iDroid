// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.content.Context;
import android.os.Build;
import android.os.Handler;
import android.os.Looper;
import android.os.VibrationAttributes;
import android.util.Log;

import org.lsposed.hiddenapibypass.HiddenApiBypass;

import java.lang.reflect.Constructor;
import java.lang.reflect.Field;
import java.lang.reflect.Method;
import java.util.Locale;
import java.util.concurrent.ExecutionException;
import java.util.concurrent.ExecutorService;

/**
 * RichTap transient effects, with intensity and frequency, via the vendor's HapticPlayer.
 * Sustained vibration uses Android's public API so it can be cancelled as soon as iOS stops it.
 */
final class RichTapHaptics extends Haptics {
    private static final int HE_1_MIN_MAJOR = 0x16;
    /** From a tap's start to its stop: long after the motor is done, which takes 20 ms at most. */
    private static final int TAP_MS = 200;

    private final Method create, start, stop;
    private final Constructor<?> player;
    private final RichTapWorker guard; // of where MiHaptic's start() and stop() queue their calls, if found
    private final Field attributes; // of MiHaptic's player, if found
    private final Handler handler = new Handler(Looper.myLooper());  // the thread that plays
    private final Runnable tapEnd = this::endTap;
    private Object tapPlayer;
    private boolean failed;

    /** Null unless the device has a player that supports HE 1. */
    static RichTapHaptics create(Context c) {
        // On duchamp with Android 17 (#2181), HapticPlayer posts to its own worker,
        // where VibratorManagerService throws in HalVibration.canPipelineWith.
        // The exception escapes tap()'s catch, and RichTapWorker takes it only once a tap
        // is lost. Use Android's public effects there.
        if (Build.VERSION.SDK_INT == 37 && "duchamp".equals(Build.DEVICE)
                && "Xiaomi".equalsIgnoreCase(Build.MANUFACTURER)) return null;
        try {
            return new RichTapHaptics(c);
        } catch (ReflectiveOperationException | RuntimeException | LinkageError e) {
            return null;
        }
    }

    private RichTapHaptics(Context c) throws ReflectiveOperationException {
        super(c);
        Class<?> effect = Class.forName("android.os.DynamicEffect");
        Class<?> p = Class.forName("android.os.HapticPlayer");
        if (!Boolean.TRUE.equals(p.getMethod("isAvailable").invoke(null)) || !supportsHe1(p))
            throw new ReflectiveOperationException("HE 1 not available");
        create = effect.getMethod("create", String.class);
        player = p.getConstructor(effect);
        start = p.getMethod("start", int.class, int.class, int.class);
        stop = p.getMethod("stop");
        attributes = attributesOf(p);
        guard = new RichTapWorker(workerOf(p), e -> Log.w(TAG, "RichTap worker call", e));
    }

    /** MiHaptic's HapticPlayer sends start and stop from one static executor of its own. */
    private static ExecutorService workerOf(Class<?> player) {
        if (Build.VERSION.SDK_INT < 28) return null;
        try {
            // A blocked field to getDeclaredField.
            for (Field f : HiddenApiBypass.getStaticFields(player)) {
                if (!f.getName().equals("mExcutor")) continue;
                f.setAccessible(true);
                return (ExecutorService) f.get(null);
            }
        } catch (ReflectiveOperationException | RuntimeException e) {
            Log.w(TAG, "RichTap worker", e);
        }
        return null;
    }

    /** MiHaptic's HapticPlayer has no setter for what its effects are played as: media. */
    private static Field attributesOf(Class<?> player) {
        if (Build.VERSION.SDK_INT < 30) return null;
        try {
            for (Field f : HiddenApiBypass.getInstanceFields(player)) {
                if (f.getType() != VibrationAttributes.class) continue;
                f.setAccessible(true);
                return f;
            }
        } catch (RuntimeException e) {
            Log.w(TAG, "RichTap attributes", e);
        }
        return null;
    }

    private static boolean supportsHe1(Class<?> player) throws ReflectiveOperationException {
        try {
            // The RichTap reference player rejects HE 1 below engine version 1.6.
            int major = (int) player.getMethod("getMajorVersion").invoke(null);
            return major >= HE_1_MIN_MAJOR && major <= 0xff;
        } catch (NoSuchMethodException e) {
            // MiHaptic 1.0 (myron) and 2.0 both accept HE 1 transients.
            if (!"Xiaomi".equalsIgnoreCase(Build.MANUFACTURER)) return false;
            Object version = player.getMethod("getVersion").invoke(null);
            return "1.0".equals(version) || "2.0".equals(version);
        }
    }

    /**
     * iOS's 80 to 200 Hz and up, as 40 to 53 of RichTap's 0 to 100: there a transient is both
     * strong and short on the two phones measured. From 60 on a PKT110 has a third of its force,
     * from 80 on a Xiaomi 14 Pro half, and at 20 the latter swings for 19 ms, not 5 to 12.
     */
    private static int frequency(float hz) {
        return Math.round(Math.max(40, Math.min(53, 40 + (hz - 80) * 13 / 120)));
    }

    @Override
    public boolean separateAttacks() { return true; }

    private Object newPlayer(String event) throws ReflectiveOperationException {
        Object p = player.newInstance(create.invoke(null,
                "{\"Metadata\":{\"Version\":1},\"Pattern\":[{\"Event\":" + event + "}]}"));
        // For a media effect HyperOS starts the camera's stabilizer, which is heard, but not
        // for hardware feedback. That one also plays with Android's touch feedback off.
        if (attributes != null) attributes.set(p, new VibrationAttributes.Builder()
                .setUsage(VibrationAttributes.USAGE_HARDWARE_FEEDBACK).build());
        return p;
    }

    @Override
    public void tap(float strength, float hz) {
        if (isUnavailable()) {
            stopTap();
            super.tap(strength, hz);
            return;
        }
        String event = String.format(Locale.ROOT, "{\"Type\":\"transient\",\"RelativeTime\":0,"
                + "\"Parameters\":{\"Intensity\":%d,\"Frequency\":%d}}",
                Math.max(1, Math.round(100 * (float) Math.sqrt(strength))), frequency(hz));
        Object next;
        try {
            next = newPlayer(event);
        } catch (ReflectiveOperationException | RuntimeException | LinkageError e) {
            Log.w(TAG, "RichTap tap", e);
            synchronized (this) {
                failed = true;
                stopTap();
            }
            super.tap(strength, hz);
            return;
        }
        boolean started = false;
        synchronized (this) {
            // Stop any earlier tap even if the worker failed during construction so it
            // never leaks unstopped, and keep stopTap() from clearing tapPlayer between
            // assignment and start().
            stopTap();
            if (!failed && !guard.failed()) {
                try {
                    tapPlayer = next;
                    guard.arm();
                    start.invoke(next, 1, 0, 255);
                    // Where HyperOS did start the stabilizer (see newPlayer), it is not told when an
                    // effect of this player ends. Without a stop it stays on, and buzzes, until the
                    // next vibration (measured on a Xiaomi 17 Ultra: up to 101 s).
                    handler.postDelayed(tapEnd, TAP_MS);
                    started = true;
                } catch (ReflectiveOperationException | RuntimeException | LinkageError e) {
                    Log.w(TAG, "RichTap tap", e);
                    failed = true;
                    stopTap();
                }
            }
        }
        if (!started) super.tap(strength, hz);
    }

    private synchronized boolean isUnavailable() {
        return failed || guard.failed();
    }

    @Override
    public void sustain(float strength, float hz) {
        // The detector can emit a tap at the onset of a sustained waveform.
        endTap();
        super.sustain(strength, hz);
    }

    /**
     * Stops a tap's player, if there is one, and waits until the service knows. stop() only
     * queues the tap's cancel. HyperOS drops a vibration that reaches the service before it,
     * in favour of the tap's effect (logcat: "Ignoring incoming vibration in favor of current
     * Dynamic Effect"). A delayed stop waits too: the next vibration finds no player to stop.
     */
    private void endTap() {
        if (!stopTap()) return;
        try {
            guard.drain();
        } catch (InterruptedException | ExecutionException e) {
            Log.w(TAG, "RichTap stop wait", e);
        }
    }

    /** Also as the link closes, on another thread, when no delayed stop runs any more. */
    @Override
    public void sustainEnd() {
        stopTap();
        super.sustainEnd();
    }

    /** Whether a tap's player was there to stop. */
    private synchronized boolean stopTap() {
        handler.removeCallbacks(tapEnd);
        if (tapPlayer == null) return false;
        try {
            guard.arm();
            stop.invoke(tapPlayer);
        } catch (ReflectiveOperationException | RuntimeException | LinkageError e) {
            Log.w(TAG, "RichTap stop tap", e);
            failed = true;
        } finally {
            tapPlayer = null;
        }
        return true;
    }
}
