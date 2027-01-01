// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import java.io.BufferedReader;
import java.io.File;
import java.io.FileReader;
import java.io.IOException;

/**
 * Vendor-neutral performance tier classification for automatic iPhone display defaults
 * (rendering scale and Auto refresh cap).
 *
 * Mid- and low-tier devices default to 2× rendering and a 60 Hz Auto refresh cap so
 * framebuffers, render targets and GPU fillrate stay within memory and thermal budgets:
 * - <= 6.5 GiB usable physical RAM (6 GB phones, matching metal2vulkan/reims-vgpu)
 * - <= 720 px screen short side (720p phones, where 2× is already 1:1 native)
 * - small-floor GPU (e.g. 2-core Mali-G57 or Vulkan 1.1/1.2 fallback)
 * - mid/low-tier CPU architecture from /proc/cpuinfo ARM MIDR (no Cortex-X2+/C1-Ultra,
 *   no Qualcomm Oryon, and not a >= 4-core >= 3.1 GHz Armv9 big cluster)
 *
 * Unknown or unreadable CPU descriptions stay conservative (not downgraded) so future
 * flagship architectures are never misclassified.
 */
final class DeviceTier {
    /** Minimum advertised device RAM (GB) supported by the setup guide. */
    static final int MIN_SUPPORTED_MEMORY_GB = 6;
    /** Physical RAM threshold (6.5 GiB) matching metal2vulkan/reims-vgpu/display_out/jetsam. */
    static final long LOW_RAM_BYTES = 13L << 29;
    /** Screen short-side floor (px) at or below which 2× is already native resolution. */
    static final int LOW_SHORT_SIDE_PX = 720;
    /** Minimum peak clock (kHz) for an all-big/4+-big Armv9 cluster without a prime X-core
     *  (e.g. Dimensity 8300 at 3.35 GHz / 8400 at 3.25 GHz) to stay in the high tier. */
    static final long ARMV9_HIGH_CLOCK_KHZ = 3_100_000L;

    private static final long IMPL_ARM = 0x41;
    private static final long IMPL_HISILICON = 0x48;
    private static final long IMPL_QUALCOMM = 0x51;
    private static final long IMPL_SAMSUNG = 0x53;

    private static volatile boolean flagshipCpuCached;

    private DeviceTier() { }

    /**
     * The device's memory as sold (GB): what Android reports, rounded up to the nearest size sold,
     * or 0 if unavailable.
     */
    static int soldMemoryGb(long totalMemoryBytes) {
        if (totalMemoryBytes <= 0) return 0;
        for (int gb : new int[] {2, 3, 4, 6, 8, 10, 12, 16, 18, 20, 24})
            if (totalMemoryBytes <= ((long) gb << 30)) return gb;
        return 32;
    }

    /**
     * Whether a device with the given reported physical RAM meets the 6 GB minimum.
     * Unreadable / zero values stay allowed so a faulty sysinfo read never blocks setup.
     */
    static boolean memorySupported(long totalMemoryBytes) {
        int sold = soldMemoryGb(totalMemoryBytes);
        return sold == 0 || sold >= MIN_SUPPORTED_MEMORY_GB;
    }

    /**
     * Whether Auto display settings should prefer the lighter 2× / 60 Hz tier for a device
     * with the given physical RAM, panel short side, small-floor GPU flag, and CPU tier.
     */
    static boolean preferLightDisplay(long totalMemoryBytes, int shortSidePx,
                                      boolean smallGpu, boolean midLowCpu) {
        if (smallGpu) return true;
        if (totalMemoryBytes > 0 && totalMemoryBytes <= LOW_RAM_BYTES) return true;
        if (shortSidePx > 0 && shortSidePx <= LOW_SHORT_SIDE_PX) return true;
        return midLowCpu;
    }

    /**
     * Whether this device's CPU belongs to the mid/low tier, based on /proc/cpuinfo MIDR
     * fields and cpufreq max clock. Only a negative (flagship) finding is cached: if a
     * prime cluster is momentarily offline, a later scan can still observe it.
     */
    static boolean isMidLowCpu() {
        if (flagshipCpuCached) return false;
        String cpuinfo = readText("/proc/cpuinfo");
        if (cpuinfo == null || cpuinfo.isEmpty()) return false;
        boolean midLow = isMidLowCpu(cpuinfo, readPeakCpuFreqKhz());
        if (!midLow) flagshipCpuCached = true;
        return midLow;
    }

    /**
     * Classifies a /proc/cpuinfo snapshot plus peak CPU frequency (kHz, 0 if unknown).
     * Returns true only when every parsed core belongs to a known older/mid-low/little
     * family (or a low-clocked / < 4-core Armv9 big cluster without a flagship prime core).
     * Unreadable inputs or unrecognized future cores return false so future flagships are
     * never mistakenly downgraded.
     */
    static boolean isMidLowCpu(String cpuinfo, long peakFreqKhz) {
        if (cpuinfo == null || cpuinfo.isEmpty()) return false;
        int parsedCores = 0;
        int armv9BigCores = 0;
        boolean hasUnknownCore = false;
        long implementer = -1;
        for (String raw : cpuinfo.split("\n")) {
            String line = raw.trim();
            if (line.isEmpty() || line.startsWith("processor")) {
                implementer = -1;
            } else if (line.startsWith("CPU implementer")) {
                implementer = hexValue(line);
            } else if (implementer >= 0 && line.startsWith("CPU part")) {
                long part = hexValue(line);
                if (part < 0) continue;
                parsedCores++;
                if (isFlagshipPrime(implementer, part)) return false;
                if (isArmv9Big(implementer, part)) {
                    armv9BigCores++;
                } else if (!isKnownMidLowCore(implementer, part)) {
                    hasUnknownCore = true;
                }
            }
        }
        if (parsedCores == 0 || hasUnknownCore) return false;
        if (armv9BigCores >= 4 && (peakFreqKhz <= 0 || peakFreqKhz >= ARMV9_HIGH_CLOCK_KHZ)) return false;
        return true;
    }

    private static boolean isFlagshipPrime(long impl, long part) {
        if (impl == IMPL_ARM) {
            return part == 0xd48   // Cortex-X2
                    || part == 0xd4e   // Cortex-X3
                    || part == 0xd82   // Cortex-X4
                    || part == 0xd85   // Cortex-X925
                    || part == 0xd8c   // Arm C1-Ultra
                    || part == 0xd90;  // Arm C1-Premium
        }
        if (impl == IMPL_QUALCOMM) {
            // Qualcomm Oryon (0x001 Gen 1, 0x002 Gen 2 mobile SM8750/SM8850);
            // older Kryo 2xx-5xx use 0x800-0x805.
            return part > 0 && part < 0x100;
        }
        return false;
    }

    private static boolean isArmv9Big(long impl, long part) {
        if (impl != IMPL_ARM) return false;
        return part == 0xd4d   // Cortex-A715
                || part == 0xd81   // Cortex-A720
                || part == 0xd87   // Cortex-A725
                || part == 0xd8b;  // Arm C1-Pro
    }

    private static boolean isKnownMidLowCore(long impl, long part) {
        if (impl == IMPL_ARM) {
            // Armv8.x cores through A710/A510/X1 (<= 0xd47, plus A78C 0xd4b)
            // and Armv9 little cores (A520 0xd80, A520AE 0xd88, C1-Nano 0xd8a).
            return part <= 0xd47
                    || part == 0xd4b   // Cortex-A78C
                    || part == 0xd80   // Cortex-A520
                    || part == 0xd88   // Cortex-A520AE
                    || part == 0xd8a;  // Arm C1-Nano
        }
        if (impl == IMPL_QUALCOMM) {
            // Legacy Kryo 2xx-5xx (Gold/Silver).
            return part >= 0x800 && part <= 0x805;
        }
        if (impl == IMPL_SAMSUNG) {
            // Mongoose M1-M5 (Exynos 8890-990).
            return part >= 0x001 && part <= 0x004;
        }
        if (impl == IMPL_HISILICON) {
            // Taishan V110/V120.
            return part == 0xd01 || part == 0xd02 || part == 0xd40;
        }
        return false;
    }

    static long readPeakCpuFreqKhz() {
        File cpuRoot = new File("/sys/devices/system/cpu");
        File[] entries = cpuRoot.listFiles();
        if (entries == null) return 0;
        long max = 0;
        for (File cpu : entries) {
            String name = cpu.getName();
            if (!name.startsWith("cpu") || name.length() <= 3
                    || !Character.isDigit(name.charAt(3))) continue;
            long khz = readLong(new File(cpu, "cpufreq/cpuinfo_max_freq"));
            if (khz <= 0) khz = readLong(new File(cpu, "cpufreq/scaling_max_freq"));
            if (khz > max) max = khz;
        }
        return max;
    }

    private static String readText(String path) {
        try (BufferedReader r = new BufferedReader(new FileReader(path))) {
            StringBuilder out = new StringBuilder();
            String line;
            while ((line = r.readLine()) != null) out.append(line).append('\n');
            return out.toString();
        } catch (IOException e) {
            return null;
        }
    }

    private static long readLong(File file) {
        try (BufferedReader r = new BufferedReader(new FileReader(file))) {
            String line = r.readLine();
            return line == null ? 0 : Long.parseLong(line.trim());
        } catch (IOException | NumberFormatException e) {
            return 0;
        }
    }

    private static long hexValue(String line) {
        int colon = line.indexOf(':');
        if (colon < 0) return -1;
        String v = line.substring(colon + 1).trim();
        if (v.startsWith("0x") || v.startsWith("0X")) v = v.substring(2);
        try {
            return Long.parseLong(v, 16);
        } catch (NumberFormatException e) {
            return -1;
        }
    }
}
