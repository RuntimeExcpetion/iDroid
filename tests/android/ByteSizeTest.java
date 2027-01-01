// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;

/** Standalone unit test for {@link ByteSize}. Run directly with {@code javac} and {@code java}. */
public final class ByteSizeTest {
    private static void check(long n, String want) {
        String got = ByteSize.bytes(n);
        if (!want.equals(got)) throw new AssertionError(n + ": want " + want + ", got " + got);
    }

    public static void main(String[] args) {
        // A value whose whole-unit reading is 1000 is given in the next unit instead.
        check(999_600_000L, "1.0 GB");
        check(999_500_000L, "1.0 GB");
        check(999_499_999L, "999 MB");
        check(999_600L, "1 MB");
        check(999_500L, "1 MB");
        check(999_499L, "999 KB");

        // Everything below those boundaries reads as it did.
        check(1_000_000_000L, "1.0 GB");
        check(12_345_678L, "12 MB");
        check(1_000_000L, "1 MB");
        check(500_000L, "500 KB");
        check(1_000L, "1 KB");
        check(0L, "0 KB");

        System.out.println("ByteSizeTest passed: no unit reads 1000, and nothing below it changed");
    }
}
