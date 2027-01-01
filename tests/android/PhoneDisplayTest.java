// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;

public final class PhoneDisplayTest {
    public static void main(String[] args) throws Exception {
        cameraHole();
        navigationBar();
        // A 1488 x 2266 panel fitted in a 2400 x 1080 view spans x = 378..2022.
        // With a portrait surface those edges must both fit inside its 1080 pixels.
        float shortAxis = PhoneDisplay.surfaceScale(2400, 1080);
        float longAxis = PhoneDisplay.surfaceScale(1080, 2400);
        if (Math.round(378 * shortAxis) != 170 || Math.round(2022 * shortAxis) != 910
                || Math.round(1080 * longAxis) != 2400 || Math.round(-200 * shortAxis) != -90)
            throw new AssertionError("rotated or zoomed surface");
        if (PhoneDisplay.surfaceScale(2400, 2400) != 1f || PhoneDisplay.surfaceScale(0, 1080) != 1f
                || PhoneDisplay.surfaceScale(1080, 0) != 1f)
            throw new AssertionError("settled or detached surface");
        java.nio.file.Path root = java.nio.file.Files.createTempDirectory("phone-scale");
        java.nio.file.Path cache = root.resolve("private/var/containers/Shared/SystemGroup/"
                + "systemgroup.com.apple.mobilegestaltcache/Library/Caches/com.apple.MobileGestalt.plist");
        try {
            java.nio.file.Files.createDirectories(cache.getParent());
            for (int from : new int[]{0, 2, 3}) for (int to : new int[]{2, 3}) {
                java.nio.file.Files.write(cache, new byte[]{1});
                if (!PhoneDisplay.refreshScale(root.toFile(), from, to)
                        || java.nio.file.Files.exists(cache) != (from == to))
                    throw new AssertionError(from + " -> " + to);
            }
        } finally {
            for (java.nio.file.Path p = cache; p.startsWith(root); p = p.getParent())
                java.nio.file.Files.deleteIfExists(p);
        }
        if (!new PhoneDisplay(-1, 0).standard()) throw new AssertionError();
        if (!new PhoneDisplay(390, 3).mode().equals("1170x2532")) throw new AssertionError();
        if (!new PhoneDisplay(390, 2).mode().equals("780x1688")) throw new AssertionError();
        // On a 20:9 panel, the fixed preset must use the firmware layout at either scale.
        PhoneDisplay fixed = new PhoneDisplay(PhoneDisplay.IPHONE_14, 3, false, 1080, 2400);
        if (fixed.requestedWidth != PhoneDisplay.IPHONE_14 || fixed.points != 390
                || fixed.effective(java.util.Collections.emptyList()) != null || !fixed.standard())
            throw new AssertionError(fixed.spec());
        PhoneDisplay saver = new PhoneDisplay(PhoneDisplay.IPHONE_14, PhoneDisplay.AUTO, true, 1080, 2400);
        if (!saver.spec().equals("780x1688@2")) throw new AssertionError(saver.spec());
        if (!fixed.effective(java.util.Arrays.asList("--phone-display", "1170x2598@3"))
                .spec().equals("1170x2598@3")) throw new AssertionError("tall override of fixed preset");
        PhoneDisplay fixedImmersive = new PhoneDisplay(PhoneDisplay.IPHONE_14, 3, false, 1224, 2992, 0, true);
        if (fixedImmersive.requestedWidth != PhoneDisplay.IPHONE_14
                || !fixedImmersive.spec().equals("1170x2532@3"))
            throw new AssertionError("iPhone 14 preset stays stock under Immersive " + fixedImmersive.spec());
        // Settings offers Immersive only where it changes the layout: above 21:9.
        if (!fixedImmersive.tall()
                || new PhoneDisplay(PhoneDisplay.AUTO, 3, false, 1080, 2520, 0, true).tall()
                || new PhoneDisplay(PhoneDisplay.AUTO, 3).tall())
            throw new AssertionError("tall panels are those above 21:9");
        PhoneDisplay tall = new PhoneDisplay(390, 3, false, 1200, 2670);
        if (!tall.spec().equals("1170x2604@3") || tall.standard()) throw new AssertionError(tall.spec());
        if (!new PhoneDisplay(390, 3, true, 1200, 2670).spec().equals(tall.spec()))
            throw new AssertionError("manual 3x in saver");
        if (!tall.effective(java.util.Arrays.asList("--phone-display", tall.spec())).spec().equals(tall.spec()))
            throw new AssertionError("tall override");
        // Option-like values and program arguments are not options.
        if (!tall.effective(java.util.Arrays.asList("--only", "--panel")).spec().equals(tall.spec()))
            throw new AssertionError("value --panel");
        if (!tall.effective(java.util.Arrays.asList("--only", "--phone-display", "/bin/example")).spec().equals(tall.spec()))
            throw new AssertionError("value --phone-display");
        if (!tall.effective(java.util.Arrays.asList("/bin/example", "--phone-display", "780x1688@2")).spec().equals(tall.spec()))
            throw new AssertionError("program argument");
        // The kernel command must not suppress the app's own --phone-display for those.
        if (PhoneDisplay.overrides(java.util.Arrays.asList("--only", "--phone-display", "/bin/example"))
                || PhoneDisplay.overrides(java.util.Arrays.asList("/bin/example", "--phone-display", "780x1688@2"))
                || PhoneDisplay.overrides(java.util.Arrays.asList("--only", "--panel")))
            throw new AssertionError("non-option --phone-display");
        if (!PhoneDisplay.overrides(java.util.Arrays.asList("--phone-display", "780x1688@2"))
                || !PhoneDisplay.overrides(java.util.Arrays.asList("--keyboard", "0", "1", "2", "3", "u", "n",
                        "--phone-display", "780x1688@2")))
            throw new AssertionError("real --phone-display");
        try {
            tall.effective(java.util.Arrays.asList("--phone-display", "780x1688@2", "--phone-display"));
            throw new AssertionError("trailing --phone-display without value");
        } catch (IllegalArgumentException expected) { }
        if (!new PhoneDisplay(390, 3, false, 1600, 2400).standard()) throw new AssertionError("tablet fallback");
        if (!new PhoneDisplay(406, 3).spec().equals("1218x2634@3")) throw new AssertionError();
        if (!new PhoneDisplay(406, 2).spec().equals("812x1756@2")) throw new AssertionError();
        if (!new PhoneDisplay(406, 3, false, 1220, 2712).spec().equals("1218x2706@3"))
            throw new AssertionError("406 pt on a tall phone");
        // A 1080 x 2340 panel (Galaxy A56 / S25): 360 pt at 3x is its own pixels, 390 pt draws more.
        PhoneDisplay a56 = new PhoneDisplay(360, 3, false, 1080, 2340);
        if (!a56.spec().equals("1080x2340@3") || !a56.nativeFit()) throw new AssertionError(a56.spec());
        PhoneDisplay a56Auto = new PhoneDisplay(PhoneDisplay.AUTO, 3, false, 1080, 2340);
        if (a56Auto.requestedWidth != PhoneDisplay.AUTO || !a56Auto.spec().equals("1080x2340@3")
                || !a56Auto.nativeFit() || a56Auto.autoFit() != PhoneDisplay.AutoFit.NATIVE)
            throw new AssertionError(a56Auto.spec());
        PhoneDisplay fhd20x9Auto = new PhoneDisplay(PhoneDisplay.AUTO, 3, false, 1080, 2400);
        if (!fhd20x9Auto.spec().equals("1080x2400@3") || !fhd20x9Auto.nativeFit()
                || fhd20x9Auto.autoFit() != PhoneDisplay.AutoFit.NATIVE)
            throw new AssertionError(fhd20x9Auto.spec());
        PhoneDisplay qhdAuto = new PhoneDisplay(PhoneDisplay.AUTO, 3, false, 1440, 3120);
        if (!qhdAuto.spec().equals("1170x2538@3") || qhdAuto.autoFit() != PhoneDisplay.AutoFit.FITS)
            throw new AssertionError(qhdAuto.spec());
        PhoneDisplay hdAuto2x = new PhoneDisplay(PhoneDisplay.AUTO, 2, false, 720, 1600);
        if (!hdAuto2x.spec().equals("720x1600@2") || !hdAuto2x.nativeFit()
                || hdAuto2x.autoFit() != PhoneDisplay.AutoFit.NATIVE)
            throw new AssertionError(hdAuto2x.spec());
        // No supported width fits 720p at 3x: preserve 3x quality, fall back to 320 pt (MIN_WIDTH).
        PhoneDisplay hdAuto3x = new PhoneDisplay(PhoneDisplay.AUTO, 3, false, 720, 1600);
        if (hdAuto3x.points != 320 || hdAuto3x.scale != 3 || !hdAuto3x.spec().equals("960x2136@3")
                || hdAuto3x.nativeFit() || hdAuto3x.autoFit() != PhoneDisplay.AutoFit.MIN_WIDTH)
            throw new AssertionError(hdAuto3x.spec());
        PhoneDisplay razrOff = new PhoneDisplay(390, 3, false, 1224, 2992);
        if (!razrOff.spec().equals("1170x2532@3"))
            throw new AssertionError("Razr toggle off " + razrOff.spec());
        PhoneDisplay razrOn = new PhoneDisplay(390, 3, false, 1224, 2992, 0, true);
        if (!razrOn.spec().equals("1170x2862@3"))
            throw new AssertionError("Razr toggle on " + razrOn.spec());
        if (!razrOn.effective(java.util.Arrays.asList("--phone-display", razrOn.spec()))
                .spec().equals(razrOn.spec()))
            throw new AssertionError("Razr override " + razrOn.spec());
        PhoneDisplay razr2x = new PhoneDisplay(390, 2, false, 1224, 2992, 0, true);
        if (!razr2x.spec().equals("780x1908@2"))
            throw new AssertionError("Razr 2x " + razr2x.spec());
        PhoneDisplay razrClamp = new PhoneDisplay(390, 3, false, 1000, 3000, 0, true);
        if (!razrClamp.spec().equals("1170x2928@3"))
            throw new AssertionError("Razr clamp " + razrClamp.spec());
        // 720 x 1760 is inside 22.5:9 and above 21:9. At 3× no supported width fits.
        PhoneDisplay narrowOn = new PhoneDisplay(PhoneDisplay.AUTO, 3, false, 720, 1760, 0, true);
        if (narrowOn.points != 320 || !narrowOn.spec().equals("960x2346@3")
                || narrowOn.autoFit() != PhoneDisplay.AutoFit.MIN_WIDTH)
            throw new AssertionError("narrow immersive " + narrowOn.spec() + " " + narrowOn.autoFit());
        PhoneDisplay narrowOff = new PhoneDisplay(PhoneDisplay.AUTO, 3, false, 720, 1760);
        if (narrowOff.points != 390 || !narrowOff.standard()
                || narrowOff.autoFit() != PhoneDisplay.AutoFit.FALLBACK)
            throw new AssertionError("narrow immersive off " + narrowOff.spec() + " " + narrowOff.autoFit());
        PhoneDisplay razrAutoOn = new PhoneDisplay(PhoneDisplay.AUTO, 3, false, 1224, 2992, 0, true);
        if (razrAutoOn.points != 390 || !razrAutoOn.spec().equals("1170x2862@3")
                || razrAutoOn.autoFit() != PhoneDisplay.AutoFit.FITS)
            throw new AssertionError("Razr Auto on " + razrAutoOn.spec());
        PhoneDisplay razrAutoOff = new PhoneDisplay(PhoneDisplay.AUTO, 3, false, 1224, 2992);
        if (!razrAutoOff.spec().equals("1170x2532@3")
                || razrAutoOff.autoFit() != PhoneDisplay.AutoFit.FALLBACK)
            throw new AssertionError("Razr Auto off " + razrAutoOff.spec());
        // Defaults are Auto for both interface size and rendering quality.
        if (PhoneDisplay.DEFAULT_WIDTH != PhoneDisplay.AUTO
                || PhoneDisplay.DEFAULT_SCALE != PhoneDisplay.AUTO)
            throw new AssertionError("defaults must be AUTO");
        // Auto width + Auto quality: 3x normally (360 pt native 1:1 on 1080p, 390 pt on QHD),
        // 2x on mid/low-tier or Battery Saver (390 pt on 1080p, 360 pt native 1:1 on 720p).
        PhoneDisplay autoBothNormal = new PhoneDisplay(PhoneDisplay.AUTO, PhoneDisplay.AUTO, false, 1080, 2340);
        if (autoBothNormal.quality != PhoneDisplay.AUTO || !autoBothNormal.spec().equals("1080x2340@3")
                || autoBothNormal.autoFit() != PhoneDisplay.AutoFit.NATIVE)
            throw new AssertionError(autoBothNormal.spec());
        PhoneDisplay autoBothSaver = new PhoneDisplay(PhoneDisplay.AUTO, PhoneDisplay.AUTO, true, 1080, 2340);
        if (autoBothSaver.quality != PhoneDisplay.AUTO || !autoBothSaver.spec().equals("780x1692@2")
                || autoBothSaver.autoFit() != PhoneDisplay.AutoFit.FITS)
            throw new AssertionError(autoBothSaver.spec());
        PhoneDisplay autoBothXaga = new PhoneDisplay(PhoneDisplay.AUTO, PhoneDisplay.AUTO, true, 1080, 2460);
        if (!autoBothXaga.spec().equals("780x1776@2")
                || autoBothXaga.autoFit() != PhoneDisplay.AutoFit.FITS)
            throw new AssertionError(autoBothXaga.spec());
        PhoneDisplay autoBoth720p = new PhoneDisplay(PhoneDisplay.AUTO, PhoneDisplay.AUTO, true, 720, 1600);
        if (!autoBoth720p.spec().equals("720x1600@2")
                || autoBoth720p.autoFit() != PhoneDisplay.AutoFit.NATIVE)
            throw new AssertionError(autoBoth720p.spec());
        PhoneDisplay autoBothQhd = new PhoneDisplay(PhoneDisplay.AUTO, PhoneDisplay.AUTO, false, 1440, 3120);
        if (!autoBothQhd.spec().equals("1170x2538@3")
                || autoBothQhd.autoFit() != PhoneDisplay.AutoFit.FITS)
            throw new AssertionError(autoBothQhd.spec());
        // Stock aspect-ratio fallback below 844/390 (e.g. 1080x2280): uses 390 pt neutral FALLBACK, not MIN_WIDTH.
        PhoneDisplay shortAspectAuto = new PhoneDisplay(PhoneDisplay.AUTO, 3, false, 1080, 2280);
        if (shortAspectAuto.points != 390 || !shortAspectAuto.standard()
                || shortAspectAuto.autoFit() != PhoneDisplay.AutoFit.FALLBACK)
            throw new AssertionError(shortAspectAuto.spec() + " " + shortAspectAuto.autoFit());
        // Tablet (1600x2400): 1170x2532 exceeds height 2400, so it is FALLBACK, not FITS.
        PhoneDisplay tabletAuto = new PhoneDisplay(PhoneDisplay.AUTO, 3, false, 1600, 2400);
        if (!tabletAuto.standard() || tabletAuto.autoFit() != PhoneDisplay.AutoFit.FALLBACK)
            throw new AssertionError(tabletAuto.spec() + " " + tabletAuto.autoFit());
        // Unknown panel dimensions (0x0): neutral FALLBACK.
        PhoneDisplay unknownAuto = new PhoneDisplay(PhoneDisplay.AUTO, 3, false, 0, 0);
        if (!unknownAuto.standard() || unknownAuto.autoFit() != PhoneDisplay.AutoFit.FALLBACK)
            throw new AssertionError(unknownAuto.spec() + " " + unknownAuto.autoFit());
        PhoneDisplay a56Stock = new PhoneDisplay(390, 3, false, 1080, 2340);
        if (!a56Stock.spec().equals("1170x2538@3") || a56Stock.nativeFit()) throw new AssertionError(a56Stock.spec());
        if (new PhoneDisplay(360, 3).nativeFit()) throw new AssertionError("no panel, no native fit");
        // ikernel refuses a --phone-display width it does not know, and iOS does not boot: these
        // are the widths kernel/identity.cpp accepts and tests/host/identitytest.cpp checks.
        if (!java.util.Arrays.equals(PhoneDisplay.WIDTHS, new int[] {320, 346, 360, 390, 406, 460, 520}))
            throw new AssertionError("PhoneDisplay.WIDTHS changed: change kernel/identity.cpp too");
        checkNativeRim();
        PhoneDisplay stock = new PhoneDisplay(390, 3);
        if (stock.effective(java.util.Collections.emptyList()) != null) throw new AssertionError();
        if (!stock.effective(java.util.Arrays.asList("--phone-display", stock.spec(),
                "--phone-display", "780x1688@2")).mode().equals("780x1688")) throw new AssertionError();
        try {
            stock.effective(java.util.Arrays.asList("--phone-display", "123x456@2"));
            throw new AssertionError();
        } catch (IllegalArgumentException expected) { }
        for (int w : PhoneDisplay.WIDTHS) {
            for (int side : new int[]{2600, 2670, 2800, 2801}) {
                PhoneDisplay other = new PhoneDisplay(w, 3, false, 1200, side);
                PhoneDisplay base = new PhoneDisplay(390, 3, false, 1200, side);
                if (!base.effective(java.util.Arrays.asList("--phone-display", other.spec())).spec().equals(other.spec()))
                    throw new AssertionError(other.spec());
                if (side > 2800 && !other.spec().equals(new PhoneDisplay(w, 3).spec()))
                    throw new AssertionError("above 21:9");
            }
            PhoneDisplay fast = new PhoneDisplay(w, 2), full = new PhoneDisplay(w, 3);
            if (fast.height * 3 != full.height * 2 || fast.width * 3 != full.width * 2
                    || full.height % 2 != 0 || full.width % 2 != 0) throw new AssertionError(w);
            for (boolean saving : new boolean[]{false, true}) {
                PhoneDisplay auto = new PhoneDisplay(w, PhoneDisplay.AUTO, saving);
                if (auto.quality != PhoneDisplay.AUTO || !auto.spec().equals((saving ? fast : full).spec()))
                    throw new AssertionError(auto.spec());
                if (!new PhoneDisplay(w, 3, saving).spec().equals(full.spec())
                        || !new PhoneDisplay(w, 2, saving).spec().equals(fast.spec()))
                    throw new AssertionError("manual");
                if (auto.effective(java.util.Arrays.asList("--panel", "1170x2532@460")) != null)
                    throw new AssertionError("explicit panel");
                PhoneDisplay forced = saving ? full : fast;
                if (!auto.effective(java.util.Arrays.asList("--phone-display", forced.spec()))
                        .spec().equals(forced.spec())) throw new AssertionError("override");
                if ((auto.effective(java.util.Collections.emptyList()) == null) != (w == 390 && !saving))
                    throw new AssertionError("standard");
            }
            for (PhoneDisplay p : new PhoneDisplay[]{fast, full})
                System.out.println(p.mode() + "@" + p.scale);
        }
    }

    private static void checkNativeRim() {
        float band = 5f / 25.4f * 500;
        // A centered 780 x 1688 frame in a 1440 x 3120 host at 500 dpi.
        if (PhoneDisplay.snapToHostRim(806, 3120, 716, 2404, band) != 806
                || PhoneDisplay.snapToHostRim(2314, 3120, 716, 2404, band) != 2314)
            throw new AssertionError("taps inside the frame keep their positions");
        if (PhoneDisplay.snapToHostRim(50, 3120, 716, 2404, band) != 716
                || PhoneDisplay.snapToHostRim(3060, 3120, 716, 2404, band) != 2404)
            throw new AssertionError("touches at the host rim reach the frame edge");
        if (PhoneDisplay.snapToHostRim(2613, 2712, 3, 2709, band) != 2613)
            throw new AssertionError("the band starts at the host edge with thin black bars");
    }

    private static void navigationBar() {
        // Pixel 10 Pro with the 63 px gesture bar visible. Rounding to even points
        // should leave less than the existing one-point fit tolerance in PanelView.
        PhoneDisplay pixel = new PhoneDisplay(390, 3, false, 1080, 2410, 63);
        if (!pixel.spec().equals("1170x2544@3")
                || Math.abs(1080f * pixel.height / pixel.width - 2347) > 1080f / 320)
            throw new AssertionError(pixel.spec());
        PhoneDisplay saving = new PhoneDisplay(390, PhoneDisplay.AUTO, true, 1080, 2410, 63);
        if (!saving.spec().equals("780x1696@2")) throw new AssertionError(saving.spec());
        for (String mode : new String[] {"1170x2610@3", "1170x2544@3", "1170x2532@3"}) {
            PhoneDisplay forced = pixel.effective(java.util.Arrays.asList("--phone-display", mode));
            if (!mode.equals(forced.spec())) throw new AssertionError(forced.spec());
        }
        // #2982 has 2329 usable pixels. The kernel requires at least the stock aspect.
        PhoneDisplay cmf = new PhoneDisplay(390, 3, false, 1080, 2392, 63);
        if (!cmf.standard()) throw new AssertionError(cmf.spec());
        if (!PhoneDisplay.navigationSeam(1080, 2329, 2329f * cmf.width / cmf.height)
                || PhoneDisplay.navigationSeam(1080, 2329, 1052)
                || PhoneDisplay.navigationSeam(1080, 2410, 1079)
                || PhoneDisplay.navigationSeam(2329, 1080, 2328))
            throw new AssertionError("navigation bar seam bounds");
        PhoneDisplay auto = new PhoneDisplay(PhoneDisplay.AUTO, 3, false, 1080, 2392, 63);
        if (auto.points != 360 || auto.autoFit() != PhoneDisplay.AutoFit.FALLBACK) throw new AssertionError(auto.spec());
        PhoneDisplay nativeArea = new PhoneDisplay(PhoneDisplay.AUTO, 3, false, 1080, 2403, 63);
        if (!nativeArea.nativeFit()) throw new AssertionError(nativeArea.spec());
        for (int height : new int[] {0, 1620, 2600}) {
            if (!new PhoneDisplay(390, 3, false, 1080, height, 100).standard())
                throw new AssertionError("non-phone aspect " + height);
        }
        // 1080 x 2800 is above 22.5:9. A 200 px bar leaves 1080 x 2600, under the ceiling,
        // so Immersive must size to that usable ratio instead of the full-panel clamp.
        PhoneDisplay above = new PhoneDisplay(390, 3, false, 1080, 2800, 200, true);
        if (!above.spec().equals("1170x2814@3"))
            throw new AssertionError("immersive nav before ceiling " + above.spec());
        if (!new PhoneDisplay(390, 3, false, 1080, 2800, 0, true).spec().equals("1170x2928@3"))
            throw new AssertionError("immersive ceiling without a bar");
        if (!new PhoneDisplay(390, 3, false, 1080, 2800, 200).standard())
            throw new AssertionError("nav ignored above 21:9 without Immersive");
    }

    private static void cameraHole() {
        // Pixel 8: a 72.5 px hole centred 65.75 px down, shown point to point and at 390 points.
        String exact = PhoneDisplay.cameraHole(1080, 2400, 3, 0, 0, 1080, 2400, 503.5f, 29.5f, 576, 102);
        String scaled = PhoneDisplay.cameraHole(1170, 2600, 3, 0, 0, 1080, 2400, 503.5f, 29.5f, 576, 102);
        if (!"21.92,24.17,24.17".equals(exact) || !"23.74,26.18,26.18".equals(scaled))
            throw new AssertionError("camera hole " + exact + " " + scaled);
        // The same hole known only as a rectangle from the edge, and one for two cameras.
        String edge = PhoneDisplay.cameraHole(1080, 2400, 3, 0, 0, 1080, 2400, 503.5f, 0, 576, 102);
        String two = PhoneDisplay.cameraHole(1080, 2400, 3, 0, 0, 1080, 2400, 420, 30, 660, 105);
        if (!"21.92,24.17,24.17".equals(edge) || !"22.50,80.00,25.00".equals(two))
            throw new AssertionError("camera hole " + edge + " " + two);
        // Turned, the panel's top edge is on the left, at the bottom, on the right.
        String left = PhoneDisplay.cameraHole(1080, 2400, 3, 0, 1, 2400, 1080, 29.5f, 504, 102, 576.5f);
        String down = PhoneDisplay.cameraHole(1080, 2400, 3, 0, 2, 1080, 2400, 504, 2298, 576.5f, 2370.5f);
        String over = PhoneDisplay.cameraHole(1080, 2400, 3, 0, 3, 2400, 1080, 2298, 503.5f, 2370.5f, 576);
        if (!exact.equals(left) || !exact.equals(down) || !exact.equals(over))
            throw new AssertionError("camera hole " + left + " " + down + " " + over);
        if (!PhoneDisplay.panel(java.util.Arrays.asList("--panel", "1080x2340"))
                || PhoneDisplay.panel(java.util.Arrays.asList("--phone-display", "1080x2340@3")))
            throw new AssertionError("the screen's size as --panel");
        // A Pixel 10 Pro whose navigation bar takes 63 px, also turned, and a phone where the
        // stock picture is as high as that area and a little narrower than the panel.
        String above = PhoneDisplay.cameraHole(1170, 2544, 3, 63, 0, 1080, 2410, 504, 30, 576, 102);
        String beside = PhoneDisplay.cameraHole(1170, 2544, 3, 63, 1, 2410, 1080, 30, 504, 102, 576);
        String narrow = PhoneDisplay.cameraHole(1170, 2532, 3, 63, 0, 1080, 2392, 504, 30, 576, 102);
        if (!"23.85,26.01,26.01".equals(above) || !above.equals(beside) || !"23.92,26.09,26.09".equals(narrow)
                || PhoneDisplay.cameraHole(1170, 2544, 3, 0, 0, 1080, 2410, 504, 30, 576, 102) != null)
            throw new AssertionError("camera hole above the bar " + above + " " + beside + " " + narrow);
        // A hole that is not in the middle: 5 px are within what the island covers, 7 and 50 not.
        if (PhoneDisplay.cameraHole(1080, 2400, 3, 0, 0, 1080, 2400, 509, 30, 581, 102) == null
                || PhoneDisplay.cameraHole(1080, 2400, 3, 0, 0, 1080, 2400, 511, 30, 583, 102) != null
                || PhoneDisplay.cameraHole(1080, 2400, 3, 0, 0, 1080, 2400, 566, 30, 614, 78) != null)
            throw new AssertionError("a camera hole beside the middle");
        // No hole, a wide notch, one in the corner, a picture that stops short of the panel, and
        // pillarboxed portrait tablets/foldables fitted by height.
        if (PhoneDisplay.cameraHole(1080, 2400, 3, 0, 0, 1080, 2400, 0, 0, 0, 0) != null
                || PhoneDisplay.cameraHole(1080, 2400, 3, 0, 0, 1080, 2400, 300, 0, 780, 90) != null
                || PhoneDisplay.cameraHole(1080, 2400, 3, 0, 0, 1080, 2400, 60, 30, 130, 100) != null
                || PhoneDisplay.cameraHole(1080, 2336, 3, 0, 0, 1080, 2400, 503.5f, 29.5f, 576, 102) != null
                || PhoneDisplay.cameraHole(1170, 2532, 3, 0, 0, 1600, 2400, 764, 30, 836, 102) != null
                || PhoneDisplay.cameraHole(1170, 2532, 3, 0, 0, 1812, 2176, 870, 30, 942, 102) != null)
            throw new AssertionError("no camera hole to line up with");
        // Exact-fit 86x86 px hole at y=12..98 on 1080x2400@3: centre (18.3333 -> 18.33) and
        // height (28.6667 -> 28.67) round in opposite directions under %.2f, so verify PhoneDisplay
        // accepts it within the guest's 0.02 pt rounding slack while 1 px higher (y=11..97) fails.
        String tightFit = PhoneDisplay.cameraHole(1080, 2400, 3, 0, 0, 1080, 2400, 497, 12, 583, 98);
        if (!"18.33,28.67,28.67".equals(tightFit))
            throw new AssertionError("exact-fit hole rejected: " + tightFit);
        String[] parts = tightFit.split(",");
        double guestLine = Double.parseDouble(parts[0]);
        double guestHeight = Double.parseDouble(parts[2]);
        if (Math.max(28.0, guestHeight + 4.0) > 2.0 * (guestLine - 2.0) + 0.02)
            throw new AssertionError("serialized exact-fit hole exceeds guest rounding slack");
        if (PhoneDisplay.cameraHole(1080, 2400, 3, 0, 0, 1080, 2400, 497, 11, 583, 97) != null)
            throw new AssertionError("hole 1 px above exact fit must be rejected");
        // Cutouts touching the top edge wider than they are deep, whose padded island
        // (max(28 pt, holeHeight + 4 pt)) exceeds 2 * (centre - 2 pt) (including a 108x108 px hole
        // starting 6 px below the top or a small hole whose 28 pt minimum hits the edge), or
        // taller than a stock Dynamic Island (36.67 pt) must stay stock (#5128).
        if (PhoneDisplay.cameraHole(1080, 2400, 3, 0, 0, 1080, 2400, 470, 0, 610, 126) != null
                || PhoneDisplay.cameraHole(1080, 2400, 3, 0, 0, 1080, 2400, 486, 6, 594, 114) != null
                || PhoneDisplay.cameraHole(1080, 2400, 3, 0, 0, 1080, 2400, 522, 24, 558, 60) != null
                || PhoneDisplay.cameraHole(1080, 2400, 3, 0, 0, 1080, 2400, 495, 12, 585, 126) != null
                || PhoneDisplay.cameraHole(1080, 2400, 3, 0, 1, 2400, 1080, 0, 470, 126, 610) != null)
            throw new AssertionError("oversized or top-pinned cutout must not override island");
        // A hole whose own outline is a window in the panel's top edge: 68 x 144 px centred in a
        // 1200 x 2608 px panel at 480 dpi, drawn as 1170 x 2544 px at 3x (Xiaomi 17 Max, #5583).
        // The camera is the middle of the window's depth, 72 px down, so the bar and the island sit
        // 23.41 pt from the top instead of at the window's bottom, 35.77 pt.
        String window = PhoneDisplay.cameraHole(1170, 2544, 3, 0, 0, 1200, 2608, 566, 0, 634, 144, true);
        if (!"23.41,22.11,22.11".equals(window))
            throw new AssertionError("a window in the top edge " + window);
        // The same shape known only as Android's bounding rectangle ends at the camera.
        String reported = PhoneDisplay.cameraHole(1170, 2544, 3, 0, 0, 1200, 2608, 566, 0, 634, 144);
        if (!"35.77,22.11,22.11".equals(reported))
            throw new AssertionError("a rectangle up to the top edge " + reported);
        // A teardrop in the edge is no rectangle, so its camera is the round end, 84 px down.
        String drop = PhoneDisplay.cameraHole(1080, 2400, 3, 0, 0, 1080, 2400, 504, 0, 576, 120);
        if (!"28.00,24.00,24.00".equals(drop))
            throw new AssertionError("a teardrop in the top edge " + drop);
        // A rectangle only a little deeper than it is wide is a drop drawn square, its camera at the
        // bottom: the realme GT7 Pro's 116 x 140 px in a 1264 x 2780 px panel (#5884), on every
        // quarter, and the Pixel 8's hole if its outline were a rectangle from the edge.
        PhoneDisplay realme = new PhoneDisplay(390, 3, false, 1264, 2780, 0);
        String square = PhoneDisplay.cameraHole(realme.width, realme.height, realme.scale, 0, 0,
                1264, 2780, 574, 0, 690, 140, true);
        if (!"25.31,35.80,35.80".equals(square)
                || !square.equals(PhoneDisplay.cameraHole(realme.width, realme.height, realme.scale, 0, 1,
                        2780, 1264, 0, 574, 140, 690, true))
                || !square.equals(PhoneDisplay.cameraHole(realme.width, realme.height, realme.scale, 0, 2,
                        1264, 2780, 574, 2640, 690, 2780, true))
                || !square.equals(PhoneDisplay.cameraHole(realme.width, realme.height, realme.scale, 0, 3,
                        2780, 1264, 2640, 574, 2780, 690, true))
                || !edge.equals(PhoneDisplay.cameraHole(1080, 2400, 3, 0, 0, 1080, 2400, 503.5f, 0, 576, 102, true)))
            throw new AssertionError("a drop drawn square " + square);
        // An outline that is a wide notch in the edge is not a window, and one whose window is too
        // deep for the island to cover stays stock.
        if (PhoneDisplay.cameraHole(1170, 2544, 3, 0, 0, 1200, 2608, 480, 0, 720, 120, true) != null
                || PhoneDisplay.cameraHole(1170, 2544, 3, 0, 0, 1200, 2608, 566, 0, 634, 300, true) != null)
            throw new AssertionError("a notch or a window too deep to line up with");
        // The window turned like the panel: the same answer on every quarter.
        if (!window.equals(PhoneDisplay.cameraHole(1170, 2544, 3, 0, 1, 2608, 1200, 0, 566, 144, 634, true))
                || !window.equals(PhoneDisplay.cameraHole(1170, 2544, 3, 0, 2, 1200, 2608, 566, 2464, 634, 2608, true))
                || !window.equals(PhoneDisplay.cameraHole(1170, 2544, 3, 0, 3, 2608, 1200, 2464, 566, 2608, 634, true)))
            throw new AssertionError("a window turned with the panel");
    }
}
