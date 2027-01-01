// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.app.Application;
import android.content.Context;
import android.content.res.Resources;
import android.os.Build;

/**
 * Gives the application context the language chosen in Settings (AppLanguage), starts the
 * optional privilege backend listener without blocking startup, and goes on with a system's
 * deletion that the app was ended in.
 */
public final class IdroidApp extends Application {
    private volatile String localizedTag = "";
    private volatile Context localized;

    @Override
    public void onCreate() {
        super.onCreate();
        HostPrivilege.init(this);
        // Not in :watch, which cannot see the main process's deletions. Before Android 9 the
        // process has no name to ask for, and Settings alone goes on with it.
        if (Build.VERSION.SDK_INT >= 28 && getPackageName().equals(getProcessName()))
            SystemDeletion.resume(this);
    }

    @Override
    public Resources getResources() {
        String tag = AppLanguage.saved(this);
        if (tag.isEmpty()) return super.getResources();
        Context c = localized;
        if (c == null || !tag.equals(localizedTag)) {
            synchronized (this) {
                if (localized == null || !tag.equals(localizedTag)) {
                    localized = AppLanguage.wrap(getBaseContext(), tag);
                    localizedTag = tag;
                }
                c = localized;
            }
        }
        return c.getResources();
    }
}
