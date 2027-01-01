// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;

import android.animation.ValueAnimator;
import android.content.Context;
import android.content.SharedPreferences;
import android.graphics.Canvas;
import android.graphics.Paint;
import android.graphics.drawable.Drawable;
import android.graphics.drawable.GradientDrawable;
import android.os.Build;
import android.view.DisplayCutout;
import android.view.MotionEvent;
import android.view.View;
import android.view.ViewConfiguration;
import android.view.ViewGroup;
import android.view.WindowInsets;
import android.widget.Button;
import android.widget.FrameLayout;

import dev.idroid.panel.ui.Floating;

/**
 * Only the button takes touches. The rest of this layer lets them reach the panel. Left alone for
 * a while, it lets more of the picture below it through. Once it was tapped, and the user so knows
 * what it is, it shrinks to a bar at the edge instead, which takes the same touches but for swipes
 * from the edge: those are iOS's and Android's. The bar is as dark as the button and has a white line
 * in it, so that one of the two stands out from whatever is behind it.
 */
final class QuickButton extends FrameLayout {
    static final String ENABLED = "quick-actions-button";
    private static final String RIGHT = "quick-actions-right", HEIGHT = "quick-actions-height";
    private static final String TAPPED = "quick-actions-tapped";
    private final SharedPreferences prefs;
    private final PanelView panel;
    private final Face button;
    private final int margin, slop;
    private static final int IDLE_MS = 3000;
    private static final float IDLE_ALPHA = .5f;
    private final ValueAnimator shrinking = new ValueAnimator();
    /** How far it is on its way from the button (0) to the bar (1). */
    private float shrunk;
    private boolean right, tracking, dragging;
    /** The start of a touch of the bar, which may become a swipe, and whether it did. */
    private MotionEvent barTouch;
    private boolean swipe;
    private float height, downX, downY;
    private int startX, startY, x, y, edgeLeft, edgeRight;

    QuickButton(Context context, SharedPreferences prefs, Runnable show, PanelView panel) {
        super(context);
        this.prefs = prefs;
        this.panel = panel;
        right = prefs.getBoolean(RIGHT, true);
        height = prefs.getFloat(HEIGHT, .55f);
        margin = dp(12);
        slop = ViewConfiguration.get(context).getScaledTouchSlop();
        shrinking.setDuration(250);
        shrinking.addUpdateListener(a -> shrink((float)a.getAnimatedValue()));
        button = new Face(context);
        button.setContentDescription(context.getString(R.string.nav_title));
        button.setOnClickListener(v -> {
            prefs.edit().putBoolean(TAPPED, true).apply();
            show.run();
        });
        button.setOnLongClickListener(v -> { panel.home(); return true; });
        button.setOnTouchListener(this::touch);
        setClipToPadding(false);  // the bar is beyond where the button stays
        addView(button, dp(48), dp(48));
    }

    private int dp(int value) { return Math.round(value * getResources().getDisplayMetrics().density); }

    /** The button, or the bar at that end of it which stays in the window. */
    private final class Face extends View {
        private final GradientDrawable ground = (GradientDrawable)Floating.shape(getContext(), Floating.GROUND, 0);
        private final Drawable icon = getContext().getDrawable(R.drawable.nav_assist).mutate();
        private final Paint line = new Paint(Paint.ANTI_ALIAS_FLAG);
        private final int reach = dp(24), thick = dp(14), shorter = dp(2);

        Face(Context context) {
            super(context);
            ground.setStroke(dp(1), 0x33FFFFFF);
            icon.setTint(Floating.INK);
            line.setColor(Floating.INK);
            line.setStrokeWidth(dp(3));
            line.setStrokeCap(Paint.Cap.ROUND);
        }

        /** From its place as a button to where only {@link #reach} of it is left in the window. */
        int away() {
            return right ? QuickButton.this.getWidth() - edgeRight - reach - getLeft() : edgeLeft + reach - getRight();
        }

        @Override protected void onDraw(Canvas canvas) {
            int w = getWidth(), h = getHeight();
            // At the window's edge it is half a shape, the other half being beyond, and a whole one beside
            // a camera hole or Android's bar.
            int beyond = (right ? edgeRight : edgeLeft) > 0 ? 0 : thick;
            int barLeft = right ? reach - thick : w - reach - beyond, barRight = right ? reach + beyond : w - reach + thick;
            int l = Math.round(shrunk * barLeft), r = Math.round(w + shrunk * (barRight - w)), t = Math.round(shrunk * shorter);
            ground.setBounds(l, t, r, h - t);
            ground.setCornerRadius((r - l) / 2f);
            ground.draw(canvas);
            if (shrunk > .5f) {
                float x = right ? l + thick / 2f : r - thick / 2f, half = dp(8);
                line.setAlpha(Math.round(255 * (2 * shrunk - 1)));
                canvas.drawLine(x, h / 2f - half, x, h / 2f + half, line);
            }
            int alpha = Math.round(255 * (1 - 2 * shrunk));
            if (alpha <= 0) return;
            int iw = icon.getIntrinsicWidth(), ih = icon.getIntrinsicHeight();
            icon.setBounds((l + r - iw) / 2, (h - ih) / 2, (l + r + iw) / 2, (h + ih) / 2);
            icon.setAlpha(alpha);
            icon.draw(canvas);
        }

        @Override public CharSequence getAccessibilityClassName() { return Button.class.getName(); }
    }

    private void shrink(float to) {
        shrunk = to;
        button.setTranslationX(to * button.away());
        button.invalidate();
    }

    private void shrinkTo(float end) {
        if (shrunk == end && !shrinking.isRunning()) return;
        shrinking.cancel();
        shrinking.setFloatValues(shrunk, end);
        shrinking.start();
    }

    void attach(ViewGroup parent) {
        // 和 iPad 缩放按钮一样，第一指所在的视图接收整组手势，防止第二指抢走触摸。
        parent.setMotionEventSplittingEnabled(false);
        setMotionEventSplittingEnabled(false);
        int fill = ViewGroup.LayoutParams.MATCH_PARENT;
        parent.addView(this, fill, fill);
    }

    @SuppressWarnings("deprecation")
    @Override public WindowInsets onApplyWindowInsets(WindowInsets insets) {
        int l = insets.getStableInsetLeft(), t = insets.getStableInsetTop();
        int r = insets.getStableInsetRight(), b = insets.getStableInsetBottom();
        DisplayCutout cut = Build.VERSION.SDK_INT >= 28 ? insets.getDisplayCutout() : null;
        // The bar's edges: Android's own bars count only where they are shown.
        edgeLeft = insets.getSystemWindowInsetLeft();
        edgeRight = insets.getSystemWindowInsetRight();
        if (cut != null) {
            edgeLeft = Math.max(edgeLeft, cut.getSafeInsetLeft());
            edgeRight = Math.max(edgeRight, cut.getSafeInsetRight());
            t = Math.max(t, cut.getSafeInsetTop());
            b = Math.max(b, cut.getSafeInsetBottom());
        }
        l = Math.max(l, edgeLeft);
        r = Math.max(r, edgeRight);
        if (Build.VERSION.SDK_INT >= 29) {
            l = Math.max(l, insets.getSystemGestureInsets().left);
            r = Math.max(r, insets.getSystemGestureInsets().right);
        }
        setPadding(l + margin, t + margin, r + margin, b + margin);
        requestLayout();
        return insets;
    }

    private int travelX() { return Math.max(0, getWidth() - getPaddingLeft() - getPaddingRight() - button.getMeasuredWidth()); }
    private int travelY() { return Math.max(0, getHeight() - getPaddingTop() - getPaddingBottom() - button.getMeasuredHeight()); }

    @Override protected void onLayout(boolean changed, int l, int t, int r, int b) {
        int left = getPaddingLeft() + (dragging ? Math.min(x, travelX()) : right ? travelX() : 0);
        int top = getPaddingTop() + (dragging ? Math.min(y, travelY()) : Math.round(height * travelY()));
        button.layout(left, top, left + button.getMeasuredWidth(), top + button.getMeasuredHeight());
        shrink(shrunk);
    }

    @Override public void onVisibilityAggregated(boolean visible) {
        super.onVisibilityAggregated(visible);
        if (visible) {
            requestApplyInsets();
            used();
        } else {
            button.removeCallbacks(hold);
            button.removeCallbacks(rest);
            tracking = dragging = false;
            shrinking.cancel();
            shrink(0);
        }
    }

    private final Runnable rest = this::rest;

    private void rest() {
        if (tracking) return;  // a finger that lies still: its next event starts the wait anew
        if (prefs.getBoolean(TAPPED, false)) shrinkTo(1);
        else button.animate().alpha(IDLE_ALPHA).setDuration(400);
    }

    private void used() {
        button.animate().cancel();
        button.setAlpha(1f);
        button.removeCallbacks(rest);
        button.postDelayed(rest, IDLE_MS);
    }

    private final Runnable hold = this::holdForHome;

    private void holdForHome() {
        if (!tracking || dragging || !isShown()) return;
        tracking = false;  // consume the release, even if the finger moves after the hold
        button.performLongClick();
    }

    @Override protected void onDetachedFromWindow() {
        button.removeCallbacks(hold);
        button.removeCallbacks(rest);
        shrinking.cancel();
        super.onDetachedFromWindow();
    }

    private void toPanel(MotionEvent event) {
        int[] from = new int[2], to = new int[2];
        button.getLocationInWindow(from);
        panel.getLocationInWindow(to);
        MotionEvent copy = MotionEvent.obtain(event);
        copy.offsetLocation(from[0] - to[0], from[1] - to[1]);
        panel.dispatchTouchEvent(copy);
        copy.recycle();
    }

    private boolean touch(View v, MotionEvent event) {
        int action = event.getActionMasked();
        used();
        if (action == MotionEvent.ACTION_DOWN) {
            v.removeCallbacks(hold);
            v.postDelayed(hold, ViewConfiguration.getLongPressTimeout());
            tracking = true;
            dragging = false;
            downX = event.getRawX();
            downY = event.getRawY();
            startX = v.getLeft() - getPaddingLeft();
            startY = v.getTop() - getPaddingTop();
            if (barTouch != null) barTouch.recycle();
            barTouch = shrunk == 1 ? MotionEvent.obtain(event) : null;
            swipe = false;
            return true;
        }
        if (swipe) toPanel(event);
        if (!tracking) return true;
        if (action != MotionEvent.ACTION_MOVE) v.removeCallbacks(hold);
        if (action != MotionEvent.ACTION_MOVE && action != MotionEvent.ACTION_UP) {
            // A second finger or Android cancelling the gesture restores the last dock.
            if (barTouch != null && !dragging && action == MotionEvent.ACTION_CANCEL) {
                // Before Android 14 the panel tells by its touch from which edge a back gesture came.
                toPanel(barTouch);
                toPanel(event);
            }
            tracking = dragging = false;
            requestLayout();
            return true;
        }
        float dx = event.getRawX() - downX, dy = event.getRawY() - downY;
        if (!dragging && dx * dx + dy * dy > slop * slop) {
            v.removeCallbacks(hold);
            if (barTouch != null && Math.abs(dx) > Math.abs(dy)) {
                tracking = false;
                swipe = true;
                toPanel(barTouch);
                toPanel(event);
                return true;
            }
            dragging = true;
            shrinkTo(0);
        }
        if (action == MotionEvent.ACTION_UP) tracking = false;
        if (!dragging) {
            if (!tracking) v.performClick();
            return true;
        }
        x = Math.max(0, Math.min(travelX(), startX + Math.round(dx)));
        y = Math.max(0, Math.min(travelY(), startY + Math.round(dy)));
        if (!tracking) {
            // 只保存停靠侧和相对高度，旋转屏幕或改变分屏大小时重新定位。
            dragging = false;
            if (shrinking.isRunning()) shrinking.end();  // the way back from the side it leaves
            if (travelX() > 0) right = x >= travelX() / 2f;
            if (travelY() > 0) height = (float)y / travelY();
            prefs.edit().putBoolean(RIGHT, right).putFloat(HEIGHT, height).apply();
        }
        requestLayout();
        return true;
    }
}
