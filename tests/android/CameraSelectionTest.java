// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import dev.idroid.panel.CameraSelection.Request;
import dev.idroid.panel.CameraSelection.Lens;
import java.util.Arrays;
import java.util.Collections;
import java.util.List;

public final class CameraSelectionTest {
    private static CameraSelection<String> scan(Request request, String... ids) {
        CameraSelection<String> cameras = new CameraSelection<>(request);
        for (String id : ids) {
            boolean front = id.startsWith("front");
            boolean wide = id.contains("wide");
            if (!cameras.needs(front, wide) || id.endsWith("unusable")) continue;
            cameras.add(id, front, wide);
            if (cameras.complete()) break;
        }
        return cameras;
    }

    public static void main(String[] args) {
        testNativeStops();
        String[] ids = {"back", "front", "wide-unusable", "back2", "wide", "wide2"};
        CameraSelection<String> inventory = scan(Request.INVENTORY, ids);
        if (!"back".equals(inventory.back) || !"front".equals(inventory.front) || !"wide".equals(inventory.wide))
            throw new AssertionError("a later logical camera must supply only the ultra wide lens");
        if (!inventory.back.equals(scan(Request.BACK, ids).selected())
                || !inventory.front.equals(scan(Request.FRONT, ids).selected())
                || !inventory.wide.equals(scan(Request.WIDE, ids).selected())
                || !inventory.wide.equals(scan(Request.PREFER_WIDE, ids).selected()))
            throw new AssertionError("live source disagrees with guest inventory");

        CameraSelection<String> logical = scan(Request.INVENTORY, "wide", "back", "front");
        if (!"wide".equals(logical.back) || !"wide".equals(logical.wide))
            throw new AssertionError("one logical camera may serve both rear lenses");
        String[] ordinary = {"front-wide", "back", "wide-unusable"};
        if (scan(Request.WIDE, ordinary).selected() != null)
            throw new AssertionError("no rear ultra wide");
        if (!"back".equals(scan(Request.PREFER_WIDE, ordinary).selected()))
            throw new AssertionError("stale preference must fall back to ordinary rear camera");

        // Zoom baseline translation: normal wide (1.0x) and ultra-wide (0.6x).
        assertClose(CameraSelection.effectiveZoomRatio(null, 1.0f, 0.6f, 20.0f), 1.0f, "wide 1x");
        assertClose(CameraSelection.effectiveZoomRatio(null, 3.0f, 0.6f, 20.0f), 3.0f, "wide 3x");
        assertClose(CameraSelection.effectiveZoomRatio(null, 25.0f, 0.6f, 20.0f), 20.0f, "wide clamp");
        assertClose(CameraSelection.effectiveZoomRatio(0.6f, 1.0f, 0.6f, 20.0f), 0.6f, "ultra-wide 1x stays 0.6x");
        assertClose(CameraSelection.effectiveZoomRatio(0.6f, 2.0f, 0.6f, 20.0f), 1.2f, "ultra-wide 2x");
        assertClose(CameraSelection.effectiveZoomRatio(0.6f, 5.0f, 0.6f, 20.0f), 3.0f, "ultra-wide 5x");
        if (CameraSelection.effectiveZoomRatio(0.6f, null, 0.6f, 20.0f) != 0.6f)
            throw new AssertionError("null guest zoom must preserve baseline");
        if (CameraSelection.effectiveZoomRatio(null, 3.0f, null, null) != null)
            throw new AssertionError("unsupported zoom range must leave ratio null");
        assertClose(CameraSelection.maxGuestZoom(null, 0.6f, 20.0f), 20.0f, "max guest zoom wide");
        assertClose(CameraSelection.maxGuestZoom(0.6f, 0.6f, 12.0f), 20.0f, "max guest zoom ultra-wide");
        assertClose(CameraSelection.maxGuestZoom(null, null, null), 1.0f, "unsupported max guest zoom");

        // 60 fps capability advertisement and AE FPS range selection.
        int[] lo60 = {15, 24, 15, 30, 15, 60};
        int[] hi60 = {15, 24, 30, 30, 60, 60};
        if (CameraSelection.advertisedMaxFrameRate(false, lo60, hi60, 16_666_666L, 0L) != 60)
            throw new AssertionError("capable device must advertise 60 fps");
        if (CameraSelection.advertisedMaxFrameRate(false, lo60, hi60, 16_666_666L, 16_666_666L) != 60)
            throw new AssertionError("fast preview with fast paired YUV still must advertise 60 fps");
        if (CameraSelection.advertisedMaxFrameRate(false, lo60, hi60, 16_666_666L, 33_333_333L) != 30)
            throw new AssertionError("fast preview paired with 30 fps YUV still must cap at 30 fps");
        if (CameraSelection.advertisedMaxFrameRate(true, lo60, hi60, 16_666_666L, 0L) != 30)
            throw new AssertionError("constrained device must stay at 30 fps");
        if (CameraSelection.advertisedMaxFrameRate(false, lo60, hi60, 33_333_333L, 0L) != 30)
            throw new AssertionError("30 fps preview sensor must advertise 30 fps");
        if (CameraSelection.advertisedMaxFrameRate(false, new int[]{15, 30}, new int[]{30, 30}, 16_666_666L, 0L) != 30)
            throw new AssertionError("no 60 fps AE range must advertise 30 fps");

        if (CameraSelection.selectFpsRangeIndex(lo60, hi60, 15, 30) != -1)
            throw new AssertionError("<= 30 fps request should use default AE range");
        if (CameraSelection.selectFpsRangeIndex(lo60, hi60, 15, 50) != -1)
            throw new AssertionError("intermediate 50 fps request must not round up to 60 fps");
        if (CameraSelection.selectFpsRangeIndex(lo60, hi60, 50, 50) != -1)
            throw new AssertionError("fixed 50 fps request must not round up to 60 fps");
        if (CameraSelection.selectFpsRangeIndex(lo60, hi60, 60, 60) != 5)
            throw new AssertionError("60/60 request should pick [60, 60]");
        if (CameraSelection.selectFpsRangeIndex(lo60, hi60, 15, 60) != 4)
            throw new AssertionError("15/60 request should pick [15, 60]");
        if (CameraSelection.selectFpsRangeIndex(lo60, hi60, 30, 60) != 4)
            throw new AssertionError("30/60 request without [30, 60] should prefer [15, 60] over fixed [60, 60]");
        if (CameraSelection.selectFpsRangeIndex(new int[]{15, 30}, new int[]{30, 30}, 60, 60) != -1)
            throw new AssertionError("camera without >30 fps range must return -1");

        // Ranges above 60 fps only ([90, 90] or [30, 120]) must not be advertised or selected as 60 fps.
        int[] lo90 = {30, 90}, hi90 = {30, 90};
        int[] lo120 = {30, 30}, hi120 = {30, 120};
        if (CameraSelection.advertisedMaxFrameRate(false, lo90, hi90, 16_666_666L, 0L) != 30)
            throw new AssertionError("90 fps only range must not advertise 60 fps");
        if (CameraSelection.selectFpsRangeIndex(lo90, hi90, 60, 60) != -1)
            throw new AssertionError("90 fps only range must not be selected for 60 fps");
        if (CameraSelection.advertisedMaxFrameRate(false, lo120, hi120, 16_666_666L, 0L) != 30)
            throw new AssertionError("120 fps only range must not advertise 60 fps");
        if (CameraSelection.selectFpsRangeIndex(lo120, hi120, 60, 60) != -1)
            throw new AssertionError("120 fps only range must not be selected for 60 fps");

        // Distinct rear camera IDs with different FPS capabilities under Prefer Ultra Wide.
        if (!"wide-30".equals(CameraSelection.rearCapabilitySource(true, "back-60", "wide-30")))
            throw new AssertionError("Prefer Ultra Wide must use wide source for Back Camera FPS capability");
        if (!"back-60".equals(CameraSelection.rearCapabilitySource(false, "back-60", "wide-30")))
            throw new AssertionError("normal rear mode must use back source for Back Camera FPS capability");
        if (!"back-60".equals(CameraSelection.rearCapabilitySource(true, "back-60", null)))
            throw new AssertionError("missing wide source must fall back to back source");
    }

    private static void testNativeStops() {
        float wide = CameraSelection.relativeField(6.06f, 9.17504f, 6.88128f);
        float tele = CameraSelection.relativeField(13.85f, 4.9152f, 6.5536f);
        assertClose(tele / wide, 3.19967f, "sensor-normalized telephoto");
        assertClose(CameraSelection.relativeField(1, 0, 1), 0, "invalid geometry");
        assertClose(CameraSelection.relativeField(Float.NaN, 1, 1), 0, "invalid focal length");
        Lens main = new Lens("main", 1.5f, 10, false, true);
        Lens longer = new Lens("tele", 3.2f, 1.72f, true, false);
        List<Lens> one = Collections.singletonList(longer);
        List<Lens> both = Arrays.asList(longer, main);
        assertClose(CameraSelection.maximum(one), 3.2f, "native maximum");
        assertClose(CameraSelection.maximum(Collections.emptyList()), 1, "single fixed lens");
        if (CameraSelection.selectLens(one, 2, null, 0) != null
                || CameraSelection.selectLens(one, 3.19f, null, 0) != null
                || CameraSelection.selectLens(one, 3.2f, null, 0) != longer
                || CameraSelection.selectLens(one, 3.19f, longer, 0) != longer
                || CameraSelection.selectLens(one, 3, longer, 0) != null
                || CameraSelection.selectLens(one, 1, longer, 0) != null
                || CameraSelection.selectLens(one, 16, null, 9) != null
                || CameraSelection.selectLens(one, Float.NaN, longer, 0) != null
                || CameraSelection.selectLens(both, 1.5f, null, 2.5f) != main
                || CameraSelection.selectLens(both, 2.9f, null, 0) != main
                || CameraSelection.selectLens(both, 3.2f, longer, 4) != main
                || CameraSelection.selectLens(both, 16, null, 0) != longer
                || CameraSelection.selectLens(both, 16, longer, 0, true) != main
                || CameraSelection.selectLens(one, 16, longer, 0, true) != null
                || CameraSelection.selectLens(Collections.emptyList(), 16, null, 0) != null)
            throw new AssertionError("native stops, hysteresis, close focus or clamping");
    }

    private static void assertClose(Float actual, float expected, String label) {
        if (actual == null || Math.abs(actual - expected) > 1e-4f)
            throw new AssertionError(label + ": expected " + expected + ", got " + actual);
    }
}
