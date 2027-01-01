// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;
import android.content.Context;
import java.io.File;
enum Device {
    PHONE, WATCH;
    static Device current(Context c) { return PHONE; }
    File home(Context c) { return new File(System.getProperty("java.io.tmpdir"), "clock-test-" + name()); }
}
