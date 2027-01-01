// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import java.util.Locale;

/**
 * Unit tests for {@link Locales#iosLocale(Locale)} verifying normalization of
 * legacy Java/Android ISO 639 language codes ("in" -> "id", "iw" -> "he", "ji" -> "yi")
 * alongside modern codes, scripts, regions, and empty language tags.
 */
public final class LocalesTest {
    private static int checks;
    private static int failures;

    private static void checkEq(String label, String expected, String actual) {
        checks++;
        if (!expected.equals(actual)) {
            failures++;
            System.err.println("FAIL " + label + ": expected=" + expected + " actual=" + actual);
        } else {
            System.out.println("ok " + label + ": " + actual);
        }
    }

    public static void main(String[] args) {
        // On Android 8-14 (OpenJDK 11) and JDK 8, Locale.forLanguageTag maps these
        // directly to legacy codes "in", "iw", and "ji".
        checkEq("tag id-ID", "id_ID", Locales.iosLocale(Locale.forLanguageTag("id-ID")));
        checkEq("tag he-IL", "he_IL", Locales.iosLocale(Locale.forLanguageTag("he-IL")));
        checkEq("tag yi-001", "yi_001", Locales.iosLocale(Locale.forLanguageTag("yi-001")));

        // Explicit legacy tags and constructors.
        checkEq("tag in-ID", "id_ID", Locales.iosLocale(Locale.forLanguageTag("in-ID")));
        checkEq("tag iw-IL", "he_IL", Locales.iosLocale(Locale.forLanguageTag("iw-IL")));
        checkEq("tag ji-001", "yi_001", Locales.iosLocale(Locale.forLanguageTag("ji-001")));
        checkEq("ctor he", "he", Locales.iosLocale(new Locale("he")));
        checkEq("ctor yi", "yi", Locales.iosLocale(new Locale("yi")));
        checkEq("ctor id", "id", Locales.iosLocale(new Locale("id")));

        // Script, region, and empty-language fallbacks remain unchanged.
        checkEq("zh-Hans-CN", "zh-Hans_CN", Locales.iosLocale(Locale.forLanguageTag("zh-Hans-CN")));
        checkEq("en-US", "en_US", Locales.iosLocale(Locale.forLanguageTag("en-US")));
        checkEq("empty locale", "en", Locales.iosLocale(Locale.ROOT));

        if (failures != 0) {
            System.err.println("LocalesTest FAILED: " + failures + "/" + checks);
            System.exit(1);
        }
        System.out.println("LocalesTest: " + checks + "/" + checks + " checks passed");
    }
}
