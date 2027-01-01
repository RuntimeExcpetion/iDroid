// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;

import android.content.Context;
import android.content.res.ColorStateList;
import android.graphics.drawable.GradientDrawable;
import android.graphics.drawable.RippleDrawable;
import android.os.SystemClock;
import android.util.TypedValue;
import android.view.Gravity;
import android.widget.LinearLayout;
import android.widget.TextView;

import dev.idroid.panel.ui.Floating;

import java.util.ArrayDeque;

/**
 * Optional local key caps for visionOS. Send a complete HID stroke instead
 * of aiming and pinching at a projected key. Keep only pending key codes.
 */
final class VisionKeyboard extends LinearLayout {
    // IDKB announces a keyboard, but the guest still has to switch away
    // from its spatial keyboard. IDKL reports lock LEDs, not readiness.
    // On 24N124 the first strokes could disappear during this transition.
    private static final int ATTACH_MS = 1250, STROKE_MS = 180;
    private static final int MAX_PENDING = 24;
    private static final String[][] PAGES = {
        {"qwertyuiop", "asdfghjkl", "zxcvbnm"},
        {"1234567890", "-/:;()$&@\"", ".,?!'"},
        {"[]{}#%^*+=", "_\\|~<>\u0060", ".,?!'"}
    };
    private final TextView toggle;
    private Keyboard keyboard;
    private int generation, page;
    private boolean shift;
    private final ArrayDeque<Integer> pending = new ArrayDeque<>();
    private final Runnable deliver = this::deliverKey;
    private long nextStroke;

    VisionKeyboard(Context context, TextView toggle) {
        super(context);
        this.toggle = toggle;
        setOrientation(VERTICAL);
        setVisibility(GONE);
        setClickable(true); // gaps between keys must not send touches to the guest
        setPadding(dp(5), dp(5), dp(5), dp(5));
        setBackground(round(Floating.BAR, 16));
        setLayoutDirection(LAYOUT_DIRECTION_LTR);
    }

    private int dp(int n) {
        return Math.round(n * getResources().getDisplayMetrics().density);
    }

    private GradientDrawable round(int color, int radius) {
        GradientDrawable face = new GradientDrawable();
        face.setColor(color);
        face.setCornerRadius(dp(radius));
        return face;
    }

    @Override protected void onMeasure(int w, int h) {
        int width = MeasureSpec.getSize(w), height = MeasureSpec.getSize(h);
        // In landscape leave the button rail accessible on either side.
        int margin = width > height ? dp(108) : dp(8);
        int available = Math.max(width / 2, width - margin);
        super.onMeasure(MeasureSpec.makeMeasureSpec(Math.min(available, dp(568)), MeasureSpec.EXACTLY),
                MeasureSpec.makeMeasureSpec(Math.min(height / 2, dp(202)), MeasureSpec.EXACTLY));
    }

    boolean open(Keyboard device) {
        int ticket = ++generation;
        if (!device.openScreenKeys(() -> post(() -> {
            if (ticket == generation) close();
        }))) return false;
        keyboard = device;
        page = 0;
        shift = false;
        nextStroke = SystemClock.uptimeMillis() + ATTACH_MS;
        fill();
        setVisibility(VISIBLE);
        toggle.setTextColor(Floating.TINT);
        toggle.setContentDescription(getContext().getString(R.string.vision_hide_keys));
        return true;
    }

    boolean close() {
        if (keyboard == null) return false;
        ++generation;
        removeCallbacks(deliver);
        pending.clear();
        keyboard.closeScreenKeys();
        keyboard = null;
        setVisibility(GONE);
        toggle.setTextColor(Floating.INK);
        toggle.setContentDescription(getContext().getString(R.string.vision_keys));
        return true;
    }

    @Override protected void onDetachedFromWindow() {
        close();
        super.onDetachedFromWindow();
    }

    private void deliverKey() {
        if (keyboard == null || pending.isEmpty()) return;
        int code = pending.removeFirst();
        if (!keyboard.screenKey(MacKeyMap.charUsage(code), MacKeyMap.charShifted(code))) {
            close();
            return;
        }
        // Measure from dispatch. A late UI callback must not send the full
        // queue in one burst while the guest is still handling the first key.
        nextStroke = SystemClock.uptimeMillis() + STROKE_MS;
        if (!pending.isEmpty()) postDelayed(deliver, STROKE_MS);
    }

    private void type(int code) {
        if (keyboard == null || code == 0 || pending.size() >= MAX_PENDING) return;
        pending.addLast(code);
        if (pending.size() == 1) {
            long delay = nextStroke - SystemClock.uptimeMillis();
            if (delay > 0) postDelayed(deliver, delay);
            else deliverKey();
        }
        if (shift) {
            shift = false;
            fill();
        }
    }

    private LinearLayout row() {
        LinearLayout row = new LinearLayout(getContext());
        row.setOrientation(HORIZONTAL);
        addView(row, new LayoutParams(LayoutParams.MATCH_PARENT, 0, 1));
        return row;
    }

    private void key(LinearLayout row, String text, float weight, int color, Runnable action) {
        TextView button = new TextView(getContext());
        button.setGravity(Gravity.CENTER);
        button.setIncludeFontPadding(false);
        button.setTextColor(Floating.INK);
        button.setText(text);
        button.setAutoSizeTextTypeUniformWithConfiguration(10, 17, 1, TypedValue.COMPLEX_UNIT_DIP);
        button.setBackground(new RippleDrawable(ColorStateList.valueOf(Floating.PRESSED), round(color, 8), null));
        button.setOnClickListener(v -> action.run());
        LayoutParams lp = new LayoutParams(0, LayoutParams.MATCH_PARENT, weight);
        int gap = dp(2);
        lp.setMargins(gap, gap, gap, gap);
        row.addView(button, lp);
    }

    private void fill() {
        removeAllViews();
        final int normal = Floating.KEY, special = Floating.QUIET_KEY, accent = Floating.ACTIVE;
        for (int i = 0; i < 3; ++i) {
            LinearLayout r = row();
            if (i == 2) key(r, page == 0 ? "⇧" : page == 1 ? "#+=" : "123",
                    1.5f, shift ? accent : special, () -> {
                        if (page == 0) shift = !shift;
                        else page = 3 - page;
                        fill();
                    });
            for (char c : PAGES[page][i].toCharArray()) {
                char ch = shift ? Character.toUpperCase(c) : c;
                key(r, String.valueOf(ch), 1f, normal, () -> type(MacKeyMap.charKey(ch)));
            }
            if (i == 2) key(r, "⌫", 1.5f, special, () -> type(MacKeyMap.HID_BACKSPACE));
        }
        LinearLayout r = row();
        key(r, page == 0 ? "123" : "ABC", 1.5f, special, () -> {
            shift = false;
            page = page == 0 ? 1 : 0;
            fill();
        });
        key(r, "←", 1, normal, () -> type(MacKeyMap.HID_LEFT));
        key(r, "→", 1, normal, () -> type(MacKeyMap.HID_RIGHT));
        key(r, getContext().getString(R.string.vision_space), 3.5f, normal, () -> type(MacKeyMap.HID_SPACE));
        key(r, ".", 1, normal, () -> type(MacKeyMap.charKey('.')));
        key(r, "↵", 2, accent, () -> type(MacKeyMap.HID_RETURN));
    }
}
