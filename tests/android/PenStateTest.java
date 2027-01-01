// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;

/** PenState: an Android stylus as an Apple Pencil (iPad), a mouse (iPhone, Mac) or neither. */
public final class PenStateTest {
    private static void check(boolean ok, String what) {
        if (!ok) throw new AssertionError(what);
    }

    public static void main(String[] args) {
        // A click of the button: down and up quickly, the tip not touching.
        PenState pen = new PenState(PenState.Target.PENCIL);
        check(!pen.button(0, true, false), "press is no click");
        check(!pen.button(50, true, false), "held is no click");
        check(pen.button(120, false, false), "quick release clicks");
        check(!pen.button(200, false, false), "a release clicks once");

        // Held too long: no click.
        check(!pen.button(1000, true, false), "press");
        check(!pen.button(1000 + PenState.CLICK_MS + 1, false, false), "long press is no click");
        check(!pen.button(2000, true, false), "press");
        check(pen.button(2000 + PenState.CLICK_MS, false, false), "a press of CLICK_MS still clicks");

        // Held while the tip touched (writing, or a right-click stroke): no click, even when the
        // button is let go after the tip lifted.
        check(!pen.button(3000, true, false), "press");
        check(!pen.button(3050, true, true), "tip down");
        check(!pen.button(3100, true, false), "tip up");
        check(!pen.button(3150, false, false), "release after writing is no click");
        check(!pen.button(4000, true, true), "pressed while writing");
        check(!pen.button(4050, false, true), "released while writing is no click");

        // What a click does, by system.
        check(new PenState(PenState.Target.PENCIL).click() == PenState.Click.PENCIL_TAP, "iPad: Pencil double-tap");
        check(new PenState(PenState.Target.MOUSE).click() == PenState.Click.RIGHT_CLICK, "iPhone, Mac: right click");
        PenState none = new PenState(PenState.Target.NONE);
        check(none.click() == PenState.Click.NOTHING, "others: nothing");
        none.button(0, true, false);
        check(!none.button(10, false, false), "others see no click");

        // A mouse's strokes: begun with the button held, a right click to the end; else the left.
        PenState mouse = new PenState(PenState.Target.MOUSE);
        check(!mouse.strokeBegins(4, false), "plain stroke is no right click");
        check(mouse.strokeButtons(4) == PenState.LEFT, "plain stroke holds the left button");
        check(!mouse.strokeEnds(4), "plain stroke ends no right click");
        check(mouse.strokeBegins(5, true), "button held: right click");
        check(mouse.rightStroke(5) && mouse.strokeButtons(5) == PenState.RIGHT, "held to its end");
        check(!mouse.strokeBegins(6, true), "one right click at a time");
        check(!mouse.rightStroke(6), "the other pointer is no right click");
        check(mouse.strokeEnds(5), "lift ends the right click");
        check(!mouse.rightStroke(5) && !mouse.strokeEnds(5), "ended once");

        // The Pencil draws with the button held: no right click.
        PenState pencil = new PenState(PenState.Target.PENCIL);
        check(!pencil.strokeBegins(1, true), "a Pencil stroke is no right click");

        // Cancelled touches let a held right click go, and a pending click.
        mouse.strokeBegins(7, true);
        mouse.button(0, true, false);
        check(mouse.reset(), "reset lets the right click go");
        check(!mouse.rightStroke(7), "nothing held after reset");
        check(!mouse.button(10, false, false), "no click after reset");
        check(!mouse.reset(), "nothing to let go");

        // Primary-down cleanup (cancelStroke) releases an orphaned right-click stroke while
        // preserving the current stylus DOWN's button sample across a stationary tap (no MOVE).
        mouse.strokeBegins(9, true);  // orphaned right-click stroke whose UP was lost
        check(!mouse.button(5000, true, true), "onTouchEvent records button-held stylus DOWN");
        check(mouse.cancelStroke(), "cancelStroke releases the orphaned stroke");
        check(!mouse.rightStroke(9) && !mouse.cancelStroke(), "orphaned stroke cleared once");
        check(mouse.strokeBegins(0, true), "current stylus DOWN starts its right-click stroke");
        check(!mouse.button(5040, true, false), "stationary tip UP with button still held");
        check(mouse.strokeEnds(0), "tip UP ends the right-click stroke");
        check(!mouse.button(5080, false, false), "releasing button within CLICK_MS produces no second click");

        // A Mac's pen tip as a mouse's buttons (tip).
        PenState mac = new PenState(PenState.Target.MOUSE);
        check(mac.tip(PenState.Tip.DOWN, 3, true) == PenState.RIGHT, "button held: a right-click stroke");
        check(mac.tip(PenState.Tip.CANCEL, 3, false) == 0, "a cancel lets go");
        check(mac.tip(PenState.Tip.DOWN, 3, false) == PenState.LEFT, "after a cancelled right click, the same id's next stroke is the left");
        check(mac.tip(PenState.Tip.UP, 3, false) == 0, "lift");

        // Another contact (a finger, a palm) during a pen drag leaves it pressed.
        check(mac.tip(PenState.Tip.DOWN, 0, false) == PenState.LEFT, "drag begins");
        check(mac.tip(PenState.Tip.OTHER_DOWN, 0, false) == PenState.LEFT, "a finger lands: still pressed");
        check(mac.tip(PenState.Tip.MOVE, 0, false) == PenState.LEFT, "drag goes on");
        check(mac.tip(PenState.Tip.OTHER_UP, 0, false) == PenState.LEFT, "the finger lifts: still pressed");
        check(mac.tip(PenState.Tip.UP, 0, false) == 0, "the pen lifts");
        check(mac.tip(PenState.Tip.DOWN, 1, true) == PenState.RIGHT, "a right-click drag");
        check(mac.tip(PenState.Tip.OTHER_DOWN, 1, false) == PenState.RIGHT, "a finger lands: still the right");
        check(mac.tip(PenState.Tip.UP, 1, false) == 0 && !mac.rightStroke(1), "the pen's own lift ends it");

        // Double-tap debounce across broadcast, KeyEvent, and MotionEvent paths (including reverse order).
        PenState debounced = new PenState(PenState.Target.PENCIL);
        check(debounced.allowTap(1050), "first tap allowed");
        check(!debounced.allowTap(1040), "out-of-order stale tap rejected");
        check(!debounced.allowTap(1050 + PenState.TAP_DEBOUNCE_MS - 1), "duplicate tap suppressed without rewinding");
        check(debounced.allowTap(1050 + PenState.TAP_DEBOUNCE_MS), "tap after debounce allowed");
        check(!new PenState(PenState.Target.MOUSE).allowTap(1000), "mouse target never emits Pencil tap");
        check(!new PenState(PenState.Target.NONE).allowTap(1000), "none target never emits Pencil tap");

        // Broadcast no-contact enforcement and down/up press tracking.
        PenState bcast = new PenState(PenState.Target.PENCIL);
        check(!bcast.broadcastClick(1000, true, null, true), "double-click during writing rejected");
        check(bcast.broadcastClick(1000, true, null, false), "double-click while idle accepted");
        check(!bcast.broadcastClick(2000, false, "down", false), "single-click down recorded");
        bcast.noteTipContact();
        check(!bcast.broadcastClick(2100, false, "up", false), "single-click spanning writing rejected");
        check(!bcast.broadcastClick(3000, false, "down", false), "single-click down recorded");
        check(!bcast.broadcastClick(3000 + PenState.CLICK_MS + 1, false, "up", false), "long single-click rejected");
        check(!bcast.broadcastClick(4000, false, "down", false), "single-click down recorded");
        check(bcast.broadcastClick(4100, false, "up", false), "quick single-click down+up accepted");
        check(bcast.broadcastClick(5000, false, "up", false), "stateless up while idle accepted");
        check(!bcast.broadcastClick(5000, false, "up", true), "stateless up while writing rejected");
        check(bcast.broadcastClick(5000, false, null, false), "missing action while idle accepted");
        check(!bcast.broadcastClick(5000, false, null, true), "missing action while writing rejected");

        // KeyEvent presses stay isolated from unflagged MotionEvent hover samples.
        PenState keys = new PenState(PenState.Target.PENCIL);
        check(!keys.keyButton(6000, true, false), "key down recorded");
        check(!keys.button(6020, false, false), "unflagged hover does not release key press");
        keys.cancelKeyButton();
        check(!keys.keyButton(6050, false, false), "canceled key up emits nothing");

        check(!keys.keyButton(7000, true, false), "key down recorded");
        check(!keys.button(7020, false, false), "unflagged hover does not release key press");
        check(!keys.keyButton(7000 + PenState.CLICK_MS + 1, false, false), "delayed key up rejected");

        check(!keys.keyButton(8000, true, false), "key down recorded");
        check(!keys.button(8020, false, false), "unflagged hover does not release key press");
        check(keys.keyButton(8080, false, false), "quick key up after hover accepted");

        check(!keys.keyButton(9000, true, false), "key down recorded");
        check(!keys.button(9020, false, true), "tip contact noted during key hold");
        check(!keys.keyButton(9080, false, false), "tip contact invalidates key press");

        check(!keys.keyButton(9500, true, false), "key down recorded");
        keys.reset();
        check(!keys.keyButton(9550, false, false), "reset clears in-progress key press");

        System.out.println("PenStateTest: ok");
    }
}
