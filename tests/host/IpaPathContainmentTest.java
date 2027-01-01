// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;

import java.io.File;
import java.io.IOException;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.Random;

/**
 * An IPA's entry names become files in one place, InstallJobs.payloadFile. A repacked or
 * hostile archive can name any path it likes; what it names must never land outside the
 * staging directory's Payload/, and must never throw anything but IOException.
 */
public final class IpaPathContainmentTest {
    private static int checks;

    private static void check(boolean ok, String what) {
        checks++;
        if (!ok) throw new AssertionError(what);
    }

    private static String repeat(String s, int n) {
        StringBuilder b = new StringBuilder();
        for (int i = 0; i < n; i++) b.append(s);
        return b.toString();
    }

    private static final int IGNORED = 0, REFUSED = 1, TAKEN = 2;

    /** Whether a name is not the IPA's (IGNORED), refused (REFUSED), or a file under Payload/ (TAKEN). */
    private static int kind(Path staging, Path root, String entry) {
        File file;
        try {
            file = InstallJobs.payloadFile(staging.toFile(), entry);
        } catch (IOException refused) {
            return REFUSED;
        } catch (RuntimeException | Error e) {
            throw new AssertionError("not an IOException: " + e + " for " + entry, e);
        }
        if (file == null) return IGNORED;
        // Resolved here as well: a result that only looks like it is under Payload/ is not one.
        File resolved;
        try {
            resolved = file.getCanonicalFile();
        } catch (IOException e) {
            throw new AssertionError("cannot resolve " + file + " for " + entry, e);
        }
        String path = resolved.getPath(), under = root.toFile().getPath() + File.separator;
        check(path.startsWith(under), "outside Payload/: " + entry + " -> " + path);
        return TAKEN;
    }

    /** Null where the name is refused or ignored; else the file it names, under root. */
    private static File name(Path staging, Path root, String entry) {
        try {
            return kind(staging, root, entry) == TAKEN
                    ? InstallJobs.payloadFile(staging.toFile(), entry) : null;
        } catch (IOException impossible) {
            throw new AssertionError(impossible);
        }
    }

    public static void main(String[] args) throws IOException {
        Path base = Files.createTempDirectory("ipa-path");
        try {
            run(base);
        } finally {
            // The fixture leaves a symlink out of the tree: remove it without following it.
            InstallJobs.deletePart(base.toFile());
        }
    }

    private static void run(Path base) throws IOException {
        Path staging = base.resolve("staging");
        Files.createDirectories(staging.resolve("Payload"));
        Path root = staging.resolve("Payload").toRealPath();

        // Names that walk out, in every shape a repacked archive writes them.
        String[] walking = {
                "Payload/../../escape", "Payload/./../../escape", "Payload/x/../../../escape",
                "./././Payload/../../escape", "Payload//../escape", "Payload/a/../../escape",
                "Payload/..", "Payload/.", "Payload/x/..", "Payload/x/../..",
                "Payload/C:/escape", "Payload/\\\\server\\share", "Payload/..\\..\\escape",
                "Payload/" + repeat("../", 500) + "escape", "Payload/" + repeat("a", 5000),
                "Payload/\u0000", "Payload/x\u0000y", "Payload/\uFFFD/../escape", "Payload/\u202Eevil",
        };
        for (String entry : walking) name(staging, root, entry);  // refused, or inside: never outside

        // Every name is either refused or inside: 30000 built out of the pieces a traversal needs.
        Random r = new Random(1234);
        String[] pieces = {"Payload/", "..", ".", "/", "\\", "a", "\u0000", "./", "../", "x", "%2e", "\uFFFD"};
        int inside = 0;
        for (int i = 0; i < 30000; i++) {
            StringBuilder b = new StringBuilder();
            if (r.nextInt(4) != 0) b.append("Payload/");
            for (int k = 0, n = 1 + r.nextInt(12); k < n; k++) b.append(pieces[r.nextInt(pieces.length)]);
            if (name(staging, root, b.toString()) != null) inside++;
        }
        check(inside > 0, "no name at all was accepted: the check is not looking at anything");

        // A name outside Payload/ is not the IPA's at all, and one inside is.
        check(kind(staging, root, "other/x") == IGNORED, "a name outside Payload/ is not ignored");
        check(kind(staging, root, "Payload") == IGNORED, "Payload itself is not ignored");
        check(kind(staging, root, "Payload/") == IGNORED, "Payload/ is not ignored");
        check(kind(staging, root, "Payload/../../escape") == REFUSED, "a walk out is not refused");
        check(kind(staging, root, "Payload/x/../../escape") == REFUSED, "a walk out is not refused");
        // A repacked IPA writes Payload/ as ./Payload/: the leading ./ is stripped, then checked.
        check(kind(staging, root, "./Payload/x") == TAKEN, "./Payload/ is not taken as Payload/");
        check(kind(staging, root, "./Payload/../../escape") == REFUSED, "./Payload/ walks out unseen");
        check(name(staging, root, "Payload/X.app/Info.plist") != null, "a payload file was refused");

        // The same name twice is the daemon's business, not this one's: both are the same file.
        check(name(staging, root, "Payload/X.app/a").equals(name(staging, root, "Payload/X.app/a")),
                "one name, two files");

        // A staging whose Payload is a symlink out of it: nothing under it is this IPA's.
        Path outside = base.resolve("outside");
        Files.createDirectories(outside);
        Path linked = base.resolve("linked");
        Files.createDirectories(linked);
        Files.createSymbolicLink(linked.resolve("Payload"), outside);
        for (String entry : new String[]{"Payload/x", "Payload/../x", "Payload/../../x"})
            check(name(linked, outside, entry) == null, "a symlinked Payload took " + entry);

        System.out.println("IpaPathContainmentTest: " + checks + " checks ok");
    }
}
