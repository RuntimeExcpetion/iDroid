// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;

class AndroidFolder {
    /** What happens between fwprep's end and the root taking its place. */
    static Runnable before = () -> { };
    static void stop(Device device) { before.run(); }
}
