# SPDX-License-Identifier: GPL-3.0-or-later
"""Replay WatchCase Digital Crown tap release scheduling without Android."""

from pathlib import Path
import subprocess
import tempfile
import unittest

PANEL = Path(__file__).resolve().parents[2] / "app/src/dev/idroid/panel"

STUBS = {
    "android.os.Build": "public static class VERSION { public static final int SDK_INT = 35; }",
    "android.os.Bundle": """
        public boolean getBoolean(String k, boolean d) { return d; }
        public int getInt(String k, int d) { return d; }
        public float getFloat(String k, float d) { return d; }
        public void putBoolean(String k, boolean v) {}
        public void putInt(String k, int v) {}
        public void putFloat(String k, float v) {}
    """,
    "android.content.Context": """
        public static class DisplayMetrics { public float density = 1f; }
        public static class Resources { public DisplayMetrics getDisplayMetrics() { return new DisplayMetrics(); } }
        public Resources getResources() { return new Resources(); }
        public Object getSystemService(String s) { return null; }
    """,
    "android.graphics.Canvas": """
        public enum VertexMode { TRIANGLES }
        public int save() { return 0; }
        public void restore() {}
        public void concat(Matrix m) {}
        public void translate(float dx, float dy) {}
        public void clipPath(Path p) {}
        public void clipOutPath(Path p) {}
        public void drawRoundRect(float l, float t, float r, float b, float rx, float ry, Paint p) {}
        public void drawRoundRect(RectF r, float rx, float ry, Paint p) {}
        public void drawRect(RectF r, Paint p) {}
        public void drawPath(Path path, Paint p) {}
        public void drawColor(int c) {}
        public void drawCircle(float cx, float cy, float r, Paint p) {}
        public void drawLine(float x1, float y1, float x2, float y2, Paint p) {}
        public void drawVertices(VertexMode m, int vc, float[] v, int vo, float[] t, int to, int[] c, int co, short[] i, int io, int ic, Paint p) {}
    """,
    "android.graphics.Color": "public static int argb(int a, int r, int g, int b) { return (a<<24)|(r<<16)|(g<<8)|b; }",
    "android.graphics.Paint": """
        public static final int ANTI_ALIAS_FLAG = 1;
        public enum Style { FILL, STROKE, FILL_AND_STROKE }
        public enum Cap { ROUND, BUTT }
        public Paint() {}
        public Paint(int flags) {}
        public void setColor(int c) {}
        public void setShader(Shader s) {}
        public void setStyle(Style s) {}
        public void setStrokeWidth(float w) {}
        public void setStrokeCap(Cap c) {}
        public void setAlpha(int a) {}
        public void setTextSize(float s) {}
        public void setTextAlign(Align a) {}
        public enum Align { CENTER }
        public float measureText(String s) { return s.length() * 8f; }
    """,
    "android.graphics.Path": """
        public enum FillType { EVEN_ODD }
        public enum Direction { CW }
        public void reset() {}
        public void rewind() {}
        public void setFillType(FillType ft) {}
        public void moveTo(float x, float y) {}
        public void lineTo(float x, float y) {}
        public void close() {}
        public void addRoundRect(RectF r, float rx, float ry, Direction d) {}
        public void addRoundRect(RectF r, float[] radii, Direction d) {}
        public void addRoundRect(float l, float t, float r, float b, float rx, float ry, Direction d) {}
        public void transform(Matrix m, Path dst) {}
    """,
    "android.graphics.RectF": """
        public float left, top, right, bottom;
        public RectF() {}
        public RectF(float l, float t, float r, float b) { set(l, t, r, b); }
        public void set(float l, float t, float r, float b) { left = l; top = t; right = r; bottom = b; }
        public void setEmpty() { set(0, 0, 0, 0); }
        public boolean isEmpty() { return left >= right || top >= bottom; }
        public boolean contains(float x, float y) { return x >= left && x <= right && y >= top && y <= bottom; }
        public float width() { return right - left; }
        public float height() { return bottom - top; }
        public float centerX() { return (left + right) / 2f; }
        public float centerY() { return (top + bottom) / 2f; }
    """,
    "android.graphics.Shader": "public enum TileMode { CLAMP }",
    "android.graphics.LinearGradient": """
        public LinearGradient(float x0, float y0, float x1, float y1, int c0, int c1, TileMode m) {}
        public LinearGradient(float x0, float y0, float x1, float y1, int[] c, float[] p, TileMode m) {}
    """,
    "android.graphics.RadialGradient": """
        public RadialGradient(float cx, float cy, float r, int c0, int c1, TileMode m) {}
        public RadialGradient(float cx, float cy, float r, int[] c, float[] p, TileMode m) {}
    """,
    "android.graphics.Matrix": """
        public void reset() {}
        public void setValues(float[] v) {}
        public boolean invert(Matrix m) { return true; }
        public void mapPoints(float[] dst, int di, float[] src, int si, int count) {
            System.arraycopy(src, si, dst, di, count * 2);
        }
        public boolean postTranslate(float dx, float dy) { return true; }
        public boolean postScale(float sx, float sy) { return true; }
        public boolean preTranslate(float dx, float dy) { return true; }
        public boolean setPolyToPoly(float[] src, int si, float[] dst, int di, int pc) { return true; }
    """,
    "android.os.SystemClock": """
        public static long now = 1000L;
        public static long uptimeMillis() { return now; }
    """,
    "android.view.Choreographer": """
        public interface FrameCallback { void doFrame(long frameTimeNanos); }
        private static final Choreographer INSTANCE = new Choreographer();
        public static Choreographer getInstance() { return INSTANCE; }
        public void postFrameCallback(FrameCallback cb) {}
        public void removeFrameCallback(FrameCallback cb) {}
    """,
    "android.view.HapticFeedbackConstants": "public static final int CLOCK_TICK = 4, VIRTUAL_KEY = 1;",
    "android.view.MotionEvent": """
        public static final int ACTION_DOWN = 0, ACTION_UP = 1, ACTION_MOVE = 2, ACTION_CANCEL = 3;
        private final int action;
        private final float x, y;
        public MotionEvent(int action, float x, float y) { this.action = action; this.x = x; this.y = y; }
        public int getActionMasked() { return action; }
        public float getX() { return x; }
        public float getY() { return y; }
    """,
    "android.view.VelocityTracker": """
        public static VelocityTracker obtain() { return new VelocityTracker(); }
        public void addMovement(MotionEvent e) {}
        public void computeCurrentVelocity(int units) {}
        public float getYVelocity() { return 0f; }
        public void recycle() {}
    """,
    "android.view.ViewConfiguration": """
        public static ViewConfiguration get(android.content.Context c) { return new ViewConfiguration(); }
        public int getScaledTouchSlop() { return 8; }
    """,
    "android.view.ViewParent": "void requestDisallowInterceptTouchEvent(boolean disallow);",
    "android.view.View": """
        public static class Task {
            public final Runnable runnable;
            public final long runAt;
            Task(Runnable r, long t) { runnable = r; runAt = t; }
        }
        public final java.util.List<Task> tasks = new java.util.ArrayList<>();
        private final android.content.Context ctx;
        public int invalidations;
        public View(android.content.Context ctx) { this.ctx = ctx; }
        public android.content.Context getContext() { return ctx; }
        public android.content.Context.Resources getResources() { return ctx.getResources(); }
        public int getWidth() { return 400; }
        public int getHeight() { return 400; }
        public ViewParent getParent() { return d -> {}; }
        public void invalidate() { invalidations++; }
        public void postInvalidateOnAnimation() { invalidations++; }
        public boolean failNextPostDelayed;
        public boolean performHapticFeedback(int feedbackConstant) { return true; }
        public boolean postDelayed(Runnable r, long delayMillis) {
            if (failNextPostDelayed) {
                failNextPostDelayed = false;
                return false;
            }
            tasks.add(new Task(r, android.os.SystemClock.uptimeMillis() + delayMillis));
            return true;
        }
        public boolean removeCallbacks(Runnable r) {
            for (int i = tasks.size() - 1; i >= 0; i--) {
                if (tasks.get(i).runnable == r) {
                    tasks.remove(i);
                }
            }
            // Match Android View.removeCallbacks(), which returns true even when r was not queued.
            return true;
        }
        public void advanceTo(long time) {
            android.os.SystemClock.now = time;
            java.util.List<Runnable> due = new java.util.ArrayList<>();
            for (int i = 0; i < tasks.size(); ) {
                if (tasks.get(i).runAt <= time) due.add(tasks.remove(i).runnable);
                else i++;
            }
            for (Runnable r : due) r.run();
        }
        protected void onDetachedFromWindow() {}
        protected void onDraw(android.graphics.Canvas c) {}
        protected void onLayout(boolean changed, int l, int t, int r, int b) {}
        protected void onSizeChanged(int w, int h, int oldw, int oldh) {}
        public boolean onTouchEvent(MotionEvent e) { return false; }
    """,
    "android.animation.ValueAnimator": """
        public static ValueAnimator ofFloat(float... values) { return new ValueAnimator(); }
        public ValueAnimator setDuration(long d) { return this; }
        public void setInterpolator(Object i) {}
        public void addUpdateListener(AnimatorUpdateListener l) {}
        public Object getAnimatedValue() { return 0f; }
        public void start() {}
        public void cancel() {}
        public interface AnimatorUpdateListener { void onAnimationUpdate(ValueAnimator a); }
    """,
    "android.view.animation.DecelerateInterpolator": "public DecelerateInterpolator() {} public DecelerateInterpolator(float f) {}",
    "dev.idroid.panel.PanelLink": """
        static final int USAGE_HOME = 0x40, USAGE_POWER = 0x30;
        void key(int usage, boolean down) {}
        void wheel(float delta) {}
    """,
    "dev.idroid.panel.PanelView": """
        static final float WATCH_CORNER = 0.22f;
        void onLayout(Runnable r) {}
        void screen(android.graphics.RectF r) {}
        boolean canPose() { return true; }
        void pose(android.graphics.Matrix m, boolean back) {}
        float pixelScale() { return 1f; }
    """,
    "dev.idroid.panel.WatchActivity": """
        boolean isInPictureInPictureMode() { return false; }
    """,
    "dev.idroid.panel.WatchSettings": """
        static android.os.Bundle appearance(android.content.Context c, android.os.Bundle b) {
            return new android.os.Bundle();
        }
    """,
}

DRIVER = """package dev.idroid.panel;

import android.content.Context;
import android.graphics.Matrix;
import android.graphics.RectF;
import android.os.SystemClock;
import android.view.MotionEvent;
import java.lang.reflect.Field;
import java.util.ArrayList;
import java.util.List;

public class WatchCaseReplay {
    static final class RecordingLink extends PanelLink {
        final List<String> events = new ArrayList<>();
        @Override
        void key(int usage, boolean down) {
            events.add((down ? "D" : "U") + ":" + usage + "@" + SystemClock.uptimeMillis());
        }
    }

    static void check(boolean ok, String msg) {
        if (!ok) throw new AssertionError(msg);
    }

    static void setRect(WatchCase wc, String name, float l, float t, float r, float b) throws Exception {
        Field f = WatchCase.class.getDeclaredField(name);
        f.setAccessible(true);
        ((RectF) f.get(wc)).set(l, t, r, b);
    }

    static boolean getCrownDown(WatchCase wc) throws Exception {
        Field f = WatchCase.class.getDeclaredField("crownDown");
        f.setAccessible(true);
        return f.getBoolean(wc);
    }

    static WatchCase make(Context ctx, RecordingLink link) throws Exception {
        WatchCase wc = new WatchCase(ctx, new PanelView(), () -> link);
        setRect(wc, "crownTouch", 100, 100, 200, 200);
        setRect(wc, "buttonTouch", 100, 300, 200, 400);
        setRect(wc, "body", 0, 0, 90, 400);
        return wc;
    }

    public static void main(String[] args) throws Exception {
        Context ctx = new Context();

        // 1. Rapid double tap (30ms apart) must emit complete D, U, D, U and hold the second tap for 90ms.
        {
            RecordingLink link = new RecordingLink();
            WatchCase wc = make(ctx, link);
            SystemClock.now = 1000;
            wc.onTouchEvent(new MotionEvent(MotionEvent.ACTION_DOWN, 150, 150));
            SystemClock.now = 1010;
            wc.onTouchEvent(new MotionEvent(MotionEvent.ACTION_UP, 150, 150));

            SystemClock.now = 1030;
            wc.onTouchEvent(new MotionEvent(MotionEvent.ACTION_DOWN, 150, 150));
            SystemClock.now = 1040;
            wc.onTouchEvent(new MotionEvent(MotionEvent.ACTION_UP, 150, 150));

            check(link.events.size() == 3
                    && link.events.get(0).equals("D:64@1010")
                    && link.events.get(1).equals("U:64@1040")
                    && link.events.get(2).equals("D:64@1040"),
                    "double tap pulse broken: " + link.events);
            check(getCrownDown(wc), "crownDown should be true after second tap");

            // At 1100 (90ms after first tap, 60ms after second tap), the second tap must stay down.
            wc.advanceTo(1100);
            check(link.events.size() == 3 && getCrownDown(wc),
                    "first tap release truncated second tap: " + link.events);

            // At 1130 (90ms after second tap), release cleanly.
            wc.advanceTo(1130);
            check(link.events.size() == 4 && link.events.get(3).equals("U:64@1130"),
                    "second tap release missing: " + link.events);
            check(!getCrownDown(wc) && wc.tasks.isEmpty(), "stale state after double tap");
        }

        // 2. Detaching within 90ms cancels the delayed release and immediately releases HOME.
        {
            RecordingLink link = new RecordingLink();
            WatchCase wc = make(ctx, link);
            SystemClock.now = 2000;
            wc.onTouchEvent(new MotionEvent(MotionEvent.ACTION_DOWN, 150, 150));
            SystemClock.now = 2010;
            wc.onTouchEvent(new MotionEvent(MotionEvent.ACTION_UP, 150, 150));
            wc.onDetachedFromWindow();

            check(wc.tasks.isEmpty(), "onDetachedFromWindow left pending callbacks: " + wc.tasks.size());
            check(!getCrownDown(wc), "onDetachedFromWindow left crownDown=true");
            check(link.events.size() == 2 && link.events.get(1).equals("U:64@2010"),
                    "onDetachedFromWindow did not emit immediate UP: " + link.events);
            int inv = wc.invalidations;
            wc.advanceTo(2200);
            check(wc.invalidations == inv && link.events.size() == 2,
                    "stale callback fired after detach: " + link.events);
        }

        // 3. Single tap still presses and releases after 90ms.
        {
            RecordingLink link = new RecordingLink();
            WatchCase wc = make(ctx, link);
            SystemClock.now = 3000;
            wc.onTouchEvent(new MotionEvent(MotionEvent.ACTION_DOWN, 150, 150));
            SystemClock.now = 3010;
            wc.onTouchEvent(new MotionEvent(MotionEvent.ACTION_UP, 150, 150));
            wc.advanceTo(3099);
            check(link.events.size() == 1 && getCrownDown(wc), "single tap released early: " + link.events);
            wc.advanceTo(3100);
            check(link.events.size() == 2 && link.events.get(1).equals("U:64@3100") && !getCrownDown(wc),
                    "single tap release mismatch: " + link.events);
        }

        // 4. If postDelayed refuses to enqueue the release, release immediately instead of sticking down.
        {
            RecordingLink link = new RecordingLink();
            WatchCase wc = make(ctx, link);
            SystemClock.now = 4000;
            wc.onTouchEvent(new MotionEvent(MotionEvent.ACTION_DOWN, 150, 150));
            wc.failNextPostDelayed = true;
            SystemClock.now = 4010;
            wc.onTouchEvent(new MotionEvent(MotionEvent.ACTION_UP, 150, 150));
            check(link.events.size() == 2 && link.events.get(0).equals("D:64@4010")
                    && link.events.get(1).equals("U:64@4010") && !getCrownDown(wc),
                    "rejected postDelayed left crownDown stuck: " + link.events);
            check(wc.tasks.isEmpty(), "rejected postDelayed left queued callback");
        }

        System.out.println("WatchCaseReplay OK");
    }
}
"""


class WatchCaseCrownTest(unittest.TestCase):
    def test_crown_tap_release_lifecycle(self):
        with tempfile.TemporaryDirectory() as tmp:
            folder = Path(tmp)
            for qualified, body in STUBS.items():
                package, name = qualified.rsplit(".", 1)
                extra = " extends View" if qualified == "dev.idroid.panel.PanelView" else ""
                if qualified == "dev.idroid.panel.PanelView":
                    decl = f"package {package}; import android.view.View; public class {name}{extra} {{ public {name}() {{ super(null); }} {body}}}\n"
                elif qualified == "android.view.ViewParent":
                    decl = f"package {package}; public interface {name} {{{body}}}\n"
                elif qualified == "dev.idroid.panel.WatchActivity":
                    decl = f"package {package}; public class {name} extends android.content.Context {{{body}}}\n"
                elif qualified == "android.graphics.LinearGradient" or qualified == "android.graphics.RadialGradient":
                    decl = f"package {package}; public class {name} extends Shader {{{body}}}\n"
                else:
                    decl = f"package {package}; public class {name} {{{body}}}\n"
                (folder / (name + ".java")).write_text(decl)
            (folder / "WatchCaseReplay.java").write_text(DRIVER)
            subprocess.run(
                ["javac", "--release", "8", "-Xlint:-options", "-d", tmp,
                 *folder.glob("*.java"), PANEL / "WatchCase.java"],
                check=True,
            )
            subprocess.run(["java", "-cp", tmp, "dev.idroid.panel.WatchCaseReplay"], check=True, timeout=15)
