// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;

import android.app.Activity;
import android.app.ActivityOptions;
import android.content.Intent;
import android.graphics.Rect;
import android.os.Bundle;

/**
 * The step between a desktop window and the one shaped for the device (DesktopWindow): an
 * activity with no window of its own, in a task of its own. MainActivity is singleTop, so opened
 * from its own window a new one is handed to that window instead (delivered to the top); opened
 * from here it is a new task at the bounds asked for.
 */
public final class DesktopReshape extends Activity {
    static final String INTENT = "dev.idroid.panel.extra.RESHAPE_INTENT",
            BOUNDS = "dev.idroid.panel.extra.RESHAPE_BOUNDS";

    @Override
    protected void onCreate(Bundle saved) {
        super.onCreate(saved);
        Intent again = getIntent().getParcelableExtra(INTENT);
        Rect bounds = getIntent().getParcelableExtra(BOUNDS);
        if (again != null && bounds != null) {
            ActivityOptions o = ActivityOptions.makeBasic().setLaunchBounds(bounds);
            if (getDisplay() != null) o.setLaunchDisplayId(getDisplay().getDisplayId());
            try {
                startActivity(again.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK | Intent.FLAG_ACTIVITY_MULTIPLE_TASK),
                        o.toBundle());
            } catch (RuntimeException e) {
                android.util.Log.w("iDroid", "desktop window not opened again", e);
            }
        }
        finishAndRemoveTask();
    }
}
