// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;

import java.util.Locale;

/**
 * A count of bytes in decimal units, as Android's own storage settings count them, in whole
 * units of the one below it: a value that would read "1000" in its unit is given in the next
 * unit instead, so the setup guide never says "1000 MB" where Android says "1.0 GB".
 *
 * <p>Kept free of Android imports so a host JVM test runs it (tests/android/ByteSizeTest.java).
 */
final class ByteSize {
    private ByteSize() { }

    static String bytes(long n) {
        // 999.5 MB rounds to "1000 MB" and 999.5 KB to "1000 KB": both are the next unit.
        if (n >= 999_500_000L) return String.format(Locale.ROOT, "%.1f GB", n / 1e9);
        if (n >= 999_500L) return String.format(Locale.ROOT, "%.0f MB", n / 1e6);
        return String.format(Locale.ROOT, "%.0f KB", n / 1e3);
    }
}
