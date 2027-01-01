// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.graphics.RectF;
import android.os.Handler;
import android.os.Looper;
import android.view.MotionEvent;

import java.io.DataInputStream;
import java.io.File;
import java.io.IOException;
import java.util.concurrent.Executor;
import java.util.concurrent.Executors;
import java.util.function.Consumer;
import java.util.function.IntSupplier;

/** macOS 26B131 handles direct taps in open menus, but not on their titles. */
final class MacMenuBar {
    interface Pointer {
        void send(long nanos, int buttons, int flags, float x, float y);
    }

    private static final Executor worker = Executors.newSingleThreadExecutor();
    private static final int TIMEOUT_MS = 250;
    private final Handler ui = new Handler(Looper.getMainLooper());
    private final Runnable timeout = this::restore;
    private final int slop;
    private final Consumer<MotionEvent> direct;
    private final Executor executor;
    private final IntSupplier query;
    private MotionEvent down, up;
    private Pointer link;
    private float x, y;
    private volatile int generation;
    private boolean edge, checking, visible;

    MacMenuBar(File home, int slop, Consumer<MotionEvent> direct) {
        this(slop, direct, worker, () -> height(home));
    }

    MacMenuBar(int slop, Consumer<MotionEvent> direct, Executor executor, IntSupplier query) {
        this.slop = slop;
        this.direct = direct;
        this.executor = executor;
        this.query = query;
    }

    // Only a single, short tap near the top can become a menu click. Ask
    // Aqua for the actual bounds (including HiDPI) off the input thread.
    boolean begin(MotionEvent e, RectF screen, PanelLink target) {
        return begin(e, screen, (Pointer) target::pointer);
    }

    boolean begin(MotionEvent e, RectF screen, Pointer target) {
        restore();
        if (!screen.contains(e.getX(), e.getY())) return false;
        y = (e.getY() - screen.top) / screen.height();
        if (y > 0.1f) return false;
        x = (e.getX() - screen.left) / screen.width();
        edge = e.getY() - screen.top <= slop;
        link = target;
        down = MotionEvent.obtain(e);
        ui.postDelayed(timeout, TIMEOUT_MS);
        checking = true;
        final int gen = ++generation;
        executor.execute(() -> {
            if (gen != generation) return;
            int height = query.getAsInt();
            if (gen != generation) return;
            ui.post(() -> {
                if (gen != generation || down == null) return;
                checking = false;
                visible = height > 0;
                boolean hit = visible ? y * 65535 < height : height == 0 && edge;
                if (!hit) restore();
                else if (up != null) finish();
            });
        });
        return true;
    }

    private static int height(File home) {
        try (HostSocket socket = MacInputSource.connect(home)) {
            socket.setSoTimeout(TIMEOUT_MS);
            socket.getOutputStream().write('M');
            return new DataInputStream(socket.getInputStream()).readUnsignedShort();
        } catch (IOException ignored) {
            return -1; // Not logged in yet, an older guest, or no reply.
        }
    }

    boolean follow(MotionEvent e) {
        if (down == null) return false;
        int action = e.getActionMasked();
        if (action == MotionEvent.ACTION_CANCEL ||
                (action == MotionEvent.ACTION_UP && (e.getFlags() & MotionEvent.FLAG_CANCELED) != 0)) {
            cancel();
            return true;
        }
        if (!stillTap(e)) {
            restore(); // Let the digitizer see the original down before a drag or pinch.
            return false;
        }
        if (action == MotionEvent.ACTION_UP) {
            up = MotionEvent.obtain(e);
            if (!checking) finish();
        }
        return true;
    }

    private boolean stillTap(MotionEvent e) {
        if (e.getPointerCount() != 1 || e.getEventTime() - down.getEventTime() > TIMEOUT_MS) return false;
        // A drag may cross the threshold and return within a single frame.
        int n = e.getHistorySize();
        for (int i = 0; i <= n; ++i) {
            float dx = (i == n ? e.getX() : e.getHistoricalX(i)) - down.getX();
            float dy = (i == n ? e.getY() : e.getHistoricalY(i)) - down.getY();
            if (dx * dx + dy * dy > slop * slop) return false;
        }
        return true;
    }

    private void finish() {
        // At the hidden edge only hover. Pressing there would click the
        // full-screen app underneath before the menu bar slides into view.
        long start = PanelView.timeOf(down);
        link.send(start, 0, PanelLink.POINTER_ABSOLUTE, x, visible ? y : 0f);
        if (visible) {
            link.send(start, 1, PanelLink.POINTER_ABSOLUTE, x, y);
            link.send(PanelView.timeOf(up), 0, PanelLink.POINTER_ABSOLUTE, x, y);
        }
        cancel();
    }

    void restore() {
        if (down == null) return;
        direct.accept(down);
        if (up != null) direct.accept(up);
        cancel();
    }

    void cancel() {
        if (down == null) return;
        ++generation;
        checking = false;
        ui.removeCallbacks(timeout);
        down.recycle();
        if (up != null) up.recycle();
        down = up = null;
        link = null;
    }
}
