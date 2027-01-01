// SPDX-License-Identifier: GPL-3.0-or-later
package android.content;

import android.content.pm.ApplicationInfo;

import java.io.File;

public class Context {
    public final File files;
    private final ApplicationInfo info = new ApplicationInfo();

    public Context(File files, File libs) {
        this.files = files;
        info.nativeLibraryDir = libs.getPath();
    }

    public Context getApplicationContext() { return this; }
    public ApplicationInfo getApplicationInfo() { return info; }
    public ContentResolver getContentResolver() { throw new UnsupportedOperationException(); }
    public String getString(int id, Object... args) { return id + java.util.Arrays.toString(args); }
}
