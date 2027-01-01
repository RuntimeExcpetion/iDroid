// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.content.Context;
import android.os.Handler;
import android.os.Looper;
import android.widget.Toast;

/**
 * The second half of a system's deletion: the files that Kernel.deleteSystem moved aside go in the
 * background, some gigabytes of them, also where the app was ended in it.
 */
final class SystemDeletion {
    /** Whether a system is being deleted, on the main thread. */
    static boolean running;

    private SystemDeletion() { }

    /** Frees what a deletion the app was ended in left. In the main process, whose `running` it reads. */
    static void resume(Context c) {
        if (!running && Kernel.trash(c).exists()) finish(c.getApplicationContext(), null);
    }

    /** Frees what was moved aside, and says how much when it is done, or `failed`, if not null, instead. */
    static void finish(Context app, String failed) {
        running = true;
        final Handler main = new Handler(Looper.getMainLooper());
        new Thread(() -> {
            long before = Setup.freeStorage(app);
            boolean gone = Kernel.finishDeleting(app);
            long freed = Math.max(0, Setup.freeStorage(app) - before);
            main.post(() -> {
                running = false;
                String said = failed != null ? failed
                        : gone ? app.getString(R.string.settings_delete_system_done, Setup.bytes(freed))
                        : app.getString(R.string.settings_delete_system_failed);
                Toast.makeText(app, said, Toast.LENGTH_LONG).show();
            });
        }, "delete system files").start();
    }
}
