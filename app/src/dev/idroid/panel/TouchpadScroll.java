// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

/**
 * A touchpad's two-finger scroll as the Mac's wheel. From Android 14, a two-finger swipe on a
 * touchpad reaches the app as one fake finger whose events are classified
 * {@code MotionEvent.CLASSIFICATION_TWO_FINGER_SWIPE}; each move carries the distance to scroll
 * in display pixels ({@code AXIS_GESTURE_SCROLL_X_DISTANCE} and {@code _Y_DISTANCE}), positive
 * moving the document right and down as {@code View.scrollBy} does, with the touchpad's
 * scrolling direction setting already applied (inputflinger's GestureConverter::handleScroll).
 * The fake finger is no pointer: it starts where the cursor is and moves with the fingers.
 *
 * <p>The Mac's wheel packet ({@link PanelLink#wheel(float, float)}) is in wheel units, positive
 * advancing the document down and right. kernel/iokit.cpp scrolls 40 pixels a unit for the
 * screen used as a trackpad, and this uses the same scale.
 */
final class TouchpadScroll {
    /** Display pixels of scroll distance in one Mac wheel unit (kernel/iokit.cpp kWheelPerPixel). */
    static final float PIXELS_PER_WHEEL = 40f;

    private TouchpadScroll() {}

    /** Wheel units for a scroll distance in display pixels; 0 for a value that is no number. */
    static float wheel(float pixels) {
        return finite(pixels) / PIXELS_PER_WHEEL;
    }

    /**
     * {@code sum} with one more sample of a batched move, each a relative distance of its own
     * (the historical samples and the current one); a sample that is no number adds nothing.
     */
    static float add(float sum, float sample) {
        return sum + finite(sample);
    }

    private static float finite(float v) {
        return Float.isNaN(v) || Float.isInfinite(v) ? 0f : v;
    }
}
