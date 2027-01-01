// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import java.util.ArrayList;
import java.util.List;

public final class ExternalTouchTest {
    private static final class Event {
        final long nanos;
        final int finger, phase;
        final float x, y;

        Event(long nanos, int finger, int phase, float x, float y) {
            this.nanos = nanos;
            this.finger = finger;
            this.phase = phase;
            this.x = x;
            this.y = y;
        }

        @Override public String toString() {
            return nanos + ":" + finger + ":" + phase + ":" + x + "," + y;
        }
    }

    private static void check(boolean cond, String msg) {
        if (!cond) throw new AssertionError(msg);
    }

    private static void checkEvent(Event e, long nanos, int finger, int phase, float x, float y, String msg) {
        if (e.nanos != nanos || e.finger != finger || e.phase != phase
                || Math.abs(e.x - x) > 1e-6f || Math.abs(e.y - y) > 1e-6f) {
            throw new AssertionError(msg + ": got " + e);
        }
    }

    public static void main(String[] args) {
        ExternalTouch touch = new ExternalTouch();
        List<Event> out = new ArrayList<>();
        ExternalTouch.Sink sink = (nanos, finger, phase, x, y) -> out.add(new Event(nanos, finger, phase, x, y));

        // One contact goes down, moves across the panel, and lifts. Its finger is free afterwards.
        touch.primaryDown(10, 7, 0.25f, 0.5f, sink);
        touch.move(20, 7, 0.75f, 0.25f, sink);
        touch.up(30, 7, 0.9f, 0.1f, false, sink);
        check(out.size() == 3, "single contact event count");
        checkEvent(out.get(0), 10, 0, ExternalTouch.DOWN, 0.25f, 0.5f, "down");
        checkEvent(out.get(1), 20, 0, ExternalTouch.MOVE, 0.75f, 0.25f, "move");
        checkEvent(out.get(2), 30, 0, ExternalTouch.UP, 0.9f, 0.1f, "up");
        check(touch.isEmpty(), "contact released");

        // Two contacts need distinct guest fingers even when Android's pointer ids repeat across gestures.
        out.clear();
        touch.primaryDown(40, 7, 0.1f, 0.1f, sink);
        touch.down(41, 9, 0.2f, 0.2f, sink);
        check(touch.fingerOf(7) == 0, "first pointer gets finger 0");
        check(touch.fingerOf(9) == 1, "second pointer gets finger 1");
        touch.move(42, 9, 0.3f, 0.4f, sink);
        touch.up(43, 7, 0.0f, 0.0f, false, sink);
        touch.up(44, 9, 0.5f, 0.5f, true, sink);
        check(out.get(1).finger == 1, "second pointer slots to 1");
        check(out.get(2).phase == ExternalTouch.MOVE && out.get(2).finger == 1, "second pointer movement");
        check(out.get(4).phase == ExternalTouch.CANCEL, "canceled pointer sends cancel");
        check(touch.isEmpty(), "both contacts released");

        // A new gesture cancels stale contacts before using its own finger.
        out.clear();
        touch.primaryDown(50, 1, 0.1f, 0.2f, sink);
        touch.primaryDown(60, 2, 0.6f, 0.7f, sink);
        check(out.size() == 3, "first down, stale cancel, and new down");
        check(out.get(0).phase == ExternalTouch.DOWN, "first contact went down");
        check(out.get(1).phase == ExternalTouch.CANCEL && out.get(1).finger == 0, "stale contact canceled");
        check(out.get(2).phase == ExternalTouch.DOWN && out.get(2).finger == 0, "new contact reuses the slot");
        check(touch.fingerOf(2) == 0 && !touch.active(1), "new pointer owns the slot");

        // Coordinates are clamped, and a drop in the middle of a gesture releases at the last position.
        out.clear();
        touch.up(61, 2, 0.6f, 0.7f, false, sink);
        touch.primaryDown(70, 3, -2f, 3f, sink);
        touch.move(71, 3, 0.35f, 0.45f, sink);
        touch.up(72, 3, Float.NaN, Float.NaN, false, sink);
        check(out.get(1).x == 0f && out.get(1).y == 1f, "coordinates clamp");
        check(out.get(3).x == 0.35f && out.get(3).y == 0.45f, "invalid release uses last position");
        check(out.get(3).phase == ExternalTouch.UP, "release is sent");

        // A sixth simultaneous pointer is ignored; the other five continue.
        out.clear();
        touch.primaryDown(80, 0, 0.1f, 0.1f, sink);
        for (int p = 1; p < 6; ++p) touch.down(80 + p, p, 0.1f + p / 10f, 0.2f, sink);
        check(out.size() == 5, "five contacts accepted");
        check(!touch.active(5), "sixth contact ignored");
        touch.move(90, 4, 0.9f, 0.9f, sink);
        check(out.get(out.size() - 1).x == 0.9f, "accepted contact still moves");
        touch.cancelAll(91, sink);
        check(touch.isEmpty(), "cancelAll releases every contact");
        check(out.get(out.size() - 1).phase == ExternalTouch.CANCEL, "cancelAll sends cancel");

        // Forgetting a connection does not send anything to the link that has gone away.
        out.clear();
        touch.down(100, 0, 0.5f, 0.5f, sink);
        int beforeReset = out.size();
        touch.reset();
        check(out.size() == beforeReset && touch.isEmpty(), "reset clears silently");

        System.out.println("ExternalTouchTest: ok");
    }
}
