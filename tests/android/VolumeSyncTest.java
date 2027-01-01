// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

/** Verifies two-way volume step quantization prevents 15-step Android vs 16-step iOS echo loops. */
public final class VolumeSyncTest {
    private static void check(boolean ok, String label) {
        if (!ok) throw new AssertionError("FAIL: " + label);
        System.out.println("ok: " + label);
    }

    public static void main(String[] args) {
        // Reproduces the 15-step Android vs 16-step iOS midpoint bug:
        // iOS sends 8/16 = 0.5f, Android rounds to step 8/15 = 0.53333336f.
        // Without recording the quantized level, |8/15f - 0.5f| = 0.03333336f > 0.5f/15f,
        // causing volumePoll to echo the volume back to iOS and repeatedly blink the HUD.
        int max15 = 15;
        float iosHalf = 8f / 16f;
        int step = VolumeSync.toStep(iosHalf, max15);
        check(step == 8, "0.5f rounds to Android step 8 of 15");
        float applied = VolumeSync.quantize(iosHalf, max15);
        float polled = step / (float) max15;
        check(!VolumeSync.hasChanged(polled, applied, max15),
                "polled Android step does not echo back after guest 0.5f");

        // Every iOS 16-step level across common Android maxVolume scales must settle without echo.
        int[] scales = {15, 25, 30, 150};
        for (int max : scales) {
            for (int iosStep = 0; iosStep <= 16; iosStep++) {
                float guest = iosStep / 16f;
                int androidStep = VolumeSync.toStep(guest, max);
                float sent = VolumeSync.quantize(guest, max);
                float readBack = androidStep / (float) max;
                if (VolumeSync.hasChanged(readBack, sent, max)) {
                    throw new AssertionError("FAIL: echo on max=" + max + " iosStep=" + iosStep);
                }
            }
        }
        System.out.println("ok: all 17 iOS steps settle across Android scales 15/25/30/150");

        // Real single-step changes on Android must still be detected and forwarded to iOS.
        for (int max : scales) {
            for (int s = 0; s < max; s++) {
                float cur = s / (float) max;
                float next = (s + 1) / (float) max;
                if (!VolumeSync.hasChanged(next, cur, max)) {
                    throw new AssertionError("FAIL: missed +1 step at max=" + max + " s=" + s);
                }
                if (!VolumeSync.hasChanged(cur, next, max)) {
                    throw new AssertionError("FAIL: missed -1 step at max=" + max + " s=" + s);
                }
            }
        }
        System.out.println("ok: all real +/-1 Android step changes are detected");

        // Initial unset sentVolume (-1) always reports changed, and out-of-range inputs clamp.
        check(VolumeSync.hasChanged(0f, -1f, max15), "unset sentVolume triggers initial sync");
        check(VolumeSync.toStep(-0.5f, max15) == 0, "negative volume clamps to 0");
        check(VolumeSync.toStep(1.5f, max15) == max15, "volume > 1 clamps to maxVolume");
        System.out.println("VolumeSyncTest passed");
    }
}
