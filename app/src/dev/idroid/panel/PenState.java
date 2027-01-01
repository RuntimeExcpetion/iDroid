// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;

/**
 * What an Android stylus (an S Pen, a USI pen, any pen Android reports as TOOL_TYPE_STYLUS)
 * means to the system iDroid runs: the whole translation, in plain Java for the host's tests.
 * PanelView feeds it the pen's samples and carries out what it decides.
 *
 * <ul>
 * <li>{@link Target#PENCIL} (an iPad): the pen is an Apple Pencil. Its button is no barrel,
 *     as a Pencil 2 has none: a click of it is the Pencil's double-tap; held while writing it is
 *     nothing.
 * <li>{@link Target#MOUSE} (an iPhone or a Mac, which take no Pencil): the pen is a mouse.
 *     Hovering moves the pointer, the tip is a touch (the Mac's left button), and a click of
 *     the button, or a stroke begun with it held, is a right click.
 * <li>{@link Target#NONE}: the pen is whatever the system makes of a touch; its button nothing.
 * </ul>
 */
final class PenState {
    enum Target { PENCIL, MOUSE, NONE }

    /** A sample of a mouse's pen tip (tip): its own down, move, up or cancel, or another contact's. */
    enum Tip { DOWN, MOVE, UP, CANCEL, OTHER_DOWN, OTHER_UP }

    /** What a click of the pen's button does (click). */
    enum Click { PENCIL_TAP, RIGHT_CLICK, NOTHING }

    /** A press of the pen's button no longer than this, the tip not touching, is a click. */
    static final long CLICK_MS = 600;
    /** Minimum interval between emitted Apple Pencil double-taps across input paths. */
    static final long TAP_DEBOUNCE_MS = 150;
    /** A mouse's buttons, as PanelLink.pointer takes them. */
    static final int LEFT = 1, RIGHT = 2;

    private static final class ButtonPress {
        long downAt = -1;
        boolean touched;

        boolean active() {
            return downAt >= 0;
        }

        void noteTouch() {
            if (downAt >= 0) touched = true;
        }

        void cancel() {
            downAt = -1;
            touched = false;
        }

        boolean sample(long timeMs, boolean down, boolean touching) {
            if (down && downAt < 0) {
                downAt = timeMs;
                touched = touching;
            } else if (down) {
                touched |= touching;
            } else if (downAt >= 0) {
                boolean click = !touched && !touching && timeMs - downAt <= CLICK_MS;
                cancel();
                return click;
            }
            return false;
        }
    }

    final Target target;
    /** Independent button presses for MotionEvent, KeyEvent, and OPLUS broadcast sources. */
    private final ButtonPress motionButton = new ButtonPress();
    private final ButtonPress keyButton = new ButtonPress();
    private final ButtonPress broadcastButton = new ButtonPress();
    /** When the last Apple Pencil double-tap was emitted (ms), or -1 before any. */
    private long lastTapAt = -1;
    /** The pointer id of a right-click stroke (strokeBegins), or -1. */
    private int rightId = -1;

    PenState(Target target) {
        this.target = target;
    }

    boolean pencil() {
        return target == Target.PENCIL;
    }

    boolean mouse() {
        return target == Target.MOUSE;
    }

    /** Marks all in-progress button presses across input paths as having overlapped tip contact. */
    void noteTipContact() {
        motionButton.noteTouch();
        keyButton.noteTouch();
        broadcastButton.noteTouch();
    }

    /**
     * A sample of the pen's button (`down`) at `timeMs`, the tip `touching` or not; true when it
     * completes a click: down and up within CLICK_MS, the tip not touching meanwhile.
     */
    boolean button(long timeMs, boolean down, boolean touching) {
        if (target == Target.NONE) return false;
        if (touching) {
            keyButton.noteTouch();
            broadcastButton.noteTouch();
        }
        return motionButton.sample(timeMs, down, touching);
    }

    /** Tracks a stylus side-button KeyEvent independently of MotionEvent hover button flags. */
    boolean keyButton(long timeMs, boolean down, boolean touching) {
        if (target != Target.PENCIL) return false;
        if (touching) {
            motionButton.noteTouch();
            broadcastButton.noteTouch();
        }
        return keyButton.sample(timeMs, down, touching);
    }

    /** Discards an in-progress KeyEvent button press without affecting other input paths. */
    void cancelKeyButton() {
        keyButton.cancel();
    }

    /**
     * Evaluates an OPLUS IPeManager side-button broadcast while enforcing the no-contact rule.
     * PENCIL_DOUBLE_CLICK is a completed gesture rejected during active contact; PENCIL_SINGLE_CLICK
     * tracks down/up pairs when present and rejects presses that overlap writing or exceed CLICK_MS.
     */
    boolean broadcastClick(long timeMs, boolean doubleClick, String actionExtra, boolean touching) {
        if (target != Target.PENCIL) return false;
        if (touching) noteTipContact();
        if (doubleClick) {
            return !touching;
        }
        if ("down".equalsIgnoreCase(actionExtra)) {
            return broadcastButton.sample(timeMs, true, touching);
        }
        if ("up".equalsIgnoreCase(actionExtra)) {
            if (broadcastButton.active()) {
                return broadcastButton.sample(timeMs, false, touching);
            }
            return !touching;
        }
        return actionExtra == null && !touching;
    }

    /** What a click of the button (button) does here. */
    Click click() {
        switch (target) {
            case PENCIL: return Click.PENCIL_TAP;
            case MOUSE: return Click.RIGHT_CLICK;
            default: return Click.NOTHING;
        }
    }

    /**
     * The tip of pointer `id` went down, the button held or not; true when the stroke is a
     * right click (a mouse's only, one at a time), held until strokeEnds.
     */
    boolean strokeBegins(int id, boolean buttonHeld) {
        if (target != Target.MOUSE || !buttonHeld || rightId >= 0) return false;
        rightId = id;
        return true;
    }

    /** Whether pointer `id`'s stroke is a right click. */
    boolean rightStroke(int id) {
        return rightId >= 0 && id == rightId;
    }

    /** The mouse buttons pointer `id`'s stroke holds while its tip is down. */
    int strokeButtons(int id) {
        return rightStroke(id) ? RIGHT : LEFT;
    }

    /** Pointer `id`'s tip lifted (or was cancelled); true when it ends a right click. */
    boolean strokeEnds(int id) {
        if (!rightStroke(id)) return false;
        rightId = -1;
        return true;
    }

    /**
     * The mouse buttons a pen holds after a sample of its tip, pointer `id`: a stroke's
     * (strokeButtons) from its DOWN to its UP or CANCEL, none after. Another contact going down
     * or up meanwhile (a finger, a palm) leaves the stroke pressed as it was.
     */
    int tip(Tip tip, int id, boolean buttonHeld) {
        switch (tip) {
            case DOWN:
                strokeBegins(id, buttonHeld);
                return strokeButtons(id);
            case MOVE:
            case OTHER_DOWN:
            case OTHER_UP:
                return strokeButtons(id);
            default:
                strokeEnds(id);
                return 0;
        }
    }

    /**
     * Guards Apple Pencil double-tap emission against duplicate triggers across broadcast,
     * KeyEvent, and MotionEvent paths within TAP_DEBOUNCE_MS. Rejects out-of-order stale
     * timestamps without rewinding lastTapAt.
     */
    boolean allowTap(long timeMs) {
        if (target != Target.PENCIL) return false;
        if (lastTapAt >= 0) {
            long delta = timeMs - lastTapAt;
            if (delta < 0 || delta < TAP_DEBOUNCE_MS) return false;
        }
        lastTapAt = timeMs;
        return true;
    }

    /** Discards an in-progress MotionEvent button press without producing a click. */
    void cancelButton() {
        motionButton.cancel();
    }

    /** Ends an orphaned right-click tip stroke without discarding an active button press. */
    boolean cancelStroke() {
        boolean held = rightId >= 0;
        rightId = -1;
        return held;
    }

    /** Everything let go (the touches cancelled); true when a right click was held. */
    boolean reset() {
        boolean held = cancelStroke();
        motionButton.cancel();
        keyButton.cancel();
        broadcastButton.cancel();
        return held;
    }
}
