// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.content.Context;
import android.graphics.Canvas;
import android.graphics.drawable.Drawable;

/** Shows the Manet Panel icon while the guest is starting. */
final class BootAnimation {
    static final float INTRO = 0.5f;
    static final float WIDTH = 232, TOP = -116, BOTTOM = 116;

    private final Drawable mark;

    BootAnimation(Context context) {
        mark = context.getDrawable(R.drawable.ic_launcher_foreground);
        mark.setBounds(-116, -116, 116, 116);
    }

    void draw(Canvas canvas, float cx, float cy, float unit, float time) {
        canvas.save();
        canvas.translate(cx, cy);
        canvas.scale(unit, unit);
        mark.setAlpha(Math.round(255 * Math.min(1, Math.max(0, time / INTRO))));
        mark.draw(canvas);
        canvas.restore();
    }
}
