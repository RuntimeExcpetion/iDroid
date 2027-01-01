// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;

import java.io.IOException;
import java.lang.reflect.InvocationTargetException;
import java.lang.reflect.Method;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;

/**
 * The wire of the two native clock links, against a peer that only replays a reply:
 * the request's fields and sizes, and every reply the guest may send that must be refused.
 * The peer is tests/host/clock-stubs' HostSocket, so neither a socket nor a device is needed.
 */
public final class NativeClockProtocolTest {
    private static final long STOPWATCH = 0x324e5453L, COUNTDOWN = 0x31524454L;
    private static final int STOPWATCH_SIZE = 72 + 128 * 8, COUNTDOWN_SIZE = 80;

    private static int checks;

    private static void check(boolean ok, String what) {
        checks++;
        if (!ok) throw new AssertionError(what);
    }

    private static Method method(Class<?> owner, Class<?>... params) throws Exception {
        Method m = owner.getDeclaredMethod("exchange", params);
        m.setAccessible(true);
        return m;
    }

    private static byte[] stopwatchReply(long epoch, long state, double value, double... laps) {
        ByteBuffer b = ByteBuffer.allocate(STOPWATCH_SIZE).order(ByteOrder.LITTLE_ENDIAN);
        b.putLong(STOPWATCH).putLong(epoch).putLong(0).putLong(state).putDouble(value);
        b.position(64);
        b.putLong(laps.length);
        for (double lap : laps) b.putDouble(lap);
        return b.array();
    }

    private static byte[] countdownReply(long state, long hi, long lo, double value, double duration) {
        ByteBuffer b = ByteBuffer.allocate(COUNTDOWN_SIZE).order(ByteOrder.LITTLE_ENDIAN);
        b.putLong(COUNTDOWN).putLong(state).putLong(hi).putLong(lo).putDouble(value).putDouble(duration);
        return b.array();
    }

    private static StopwatchPair.Sample readStopwatch(byte[] reply, StopwatchPair.Sample before,
            StopwatchPair.Sample desired) throws Exception {
        HostSocket peer = HostSocket.replying(reply);
        return (StopwatchPair.Sample) method(NativeStopwatch.class, HostSocket.class,
                StopwatchPair.Sample.class, StopwatchPair.Sample.class).invoke(null, peer, before, desired);
    }

    private static CountdownPair.Reading readCountdown(byte[] reply, CountdownPair.Reading before,
            CountdownPair.Reading desired) throws Exception {
        HostSocket peer = HostSocket.replying(reply);
        return (CountdownPair.Reading) method(NativeCountdown.class, HostSocket.class,
                CountdownPair.Reading.class, CountdownPair.Reading.class).invoke(null, peer, before, desired);
    }

    private static void refused(String what, Callable call) throws Exception {
        checks++;
        try {
            call.run();
        } catch (InvocationTargetException e) {
            if (e.getCause() instanceof IOException) return;
            throw new AssertionError(what + ": " + e.getCause());
        }
        throw new AssertionError(what + ": accepted");
    }

    private interface Callable { void run() throws Exception; }

    public static void main(String[] args) throws Exception {
        // A read asks for one: the magic, two zeros and READ, in the whole 1096 bytes.
        StopwatchPair.Sample read = readStopwatch(stopwatchReply(7, 0, 0), null, null);
        check(read.epoch == 7 && read.state == 0 && read.value == 0 && read.laps.length == 0,
                "read sample");

        HostSocket asking = HostSocket.replying(stopwatchReply(7, 0, 0));
        method(NativeStopwatch.class, HostSocket.class, StopwatchPair.Sample.class, StopwatchPair.Sample.class)
                .invoke(null, asking, null, null);
        ByteBuffer request = ByteBuffer.wrap(asking.sent()).order(ByteOrder.LITTLE_ENDIAN);
        check(asking.sent().length == STOPWATCH_SIZE, "stopwatch request size " + asking.sent().length);
        check(request.getLong(0) == STOPWATCH, "stopwatch magic");
        check(request.getLong(8) == 0 && request.getLong(16) == 0 && request.getLong(24) == 3,
                "a read is magic, 0, 0, READ");

        // A change carries the epoch, both states, both values, the guest's own time and the laps.
        // The two samples carry epochs of their own: the request carries before's, and a reply has to
        // come back with that same one.
        StopwatchPair.Sample before = new StopwatchPair.Sample(11, 1, 2.5, 1.0, 2.0);
        StopwatchPair.Sample desired = new StopwatchPair.Sample(12, 2, 3.5, 1.0, 2.0, 3.0);
        HostSocket changing = HostSocket.replying(stopwatchReply(11, 2, 3.5, 1.0, 2.0, 3.0));
        double t0 = ClockLink.now();
        StopwatchPair.Sample confirmed = (StopwatchPair.Sample) method(NativeStopwatch.class,
                HostSocket.class, StopwatchPair.Sample.class, StopwatchPair.Sample.class)
                .invoke(null, changing, before, desired);
        double t1 = ClockLink.now();
        ByteBuffer change = ByteBuffer.wrap(changing.sent()).order(ByteOrder.LITTLE_ENDIAN);
        check(change.getLong(8) == 11, "the change carries the source's epoch");
        check(change.getLong(16) == 1 && change.getLong(24) == 2, "the change carries both states");
        check(change.getDouble(32) == 3.5 && change.getDouble(40) == 2.5, "the change carries both values");
        // The deadline is the guest's time plus three quarters of a second, not some time near it.
        double deadline = change.getDouble(48);
        check(deadline >= t0 + 0.75 && deadline <= t1 + 0.75, "the change carries the guest's time");
        check(change.getLong(56) == 2 && change.getLong(64) == 3, "the change carries both lap counts");
        check(change.getDouble(72) == 1.0 && change.getDouble(80) == 2.0 && change.getDouble(88) == 3.0,
                "the change carries the laps");
        check(confirmed.same(desired), "the confirmed sample is the change");

        // Every reply the guest may send that is not this model is refused.
        refused("wrong magic", () -> {
            byte[] reply = stopwatchReply(7, 1, 1);
            ByteBuffer.wrap(reply).order(ByteOrder.LITTLE_ENDIAN).putLong(0, STOPWATCH + 1);
            readStopwatch(reply, null, null);
        });
        refused("an epoch of zero", () -> readStopwatch(stopwatchReply(0, 1, 1), null, null));
        refused("a state past READ", () -> readStopwatch(stopwatchReply(1, 3, 1), null, null));
        refused("a running stopwatch at zero", () -> readStopwatch(stopwatchReply(1, 0, 1), null, null));
        refused("a negative value", () -> readStopwatch(stopwatchReply(1, 1, -1), null, null));
        refused("an infinite value", () -> readStopwatch(stopwatchReply(1, 1, Double.POSITIVE_INFINITY), null, null));
        refused("a lap count past 128", () -> {
            byte[] reply = stopwatchReply(1, 1, 1);
            ByteBuffer.wrap(reply).order(ByteOrder.LITTLE_ENDIAN).putLong(64, 129);
            readStopwatch(reply, null, null);
        });
        refused("a negative lap count", () -> {
            byte[] reply = stopwatchReply(1, 1, 1);
            ByteBuffer.wrap(reply).order(ByteOrder.LITTLE_ENDIAN).putLong(64, -1);
            readStopwatch(reply, null, null);
        });
        refused("a negative lap", () -> readStopwatch(stopwatchReply(1, 1, 1, -0.5), null, null));
        refused("a lap that is not a number", () -> readStopwatch(stopwatchReply(1, 1, 1, Double.NaN), null, null));
        refused("a change answered from another epoch", () -> readStopwatch(
                stopwatchReply(12, 2, 3.5, 1.0, 2.0, 3.0), before, desired));
        refused("a change the guest did not make", () -> readStopwatch(stopwatchReply(11, 1, 2.5, 1.0, 2.0),
                before, desired));

        // The countdown: 80 bytes, and a reading of state, hi, lo, value, duration.
        HostSocket counting = HostSocket.replying(countdownReply(3, 5, 6, 42.5, 60));
        CountdownPair.Reading reading = (CountdownPair.Reading) method(NativeCountdown.class,
                HostSocket.class, CountdownPair.Reading.class, CountdownPair.Reading.class)
                .invoke(null, counting, null, null);
        check(counting.sent().length == COUNTDOWN_SIZE, "countdown request size");
        check(ByteBuffer.wrap(counting.sent()).order(ByteOrder.LITTLE_ENDIAN).getLong(0) == COUNTDOWN,
                "countdown magic");
        check(reading.state == 3 && reading.hi == 5 && reading.lo == 6
                && reading.value == 42.5 && reading.duration == 60, "the reading is the reply");

        // A change asks the guest for the new state, and never for EMPTY: a timer it has is stopped.
        CountdownPair.Reading idle = new CountdownPair.Reading(CountdownPair.EMPTY, 0, 0, 0, 0);
        CountdownPair.Reading started = new CountdownPair.Reading(CountdownPair.RUNNING, 5, 6, 60, 90);
        HostSocket starting = HostSocket.replying(countdownReply(CountdownPair.RUNNING, 5, 6, 60, 90));
        double c0 = ClockLink.now();
        method(NativeCountdown.class, HostSocket.class, CountdownPair.Reading.class, CountdownPair.Reading.class)
                .invoke(null, starting, idle, started);
        double c1 = ClockLink.now();
        ByteBuffer ask = ByteBuffer.wrap(starting.sent()).order(ByteOrder.LITTLE_ENDIAN);
        check(ask.getLong(8) == CountdownPair.EMPTY && ask.getLong(16) == 0 && ask.getLong(24) == 0,
                "the change carries what the guest had");
        check(ask.getLong(48) == CountdownPair.RUNNING, "the change carries the state asked for");
        check(ask.getDouble(56) == 60 && ask.getDouble(64) == 90, "the change carries the timer asked for");
        double askDeadline = ask.getDouble(72);
        check(askDeadline >= c0 + 1 && askDeadline <= c1 + 1, "the change carries the guest's time");

        HostSocket stopping = HostSocket.replying(countdownReply(CountdownPair.STOP, 5, 6, 0, 60));
        method(NativeCountdown.class, HostSocket.class, CountdownPair.Reading.class, CountdownPair.Reading.class)
                .invoke(null, stopping, new CountdownPair.Reading(CountdownPair.RUNNING, 5, 6, 30, 60), idle);
        ByteBuffer stopAsk = ByteBuffer.wrap(stopping.sent()).order(ByteOrder.LITTLE_ENDIAN);
        check(stopAsk.getLong(8) == CountdownPair.RUNNING && stopAsk.getLong(16) == 5
                && stopAsk.getLong(24) == 6, "the stop carries the state and UUID the guest had");
        check(stopAsk.getDouble(32) == 30 && stopAsk.getDouble(40) == 60,
                "the stop carries the value and duration the guest had");
        check(stopAsk.getLong(48) == CountdownPair.STOP, "asking for EMPTY asks the guest to stop");

        refused("a countdown reply with another magic", () -> readCountdown(new byte[COUNTDOWN_SIZE], null, null));

        System.out.println("NativeClockProtocolTest: " + checks + " checks ok");
    }
}
