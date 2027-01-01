// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;

/** The bounds a desktop window is opened again at (DesktopWindow), in plain Java for the host's tests. */
final class DesktopShape {
    /** A window within this ratio of the device's shape is near enough. */
    private static final float NEAR = 1.25f;
    /** How much of the monitor's height (or width) a shaped window may take. */
    private static final float MAX_HEIGHT = 0.85f;

    private DesktopShape() {}

    /**
     * Bounds {left, top, right, bottom} of the device's shape (`aspect`, width over height of its
     * picture) below a caption of `caption` pixels, about the window's middle and within the
     * monitor; null when the window is near that shape already. Plain Java, tested on the host.
     */
    static int[] shaped(int[] window, int caption, float aspect, int[] monitor) {
        int ww = window[2] - window[0], wh = window[3] - window[1];
        int mw = monitor[2] - monitor[0], mh = monitor[3] - monitor[1];
        if (aspect <= 0 || ww <= 0 || wh <= caption || mw <= 0 || mh <= 0) return null;
        float has = (float) ww / (wh - caption);
        if (has < aspect * NEAR && has * NEAR > aspect) return null;
        int height = Math.min(wh, Math.round(mh * MAX_HEIGHT));
        int width = Math.round((height - caption) * aspect);
        if (width > mw * MAX_HEIGHT) {  // a wide device on a narrow monitor
            width = Math.round(mw * MAX_HEIGHT);
            height = Math.round(width / aspect) + caption;
        }
        int left = (window[0] + window[2]) / 2 - width / 2, top = (window[1] + window[3]) / 2 - height / 2;
        left = Math.max(monitor[0], Math.min(left, monitor[2] - width));
        top = Math.max(monitor[1], Math.min(top, monitor[3] - height));
        return new int[] {left, top, left + width, top + height};
    }

    /** What left does with a window's size as it stops (DesktopWindow.left). */
    static final int KEEP = 0, FORGET = 1, SAVE = 2;

    /**
     * A desktop window left at width x height: KEEP what was noted when it fills the display
     * (display, {width, height}: full screen is a way of showing the window, not a size for
     * it) or is the size this window opened at (opened, {width, height}; null if not known),
     * the system's and not the person's; FORGET it when it is a shape the app gave it (shaped,
     * {width, height} pairs); otherwise SAVE it, as the person's size.
     */
    static int left(int[] opened, int width, int height, int[][] shaped, int[] display) {
        if (display != null && display[0] == width && display[1] == height) return KEEP;
        if (opened != null && opened[0] == width && opened[1] == height) return KEEP;
        for (int[] s : shaped) if (s[0] == width && s[1] == height) return FORGET;
        return SAVE;
    }

    /**
     * The opening size left compares with after a stop it answered what: once the person's
     * size was saved, the size it opened at is no longer the system's (resized back to it, it
     * is theirs again), so null.
     */
    static int[] openedAfter(int what, int[] opened) {
        return what == SAVE ? null : opened;
    }

    /**
     * The opening size left compares with for a window now on display (-1: not a desktop one)
     * at now ({width, height}), noted on openedDisplay as opened: kept on the same display; on
     * another, the size it arrives at, the system's (moved, or recreated there); none off one.
     */
    static int[] openedOn(int display, int openedDisplay, int[] opened, int[] now) {
        if (display == openedDisplay) return opened;
        return display < 0 ? null : now;
    }

    /**
     * Width over height of a panel spec ("WIDTHxHEIGHT@PPI", as Kernel records a Mac's), or
     * fallback when there is none or it does not parse.
     */
    static float aspect(String spec, float fallback) {
        if (spec == null) return fallback;
        int x = spec.indexOf('x');
        if (x <= 0) return fallback;
        int end = spec.indexOf('@', x);
        try {
            int w = Integer.parseInt(spec.substring(0, x).trim());
            int h = Integer.parseInt(spec.substring(x + 1, end < 0 ? spec.length() : end).trim());
            return w > 0 && h > 0 ? (float) w / h : fallback;
        } catch (NumberFormatException e) {
            return fallback;
        }
    }
}
