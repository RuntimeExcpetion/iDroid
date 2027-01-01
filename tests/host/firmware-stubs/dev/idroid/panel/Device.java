// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;

enum Device {
    PHONE, PAD;
    static Device current = PHONE;
    final String model = "iPhone14,7";
    final String[] members = {"Firmware/all_flash/tree.im4p", "app.dmg", "os.dmg.aea", "system.dmg.aea"};
    final long[] installWeights = {1, 1, 1, 1, 1};

    static Device current(android.content.Context c) { return current; }
    java.io.File home(android.content.Context c) { return this == PHONE ? c.files : new java.io.File(c.files, "ipad"); }
    String deviceTree() { return "tree.im4p"; }
}
