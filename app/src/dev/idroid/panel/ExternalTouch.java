// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

/**
 * Finger table for touches that come from a touchscreen on a presentation display.
 *
 * <p>While macOS renders elsewhere the phone's own screen stays a relative trackpad. A monitor
 * touchscreen is a separate physical device and must report direct contacts: it gets its own
 * finger slots so that using both at once does not mix their gestures. Coordinates are the
 * panel's normalized coordinates, already mapped by the caller.
 */
final class ExternalTouch {
    static final int MAX_FINGERS = 5;
    static final int DOWN = 0, MOVE = 1, UP = 2, CANCEL = 3;

    /** Where the contacts go. The caller supplies the panel link and its native-touch mode. */
    interface Sink {
        void touch(long timeNs, int finger, int phase, float x, float y);
    }

    private final int[] pointerOfFinger = new int[MAX_FINGERS];
    private final float[] fingerX = new float[MAX_FINGERS];
    private final float[] fingerY = new float[MAX_FINGERS];

    ExternalTouch() {
        for (int f = 0; f < MAX_FINGERS; ++f) pointerOfFinger[f] = -1;
    }

    /**
     * A new Android touch gesture starts. Android promises no earlier pointer remains down, but
     * a touchscreen that lost its endpoint can send a new DOWN without an UP; cancel those
     * contacts first so the guest does not see a chord of stale and new fingers.
     */
    void primaryDown(long timeNs, int pointerId, float x, float y, Sink sink) {
        cancelAll(timeNs, sink);
        down(timeNs, pointerId, x, y, sink);
    }

    void down(long timeNs, int pointerId, float x, float y, Sink sink) {
        if (!Float.isFinite(x) || !Float.isFinite(y)) return;
        if (pointerOfFingerFor(pointerId) >= 0) return;
        int f = freeFinger();
        if (f < 0) return;
        pointerOfFinger[f] = pointerId;
        fingerX[f] = clamp01(x);
        fingerY[f] = clamp01(y);
        sink.touch(timeNs, f, DOWN, fingerX[f], fingerY[f]);
    }

    void move(long timeNs, int pointerId, float x, float y, Sink sink) {
        int f = pointerOfFingerFor(pointerId);
        if (f < 0) return;
        if (!Float.isFinite(x) || !Float.isFinite(y)) return;
        fingerX[f] = clamp01(x);
        fingerY[f] = clamp01(y);
        sink.touch(timeNs, f, MOVE, fingerX[f], fingerY[f]);
    }

    void up(long timeNs, int pointerId, float x, float y, boolean canceled, Sink sink) {
        int f = pointerOfFingerFor(pointerId);
        if (f < 0) return;
        if (Float.isFinite(x) && Float.isFinite(y)) {
            fingerX[f] = clamp01(x);
            fingerY[f] = clamp01(y);
        }
        sink.touch(timeNs, f, canceled ? CANCEL : UP, fingerX[f], fingerY[f]);
        pointerOfFinger[f] = -1;
    }

    /** Ends every active contact, for example when the window loses input focus. */
    void cancelAll(long timeNs, Sink sink) {
        for (int f = 0; f < MAX_FINGERS; ++f) {
            if (pointerOfFinger[f] < 0) continue;
            sink.touch(timeNs, f, CANCEL, fingerX[f], fingerY[f]);
            pointerOfFinger[f] = -1;
        }
    }

    /** Forgets contacts without sending anything: their panel link is gone. */
    void reset() {
        for (int f = 0; f < MAX_FINGERS; ++f) pointerOfFinger[f] = -1;
    }

    boolean isEmpty() {
        for (int p : pointerOfFinger) {
            if (p >= 0) return false;
        }
        return true;
    }

    boolean active(int pointerId) {
        return pointerOfFingerFor(pointerId) >= 0;
    }

    int fingerOf(int pointerId) {
        return pointerOfFingerFor(pointerId);
    }

    private int pointerOfFingerFor(int pointerId) {
        for (int f = 0; f < MAX_FINGERS; ++f) {
            if (pointerOfFinger[f] == pointerId) return f;
        }
        return -1;
    }

    private int freeFinger() {
        for (int f = 0; f < MAX_FINGERS; ++f) {
            if (pointerOfFinger[f] < 0) return f;
        }
        return -1;
    }

    private static float clamp01(float value) {
        return value < 0f ? 0f : value > 1f ? 1f : value;
    }
}
