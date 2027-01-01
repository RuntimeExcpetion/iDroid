// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.graphics.RectF;
import android.os.Handler;
import android.os.Looper;
import android.os.SystemClock;
import android.view.MotionEvent;

import java.util.ArrayDeque;
import java.util.ArrayList;
import java.util.Deque;
import java.util.List;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.Executor;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicInteger;
import java.util.concurrent.atomic.AtomicReference;

/** Android ART test for MacMenuBar cancellation and stale async reply handling. */
public final class MacMenuBarTest {
    private static final RectF SCREEN = new RectF(0, 0, 1000, 2000);

    private static void check(boolean cond, String msg) {
        if (!cond) throw new AssertionError(msg);
    }

    private static MotionEvent event(long time, int action, float x, float y) {
        return MotionEvent.obtain(time, time, action, x, y, 0);
    }

    private static final class ManualExecutor implements Executor {
        final Deque<Runnable> tasks = new ArrayDeque<>();

        @Override
        public void execute(Runnable command) {
            tasks.addLast(command);
        }

        void runAll() {
            while (!tasks.isEmpty()) tasks.removeFirst().run();
        }
    }

    public static void main(String[] args) throws Exception {
        Looper.prepareMainLooper();
        Handler main = new Handler(Looper.getMainLooper());
        AtomicReference<Throwable> failure = new AtomicReference<>();

        // Scenario 1: In-flight worker blocked inside query() when cancel() runs.
        // Re-begin() must succeed immediately, and the stale worker's posted reply
        // (height=0) must be discarded instead of restoring the newer tap.
        CountDownLatch enteredFirst = new CountDownLatch(1);
        CountDownLatch releaseFirst = new CountDownLatch(1);
        CountDownLatch secondDone = new CountDownLatch(1);
        AtomicInteger callSeq1 = new AtomicInteger();
        List<Integer> direct1 = new ArrayList<>();
        List<String> pointer1 = new ArrayList<>();
        Executor async1 = cmd -> new Thread(cmd, "menubar-test-1").start();
        MacMenuBar bar1 = new MacMenuBar(16, e -> direct1.add(e.getActionMasked()), async1, () -> {
            int n = callSeq1.incrementAndGet();
            if (n == 1) {
                enteredFirst.countDown();
                try {
                    releaseFirst.await(5, TimeUnit.SECONDS);
                } catch (InterruptedException ignored) {
                }
                return 0; // Stale miss that would clobber tap 2 if unguarded.
            }
            secondDone.countDown();
            return 3000;
        });

        // Scenario 2: restore() while a query is queued allows immediate re-begin(),
        // and stale queued tasks are skipped before calling query().
        ManualExecutor exec2 = new ManualExecutor();
        List<Integer> direct2 = new ArrayList<>();
        List<String> pointer2 = new ArrayList<>();
        AtomicInteger calls2 = new AtomicInteger();
        MacMenuBar bar2 = new MacMenuBar(16, e -> direct2.add(e.getActionMasked()), exec2, () -> {
            calls2.incrementAndGet();
            return 3000;
        });

        // Scenario 3: Stale worker reply is ALREADY posted and queued on the UI thread
        // before cancel() and re-begin() run. Executing the task synchronously guarantees
        // ui.post(staleReply) lands behind this callback on the main Looper before cancel().
        List<Integer> direct3 = new ArrayList<>();
        List<String> pointer3 = new ArrayList<>();
        AtomicInteger callSeq3 = new AtomicInteger();
        ManualExecutor exec3 = new ManualExecutor();
        MacMenuBar bar3 = new MacMenuBar(16, e -> direct3.add(e.getActionMasked()), exec3, () -> {
            int n = callSeq3.incrementAndGet();
            return n == 1 ? 0 : 3000;
        });

        main.post(() -> {
            try {
                long t = SystemClock.uptimeMillis();
                // --- Scenario 1 ---
                MotionEvent d1 = event(t, MotionEvent.ACTION_DOWN, 100, 40);
                check(bar1.begin(d1, SCREEN, (ns, b, f, x, y) -> {}), "s1 first begin accepted");
                d1.recycle();
                check(enteredFirst.await(5, TimeUnit.SECONDS), "s1 first query entered");

                bar1.cancel();

                MotionEvent d2 = event(t + 10, MotionEvent.ACTION_DOWN, 200, 50);
                check(bar1.begin(d2, SCREEN,
                        (ns, b, f, x, y) -> pointer1.add(b + "@" + Math.round(x * 100) + "," + Math.round(y * 100))),
                        "s1 re-begin immediately after cancel accepted");
                d2.recycle();
                MotionEvent u2 = event(t + 20, MotionEvent.ACTION_UP, 200, 50);
                check(bar1.follow(u2), "s1 follow up on second tap accepted");
                u2.recycle();

                releaseFirst.countDown();
                check(secondDone.await(5, TimeUnit.SECONDS), "s1 second query entered");

                // --- Scenario 2 ---
                MotionEvent a1 = event(t + 30, MotionEvent.ACTION_DOWN, 120, 40);
                check(bar2.begin(a1, SCREEN, (ns, b, f, x, y) -> {}), "s2 first begin accepted");
                a1.recycle();
                bar2.restore();
                check(direct2.size() == 1 && direct2.get(0) == MotionEvent.ACTION_DOWN,
                        "s2 restore forwarded original down");

                MotionEvent a2 = event(t + 40, MotionEvent.ACTION_DOWN, 140, 40);
                check(bar2.begin(a2, SCREEN, (ns, b, f, x, y) -> {}), "s2 re-begin after restore accepted");
                a2.recycle();
                bar2.cancel();

                MotionEvent a3 = event(t + 50, MotionEvent.ACTION_DOWN, 300, 50);
                check(bar2.begin(a3, SCREEN,
                        (ns, b, f, x, y) -> pointer2.add(b + "@" + Math.round(x * 100) + "," + Math.round(y * 100))),
                        "s2 third begin accepted");
                a3.recycle();
                MotionEvent a3u = event(t + 60, MotionEvent.ACTION_UP, 300, 50);
                check(bar2.follow(a3u), "s2 third follow up accepted");
                a3u.recycle();

                exec2.runAll();

                // --- Scenario 3 ---
                MotionEvent q1 = event(t + 70, MotionEvent.ACTION_DOWN, 160, 40);
                check(bar3.begin(q1, SCREEN, (ns, b, f, x, y) -> {}), "s3 first begin accepted");
                q1.recycle();
                // Run the first worker synchronously so its stale reply (height=0) is already
                // queued on the main Looper before cancel() and the replacement tap run.
                exec3.runAll();
                bar3.cancel();

                MotionEvent q2 = event(t + 80, MotionEvent.ACTION_DOWN, 260, 50);
                check(bar3.begin(q2, SCREEN,
                        (ns, b, f, x, y) -> pointer3.add(b + "@" + Math.round(x * 100) + "," + Math.round(y * 100))),
                        "s3 re-begin with stale queued UI reply accepted");
                q2.recycle();
                MotionEvent q2u = event(t + 90, MotionEvent.ACTION_UP, 260, 50);
                check(bar3.follow(q2u), "s3 follow up on second tap accepted");
                q2u.recycle();
                exec3.runAll();
            } catch (Throwable err) {
                failure.set(err);
            }
            main.postDelayed(() -> {
                try {
                    if (failure.get() != null) throw new AssertionError(failure.get());
                    check(direct1.isEmpty(), "s1 stale reply must not restore second tap: " + direct1);
                    check(pointer1.size() == 3, "s1 expected hover/down/up for second tap, got " + pointer1);
                    check(calls2.get() == 1, "s2 only latest queued task should query, calls2=" + calls2.get());
                    check(pointer2.size() == 3, "s2 expected hover/down/up for third tap, got " + pointer2);
                    check(direct3.isEmpty(), "s3 stale queued UI reply must not restore second tap: " + direct3);
                    check(pointer3.size() == 3, "s3 expected hover/down/up for second tap, got " + pointer3);
                    System.out.println("MacMenuBarTest: ok");
                    System.out.flush();
                } catch (Throwable err) {
                    err.printStackTrace(System.err);
                    System.exit(1);
                }
                // Main looper cannot call quitSafely() on Android (quitAllowed=false).
                System.exit(0);
            }, 50);
        });
        Looper.loop();
    }
}
