// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

public final class DeviceTierTest {
    private static String cpuinfo(String... specs) {
        StringBuilder sb = new StringBuilder();
        int idx = 0;
        for (String spec : specs) {
            String[] parts = spec.split(":");
            int count = Integer.parseInt(parts[0]);
            String impl = parts[1];
            String part = parts[2];
            for (int i = 0; i < count; i++) {
                sb.append("processor\t: ").append(idx++).append('\n');
                sb.append("CPU implementer\t: ").append(impl).append('\n');
                sb.append("CPU architecture: 8\n");
                sb.append("CPU part\t: ").append(part).append("\n\n");
            }
        }
        return sb.toString();
    }

    private static void checkCpu(String name, String info, long khz, boolean expectMidLow) {
        boolean actual = DeviceTier.isMidLowCpu(info, khz);
        if (actual != expectMidLow) {
            throw new AssertionError(name + ": expected midLow=" + expectMidLow + " got " + actual);
        }
    }

    public static void main(String[] args) {
        // Mid/low-tier CPUs (including 2021 Cortex-X1 SD888/Tensor G1/G2 and low-clocked Armv9 mid-range).
        checkCpu("Dimensity 8100 (xaga: 4xA55 + 4xA78)",
                cpuinfo("4:0x41:0xd05", "4:0x41:0xd41"), 2_850_000L, true);
        checkCpu("Snapdragon 888 (4xA55 + 3xA78 + 1xX1)",
                cpuinfo("4:0x41:0xd05", "3:0x41:0xd41", "1:0x41:0xd44"), 2_840_000L, true);
        checkCpu("Snapdragon 870 (4xA55 + 4xA77)",
                cpuinfo("4:0x41:0xd05", "4:0x41:0xd0d"), 3_190_000L, true);
        checkCpu("Snapdragon 695 (6xA55 + 2xA78)",
                cpuinfo("6:0x41:0xd05", "2:0x41:0xd41"), 2_200_000L, true);
        checkCpu("Legacy Kryo 485 (0x51 0x804/0x805)",
                cpuinfo("4:0x51:0x805", "4:0x51:0x804"), 2_840_000L, true);
        checkCpu("Exynos 990 Mongoose-M5",
                cpuinfo("4:0x41:0xd05", "2:0x41:0xd0b", "2:0x53:0x004"), 2_730_000L, true);
        checkCpu("Dimensity 7200 (6xA510 + 2xA715 @ 2.8 GHz)",
                cpuinfo("6:0x41:0xd46", "2:0x41:0xd4d"), 2_800_000L, true);
        checkCpu("Dimensity 7200 with unreadable clock still mid/low (< 4 big cores)",
                cpuinfo("6:0x41:0xd46", "2:0x41:0xd4d"), 0L, true);
        checkCpu("Snapdragon 7 Gen 3 (4xA510 + 4xA715 @ 2.63 GHz)",
                cpuinfo("4:0x41:0xd46", "4:0x41:0xd4d"), 2_630_000L, true);
        checkCpu("Snapdragon 7s Gen 3 (4xA520 + 4xA720 @ 2.5 GHz)",
                cpuinfo("4:0x41:0xd80", "4:0x41:0xd81"), 2_500_000L, true);
        checkCpu("Exynos 1580 (4xA520 + 4xA720 @ 2.9 GHz)",
                cpuinfo("4:0x41:0xd80", "4:0x41:0xd81"), 2_900_000L, true);
        checkCpu("All C1-Nano little cores",
                cpuinfo("8:0x41:0xd8a"), 2_200_000L, true);

        // High-tier CPUs (Armv9 flagship X2+/C1-Ultra/C1-Premium, Oryon, high-clocked >=4x Armv9 big).
        checkCpu("Snapdragon 8 Gen 1 (4xA510 + 3xA710 + 1xX2)",
                cpuinfo("4:0x41:0xd46", "3:0x41:0xd47", "1:0x41:0xd48"), 3_000_000L, false);
        checkCpu("Snapdragon 8 Gen 2 (3xA510 + 4xA715 + 1xX3)",
                cpuinfo("3:0x41:0xd46", "4:0x41:0xd4d", "1:0x41:0xd4e"), 3_200_000L, false);
        checkCpu("Snapdragon 8 Gen 3 / 7+ Gen 3 (1xX4)",
                cpuinfo("3:0x41:0xd80", "4:0x41:0xd81", "1:0x41:0xd82"), 2_800_000L, false);
        checkCpu("Dimensity 9400 (1xX925 + 3xX4 + 4xA720)",
                cpuinfo("4:0x41:0xd81", "3:0x41:0xd82", "1:0x41:0xd85"), 3_620_000L, false);
        checkCpu("Arm C1-Ultra flagship",
                cpuinfo("4:0x41:0xd8b", "3:0x41:0xd90", "1:0x41:0xd8c"), 4_000_000L, false);
        checkCpu("Snapdragon 8 Elite (Qualcomm Oryon 0x51:0x002)",
                cpuinfo("6:0x51:0x002", "2:0x51:0x002"), 4_320_000L, false);
        checkCpu("Dimensity 8300 (4xA510 + 4xA715 @ 3.35 GHz)",
                cpuinfo("4:0x41:0xd46", "4:0x41:0xd4d"), 3_350_000L, false);
        checkCpu("Dimensity 8300 with unreadable clock stays conservative high-tier",
                cpuinfo("4:0x41:0xd46", "4:0x41:0xd4d"), 0L, false);
        checkCpu("Dimensity 8400 (8xA725 @ 3.25 GHz)",
                cpuinfo("8:0x41:0xd87"), 3_250_000L, false);
        checkCpu("Dimensity 8400 with unreadable clock stays conservative high-tier",
                cpuinfo("8:0x41:0xd87"), 0L, false);

        // Conservative fallbacks: unreadable / empty / unknown future core must not downgrade.
        checkCpu("empty cpuinfo", "", 0L, false);
        checkCpu("null cpuinfo", null, 0L, false);
        checkCpu("unknown future ARM part", cpuinfo("4:0x41:0xd80", "4:0x41:0xd99"), 3_500_000L, false);
        checkCpu("unknown future vendor", cpuinfo("8:0x77:0x001"), 3_000_000L, false);

        // Combined preferLightDisplay thresholds.
        long ram6g = 5_719_801_856L;
        long ram8g = 7_800_000_000L;
        if (!DeviceTier.preferLightDisplay(ram6g, 1080, false, false))
            throw new AssertionError("<= 6.5 GiB RAM prefers light display");
        if (!DeviceTier.preferLightDisplay(DeviceTier.LOW_RAM_BYTES, 1080, false, false))
            throw new AssertionError("exact 6.5 GiB boundary prefers light display");
        if (DeviceTier.preferLightDisplay(DeviceTier.LOW_RAM_BYTES + 1, 1080, false, false))
            throw new AssertionError("> 6.5 GiB flagship keeps 3x");
        if (!DeviceTier.preferLightDisplay(ram8g, 720, false, false))
            throw new AssertionError("720p panel prefers 2x");
        if (!DeviceTier.preferLightDisplay(ram8g, 1080, true, false))
            throw new AssertionError("small-floor GPU prefers light display");
        if (!DeviceTier.preferLightDisplay(ram8g, 1080, false, true))
            throw new AssertionError("8 GB mid/low CPU prefers light display");
        if (DeviceTier.preferLightDisplay(ram8g, 1080, false, false))
            throw new AssertionError("8 GB 1080p flagship keeps 3x + Auto Hz");
        if (DeviceTier.preferLightDisplay(0, 0, false, false))
            throw new AssertionError("unknown RAM/screen with flagship CPU keeps 3x");

        // Minimum supported memory (6 GB required; 4 GB and below unsupported).
        if (DeviceTier.soldMemoryGb(0) != 0 || !DeviceTier.memorySupported(0))
            throw new AssertionError("unknown memory stays conservatively allowed");
        if (DeviceTier.soldMemoryGb(-1) != 0 || !DeviceTier.memorySupported(-1))
            throw new AssertionError("negative memory stays conservatively allowed");
        if (DeviceTier.soldMemoryGb(1_900_000_000L) != 2 || DeviceTier.memorySupported(1_900_000_000L))
            throw new AssertionError("2 GB device must be unsupported");
        if (DeviceTier.soldMemoryGb(2_900_000_000L) != 3 || DeviceTier.memorySupported(2_900_000_000L))
            throw new AssertionError("3 GB device must be unsupported");
        long ram4g = 3_777_085_440L;  // Galaxy A14 5G (3.52 GiB usable)
        if (DeviceTier.soldMemoryGb(ram4g) != 4 || DeviceTier.memorySupported(ram4g))
            throw new AssertionError("4 GB device must be unsupported");
        if (DeviceTier.soldMemoryGb(4L << 30) != 4 || DeviceTier.memorySupported(4L << 30))
            throw new AssertionError("exact 4 GiB boundary must be unsupported");
        if (DeviceTier.soldMemoryGb((4L << 30) + 1) != 6 || !DeviceTier.memorySupported((4L << 30) + 1))
            throw new AssertionError("above 4 GiB rounds to 6 GB and is supported");
        if (DeviceTier.soldMemoryGb(ram6g) != 6 || !DeviceTier.memorySupported(ram6g))
            throw new AssertionError("6 GB device must be supported");
        if (DeviceTier.soldMemoryGb(ram8g) != 8 || !DeviceTier.memorySupported(ram8g))
            throw new AssertionError("8 GB device must be supported");
        if (DeviceTier.soldMemoryGb(30L << 30) != 32 || !DeviceTier.memorySupported(30L << 30))
            throw new AssertionError("32 GB device must be supported");
    }
}
