// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

/** Quantization helpers for two-way volume sync between iOS and Android's integer media steps. */
final class VolumeSync {
    private VolumeSync() { }

    /** Nearest Android stream step for a normalized 0..1 volume level. */
    static int toStep(float volume, int maxVolume) {
        if (maxVolume <= 0) return 0;
        int step = Math.round(volume * maxVolume);
        if (step < 0) return 0;
        if (step > maxVolume) return maxVolume;
        return step;
    }

    /** Normalized 0..1 level actually applied to Android after integer step quantization. */
    static float quantize(float volume, int maxVolume) {
        if (maxVolume <= 0) return volume;
        return toStep(volume, maxVolume) / (float) maxVolume;
    }

    /** Whether Android's current normalized level differs from the last sent level by a real step. */
    static boolean hasChanged(float current, float sent, int maxVolume) {
        if (sent < 0) return true;
        if (maxVolume <= 0) return current != sent;
        return Math.abs(current - sent) > 0.55f / maxVolume;
    }
}
