// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;

import android.content.Context;
import java.io.File;

class FirmwareDownload {
    static File dir(Context c) { return new File(Kernel.home(c), "firmware"); }
    static File file(Context c, String member) { return new File(dir(c), member.substring(member.lastIndexOf('/') + 1)); }
    static boolean deleteMember(Context c, String member) { return file(c, member).delete(); }
}
