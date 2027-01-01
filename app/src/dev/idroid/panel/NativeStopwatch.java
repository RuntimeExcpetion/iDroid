// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;

import android.content.Context;
import dev.idroid.panel.StopwatchPair.Sample;

import java.io.DataInputStream;
import java.io.File;
import java.io.IOException;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;

/** Relay only the two native stopwatch models. Lives with the companion boot in :watch. */
final class NativeStopwatch {
    private static final String PATH = "root/private/var/tmp/idroid-native-clock.sock";
    private static final long MAGIC = 0x324e5453, READ = 3;
    private static volatile NativeStopwatch active;
    private final File phone, watch;
    private final NativeCountdown countdown;
    private final NativeAlarms alarms;

    private NativeStopwatch(Context c, boolean syncAlarms) {
        alarms = syncAlarms ? new NativeAlarms(c) : null;
        countdown = new NativeCountdown(c);
        phone = new File(Device.PHONE.home(c), PATH);
        watch = new File(Device.WATCH.home(c), PATH);
    }

    static synchronized void start(Context c, boolean syncAlarms) {
        if (active != null) return;
        active = new NativeStopwatch(c, syncAlarms);
        if (active.alarms != null) new Thread(active.alarms, "native-alarms").start();
        new Thread(active.countdown, "native-countdown").start();
        new Thread(active::run, "native-stopwatch").start();
    }

    static synchronized void stop() {
        NativeStopwatch old = active;
        active = null;
        if (old != null) {
            old.countdown.stop();
            if (old.alarms != null) old.alarms.stop();
            old.shutdown();
        }
    }

    private volatile boolean stopped;
    private HostSocket phoneLink, watchLink; // guarded by this

    private void disconnect() {
        HostSocket p, w;
        synchronized (this) {
            p = phoneLink;
            w = watchLink;
        }
        close(p);
        close(w);
    }

    private void shutdown() {
        HostSocket p, w;
        synchronized (this) {
            stopped = true;
            p = phoneLink;
            w = watchLink;
            phoneLink = watchLink = null;
        }
        close(p);
        close(w);
    }

    private static void close(HostSocket socket) {
        if (socket != null) try { socket.close(); } catch (IOException ignored) { }
    }

    private static Sample exchange(HostSocket socket, Sample before, Sample desired) throws IOException {
        ByteBuffer b = ByteBuffer.allocate(72 + 128 * 8).order(ByteOrder.LITTLE_ENDIAN);
        b.putLong(MAGIC);
        if (desired == null) {
            b.putLong(0).putLong(0).putLong(READ);
        } else {
            b.putLong(before.epoch).putLong(before.state).putLong(desired.state)
                    .putDouble(desired.value).putDouble(before.value)
                    .putDouble(System.currentTimeMillis() / 1000.0 - 978307200 + 0.75)
                    .putLong(before.laps.length).putLong(desired.laps.length);
            for (double lap : desired.laps) b.putDouble(lap);
        }
        socket.getOutputStream().write(b.array());
        new DataInputStream(socket.getInputStream()).readFully(b.array());
        b.rewind();
        if (b.getLong() != MAGIC) throw new IOException("Wrong stopwatch protocol");
        long epoch = b.getLong();
        b.getLong();
        long state = b.getLong();
        double value = b.getDouble();
        b.position(64);
        long count = b.getLong();
        if (count < 0 || count > 128) throw new IOException("Invalid lap count");
        double[] laps = new double[(int) count];
        for (int i = 0; i < count; i++) {
            laps[i] = b.getDouble();
            if (!Double.isFinite(laps[i]) || laps[i] < 0) throw new IOException("Invalid lap");
        }
        Sample sample = new Sample(epoch, state, value, laps);
        if (epoch == 0 || sample.state < 0 || sample.state >= READ || !Double.isFinite(sample.value)
                || sample.value < 0 || (sample.state == 0 && sample.value != 0)
                || (before != null && epoch != before.epoch)
                || (desired != null && !sample.same(desired)))
            throw new IOException("Unconfirmed stopwatch change");
        return sample;
    }

    private void follow(StopwatchPair pair, HostSocket socket, int side) {
        try {
            while (!stopped && active == this) {
                Sample current = exchange(socket, null, null);
                Sample next = pair.observe(side, current);
                if (next != null && !stopped && active == this) {
                    Sample reply;
                    try {
                        reply = exchange(socket, current, next);
                        pair.confirm(side, next, reply);
                    } catch (IOException | RuntimeException e) {
                        pair.unconfirmed();
                        throw e;
                    }
                    android.util.Log.i("iDroid", "Native stopwatch confirmed by "
                            + (side == 0 ? "phone" : "watch") + " state=" + reply.state);
                }
                Thread.sleep(100);
            }
        } catch (IOException | RuntimeException e) {
            android.util.Log.d("iDroid", "Native stopwatch disconnected", e);
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
        } finally {
            disconnect();
        }
    }

    private void link(StopwatchPair pair) throws IOException, InterruptedException {
        try (HostSocket p = HostSocket.connect(phone); HostSocket w = HostSocket.connect(watch)) {
            synchronized (this) {
                if (stopped) return;
                phoneLink = p;
                watchLink = w;
            }
            p.setSoTimeout(5000);
            w.setSoTimeout(5000);
            Thread worker;
            synchronized (this) {
                if (stopped) return;
                pair.beginLink();
                worker = new Thread(() -> follow(pair, p, 0), "phone-stopwatch");
                worker.start();
            }
            follow(pair, w, 1);
            worker.join();
        } finally {
            synchronized (this) {
                phoneLink = watchLink = null;
            }
        }
    }

    private void run() {
        StopwatchPair pair = new StopwatchPair();
        try {
            while (!stopped && active == this) {
                if (phone.exists() && watch.exists()) {
                    try {
                        link(pair);
                    } catch (IOException | RuntimeException ignored) {
                        // Processes may disappear or leave a socket path behind.
                        // Reconciliation waits for two fresh, live snapshots.
                    }
                }
                Thread.sleep(350);
            }
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
        }
    }
}
