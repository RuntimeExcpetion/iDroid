// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.OutputStream;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.LinkOption;
import java.nio.file.Path;
import java.nio.file.Paths;
import java.util.Comparator;
import java.util.HashMap;
import java.util.Map;
import java.io.ByteArrayInputStream;
import java.io.FilterInputStream;
import java.security.MessageDigest;
import java.util.Arrays;
import java.util.List;
import java.util.Locale;
import java.util.concurrent.atomic.AtomicBoolean;

public final class PackageBootstrapTest {
    private static void check(boolean ok, String msg) {
        if (!ok) throw new AssertionError(msg);
    }

    private static void writeOctal(byte[] hdr, int off, int len, long val) {
        String oct = Long.toOctalString(val);
        int pad = len - 1 - oct.length();
        for (int i = 0; i < pad; i++) hdr[off + i] = '0';
        for (int i = 0; i < oct.length(); i++) hdr[off + pad + i] = (byte) oct.charAt(i);
        hdr[off + len - 1] = 0;
    }

    private static void writeTarEntry(OutputStream out, String name, int mode, byte type,
                                      String link, byte[] data) throws IOException {
        byte[] hdr = new byte[512];
        byte[] nb = name.getBytes(StandardCharsets.UTF_8);
        System.arraycopy(nb, 0, hdr, 0, Math.min(nb.length, 100));
        writeOctal(hdr, 100, 8, mode);
        writeOctal(hdr, 108, 8, 0);
        writeOctal(hdr, 116, 8, 0);
        writeOctal(hdr, 124, 12, data == null ? 0 : data.length);
        writeOctal(hdr, 136, 12, 1700000000L);
        for (int i = 148; i < 156; i++) hdr[i] = ' ';
        hdr[156] = type;
        if (link != null) {
            byte[] lb = link.getBytes(StandardCharsets.UTF_8);
            System.arraycopy(lb, 0, hdr, 157, Math.min(lb.length, 100));
        }
        System.arraycopy("ustar\0".getBytes(StandardCharsets.US_ASCII), 0, hdr, 257, 6);
        System.arraycopy("00".getBytes(StandardCharsets.US_ASCII), 0, hdr, 263, 2);
        long sum = 0;
        for (byte b : hdr) sum += (b & 0xff);
        writeOctal(hdr, 148, 7, sum);
        hdr[155] = ' ';
        out.write(hdr);
        if (data != null && data.length > 0) {
            out.write(data);
            int pad = (512 - (data.length % 512)) % 512;
            if (pad > 0) out.write(new byte[pad]);
        }
    }

    private static byte[] pax(String field) {
        String suffix = " " + field + "\n";
        int n = suffix.getBytes(StandardCharsets.UTF_8).length;
        int size = n + 1;
        while (size != n + Integer.toString(size).length()) size = n + Integer.toString(size).length();
        return (size + suffix).getBytes(StandardCharsets.UTF_8);
    }

    private static final String LONG = "资源/" + String.join("", java.util.Collections.nCopies(40, "abc"));

    private static byte[] buildSampleTar(String markerPayload) throws IOException {
        ByteArrayOutputStream raw = new ByteArrayOutputStream();
        try (OutputStream gz = raw) {
            writeTarEntry(gz, "bin/sh", 0755, (byte) '0', null, "#!/bin/sh\n".getBytes(StandardCharsets.UTF_8));
            writeTarEntry(gz, "etc/readonly.conf", 0440, (byte) '0', null, "cfg=1\n".getBytes(StandardCharsets.UTF_8));
            writeTarEntry(gz, "etc/apt/sources.list.d/added.sources", 0644, (byte) '0', null,
                    "Types: deb\nURIs: https://repo.chariz.com/\n".getBytes(StandardCharsets.UTF_8));
            writeTarEntry(gz, "usr/bin/bundled-tool", 0755, (byte) '0', null,
                    markerPayload.getBytes(StandardCharsets.UTF_8));
            // Deliberately lack trailing blank line before virtual package append to test repair.
            writeTarEntry(gz, "Library/dpkg/status", 0644, (byte) '0', null,
                    ("Package: launchctl\nStatus: install ok installed\nVersion: 1.0\n"
                     + "Package: dpkg\nStatus: install ok installed\nVersion: 1.22.0")
                            .getBytes(StandardCharsets.UTF_8));
            writeTarEntry(gz, "Applications/irisin.app/irisin", 0755, (byte) '0', null,
                    "irisin-main".getBytes(StandardCharsets.UTF_8));
            writeTarEntry(gz, "../escape.txt", 0644, (byte) '0', null,
                    "bad".getBytes(StandardCharsets.UTF_8));
            writeTarEntry(gz, "Pax", 0644, (byte) 'x', null, pax("path=" + LONG));
            writeTarEntry(gz, "short", 0644, (byte) '0', null, new byte[]{1});
            writeTarEntry(gz, "Pax", 0644, (byte) 'x', null, pax("linkpath=" + LONG));
            writeTarEntry(gz, "alias", 0777, (byte) '2', "short", null);
            gz.write(new byte[1024]);
        }
        return raw.toByteArray();
    }

    private static PackageBootstrap.Archive archive(byte[] tar) {
        return () -> new ByteArrayInputStream(tar);
    }

    private static String sha256(byte[] data) throws Exception {
        StringBuilder hex = new StringBuilder();
        for (byte b : MessageDigest.getInstance("SHA-256").digest(data)) hex.append(String.format("%02x", b & 0xff));
        return hex.toString();
    }

    /** The downloads are kept only as the files fwprep names, and are whole before `ready`. */
    private static void download(Path tmp) throws Exception {
        byte[] a = "bootstrap".getBytes(StandardCharsets.UTF_8), b = "package".getBytes(StandardCharsets.UTF_8);
        List<PackageDownload.Item> items = PackageDownload.parse(
                "a.tar.zst\t" + a.length + "\t" + sha256(a).toUpperCase(Locale.ROOT) + "\thttps://one.invalid/a\n"
                + "b.deb\t" + b.length + "\t" + sha256(b) + "\thttps://two.invalid/b\n");
        check(items.size() == 2 && items.get(1).url.equals("https://two.invalid/b"), "listing parsed");
        String notHex = String.join("", java.util.Collections.nCopies(64, "z"));
        for (String bad : new String[] {"", "x\t1\t" + sha256(a) + "\thttp://plain.invalid/x\n",
                "../x\t1\t" + sha256(a) + "\thttps://one.invalid/x\n", "x\tmany\t" + sha256(a) + "\thttps://one.invalid/x\n",
                "x\t-1\t" + sha256(a) + "\thttps://one.invalid/x\n", "\t1\t" + sha256(a) + "\thttps://one.invalid/x\n",
                "x\t1\t" + notHex + "\thttps://one.invalid/x\n"}) {
            try {
                PackageDownload.parse(bad);
                throw new AssertionError("accepted listing: " + bad);
            } catch (IOException expected) { }
        }

        File dir = PackageDownload.dir(tmp.toFile());
        AtomicBoolean cancelled = new AtomicBoolean();
        long[] last = new long[2];
        PackageDownload.Progress progress = (done, total) -> { last[0] = done; last[1] = total; };
        check(PackageDownload.archive(new File("fwprep"), dir) == null, "no archive before a download");

        // Another file under the same URL is not kept, and nothing is ready.
        try {
            PackageDownload.fetch(items, dir, url -> new ByteArrayInputStream(
                    url.endsWith("/a") ? a : "PACKAGE".getBytes(StandardCharsets.UTF_8)), progress, cancelled);
            throw new AssertionError("changed package accepted");
        } catch (IOException expected) { }
        check(new File(dir, "a.tar.zst").isFile(), "checked file kept");
        check(!new File(dir, "b.deb").exists() && !new File(dir, "b.deb.part").exists(), "changed package discarded");
        check(!PackageDownload.ready(dir), "not ready after a failed check");
        for (byte[] wrongSize : new byte[][] {"pack".getBytes(StandardCharsets.UTF_8), "package+".getBytes(StandardCharsets.UTF_8)}) {
            try {
                PackageDownload.fetch(items, dir, url -> new ByteArrayInputStream(url.endsWith("/a") ? a : wrongSize),
                        progress, cancelled);
                throw new AssertionError("wrong size accepted");
            } catch (IOException expected) { }
        }

        // What is already there and checked is not fetched again.
        int[] opened = {0};
        PackageDownload.fetch(items, dir, url -> {
            opened[0]++;
            check(url.endsWith("/b"), "only the missing file is fetched");
            return new ByteArrayInputStream(b);
        }, progress, cancelled);
        check(opened[0] == 1 && PackageDownload.ready(dir), "ready after both are checked");
        check(last[0] == a.length + b.length && last[1] == last[0], "progress reaches the total");
        check(Arrays.equals(b, PackageBootstrap.readAll(new File(dir, "b.deb"))), "package stored");

        // Downloads fwprep refused are fetched again from Settings, only the file that is wrong.
        Files.write(new File(dir, "b.deb").toPath(), "changed".getBytes(StandardCharsets.UTF_8));
        PackageDownload.reject(dir);
        check(!PackageDownload.ready(dir) && PackageDownload.archive(new File("fwprep"), dir) == null,
                "rejected downloads are not ready");
        opened[0] = 0;
        PackageDownload.fetch(items, dir, url -> {
            opened[0]++;
            check(url.endsWith("/b"), "only the changed file is fetched again");
            return new ByteArrayInputStream(b);
        }, progress, cancelled);
        check(opened[0] == 1 && PackageDownload.ready(dir), "ready again after the retry");
        check(Arrays.equals(b, PackageBootstrap.readAll(new File(dir, "b.deb"))), "changed package replaced");

        cancelled.set(true);
        check(new File(dir, "b.deb").delete(), "remove package");
        try {
            PackageDownload.fetch(items, dir, url -> new ByteArrayInputStream(b), progress, cancelled);
            throw new AssertionError("cancelled download completed");
        } catch (java.io.InterruptedIOException expected) { }
        check(!PackageDownload.ready(dir), "not ready after a cancelled download");
        PackageDownload.clear(dir);
        check(!dir.exists(), "downloads removed");
    }

    private static void deleteTree(Path root) throws IOException {
        if (!Files.exists(root, LinkOption.NOFOLLOW_LINKS)) return;
        Files.walk(root).sorted(Comparator.reverseOrder()).forEach(p -> {
            try { Files.deleteIfExists(p); } catch (IOException ignored) { }
        });
    }

    public static void main(String[] args) throws Exception {
        Path tmp = Files.createTempDirectory("package-bootstrap-test");
        try {
            // A header cut short is not a zero-filled terminator.
            try {
                PackageBootstrap.extractTar(new ByteArrayInputStream(new byte[100]),
                        tmp.resolve("truncated-tar").toFile(), PackageBootstrap::setPosixMode);
                throw new AssertionError("truncated tar header accepted");
            } catch (java.io.EOFException expected) { }
            // An unresolved hard-link source doesn't prevent the next regular file from unpacking.
            Path hardLinkRoot = Files.createDirectory(tmp.resolve("hard-link-root"));
            Files.createSymbolicLink(hardLinkRoot.resolve("source"), hardLinkRoot.resolve("missing"));
            Path existing = Files.write(hardLinkRoot.resolve("alias"), new byte[]{7});
            ByteArrayOutputStream hardLinkTar = new ByteArrayOutputStream();
            writeTarEntry(hardLinkTar, "alias", 0644, (byte) '1', "source", null);
            writeTarEntry(hardLinkTar, "later", 0644, (byte) '0', null, new byte[]{9});
            hardLinkTar.write(new byte[1024]);
            PackageBootstrap.extractTar(new ByteArrayInputStream(hardLinkTar.toByteArray()),
                    hardLinkRoot.toFile(), PackageBootstrap::setPosixMode);
            check(Arrays.equals(Files.readAllBytes(existing), new byte[]{7}), "unresolved link preserves destination");
            check(Arrays.equals(Files.readAllBytes(hardLinkRoot.resolve("later")), new byte[]{9}),
                    "later regular file extracted");

            // Symlink at .new temp path must not redirect writes outside destRoot.
            Path outsideFile = Files.write(tmp.resolve("outside.txt"), "original".getBytes(StandardCharsets.UTF_8));
            Path symTempRoot = Files.createDirectory(tmp.resolve("sym-temp-root"));
            ByteArrayOutputStream symTempTar = new ByteArrayOutputStream();
            writeTarEntry(symTempTar, "evil.new", 0777, (byte) '2', "../outside.txt", null);
            writeTarEntry(symTempTar, "evil", 0644, (byte) '0', null, "safe".getBytes(StandardCharsets.UTF_8));
            symTempTar.write(new byte[1024]);
            PackageBootstrap.extractTar(new ByteArrayInputStream(symTempTar.toByteArray()),
                    symTempRoot.toFile(), PackageBootstrap::setPosixMode);
            check("original".equals(new String(Files.readAllBytes(outsideFile), StandardCharsets.UTF_8)),
                    "symlink .new temp file must not overwrite target");
            check("safe".equals(new String(Files.readAllBytes(symTempRoot.resolve("evil")), StandardCharsets.UTF_8)),
                    "regular file written cleanly inside root");

            // Existing empty directory at .new temp path must fail instead of being silently deleted.
            Path dirTempRoot = Files.createDirectory(tmp.resolve("dir-temp-root"));
            ByteArrayOutputStream dirTempTar = new ByteArrayOutputStream();
            writeTarEntry(dirTempTar, "keep.new/", 0755, (byte) '5', null, null);
            writeTarEntry(dirTempTar, "keep", 0644, (byte) '0', null, "data".getBytes(StandardCharsets.UTF_8));
            dirTempTar.write(new byte[1024]);
            try {
                PackageBootstrap.extractTar(new ByteArrayInputStream(dirTempTar.toByteArray()),
                        dirTempRoot.toFile(), PackageBootstrap::setPosixMode);
                throw new AssertionError("existing directory at .new temp path was overwritten");
            } catch (IOException expected) { }
            check(Files.isDirectory(dirTempRoot.resolve("keep.new"), LinkOption.NOFOLLOW_LINKS),
                    "existing directory at .new temp path survived");

            // Negative GNU base-256 entry size must throw IOException.
            byte[] negHdr = new byte[512];
            System.arraycopy("neg".getBytes(StandardCharsets.UTF_8), 0, negHdr, 0, 3);
            for (int i = 124; i < 136; i++) negHdr[i] = (byte) 0xff;
            negHdr[156] = '0';
            ByteArrayOutputStream negTar = new ByteArrayOutputStream();
            negTar.write(negHdr);
            negTar.write(new byte[1024]);
            try {
                PackageBootstrap.extractTar(new ByteArrayInputStream(negTar.toByteArray()),
                        Files.createDirectory(tmp.resolve("neg-tar-root")).toFile(),
                        PackageBootstrap::setPosixMode);
                throw new AssertionError("negative tar entry size accepted");
            } catch (IOException expected) { }

            // Entry with NUL byte in PAX path is skipped cleanly.
            Path nulRoot = Files.createDirectory(tmp.resolve("nul-tar-root"));
            ByteArrayOutputStream nulTar = new ByteArrayOutputStream();
            writeTarEntry(nulTar, "Pax", 0644, (byte) 'x', null, pax("path=bad\0name"));
            writeTarEntry(nulTar, "ignored", 0644, (byte) '0', null, new byte[]{1});
            writeTarEntry(nulTar, "good", 0644, (byte) '0', null, new byte[]{5});
            nulTar.write(new byte[1024]);
            PackageBootstrap.extractTar(new ByteArrayInputStream(nulTar.toByteArray()),
                    nulRoot.toFile(), PackageBootstrap::setPosixMode);
            check(!Files.exists(nulRoot.resolve("ignored")), "NUL entry skipped");
            check(Arrays.equals(Files.readAllBytes(nulRoot.resolve("good")), new byte[]{5}),
                    "entry after NUL path extracted");

            // Rejected hard links (traversal, symlink outside root, NUL linkpath) and NUL symlinks
            // must preserve existing destinations, avoid creating parent dirs, and keep unpacking.
            Path badLinkRoot = Files.createDirectory(tmp.resolve("bad-link-root"));
            Path outsideTarget = Files.write(tmp.resolve("outside-hardlink.txt"),
                    "secret".getBytes(StandardCharsets.UTF_8));
            Files.createSymbolicLink(badLinkRoot.resolve("ext-sym"), outsideTarget);
            Path keepTrav = Files.write(badLinkRoot.resolve("keep-trav"), new byte[]{11});
            Path keepExt = Files.write(badLinkRoot.resolve("keep-ext"), new byte[]{12});
            Path keepNulHard = Files.write(badLinkRoot.resolve("keep-nul-hard"), new byte[]{13});
            Path keepNulSym = Files.write(badLinkRoot.resolve("keep-nul-sym"), new byte[]{14});
            ByteArrayOutputStream badLinkTar = new ByteArrayOutputStream();
            writeTarEntry(badLinkTar, "keep-trav", 0644, (byte) '1', "../outside-hardlink.txt", null);
            writeTarEntry(badLinkTar, "keep-ext", 0644, (byte) '1', "ext-sym", null);
            writeTarEntry(badLinkTar, "ghost-dir/nope", 0644, (byte) '1', "ext-sym", null);
            writeTarEntry(badLinkTar, "Pax", 0644, (byte) 'x', null, pax("linkpath=bad\0target"));
            writeTarEntry(badLinkTar, "keep-nul-hard", 0644, (byte) '1', "x", null);
            writeTarEntry(badLinkTar, "Pax", 0644, (byte) 'x', null, pax("linkpath=bad\0sym"));
            writeTarEntry(badLinkTar, "keep-nul-sym", 0777, (byte) '2', "x", null);
            writeTarEntry(badLinkTar, "after-bad-links", 0644, (byte) '0', null, new byte[]{15});
            badLinkTar.write(new byte[1024]);
            PackageBootstrap.extractTar(new ByteArrayInputStream(badLinkTar.toByteArray()),
                    badLinkRoot.toFile(), PackageBootstrap::setPosixMode);
            check(Arrays.equals(Files.readAllBytes(keepTrav), new byte[]{11}),
                    "traversal hard link preserves existing destination");
            check(Arrays.equals(Files.readAllBytes(keepExt), new byte[]{12}),
                    "outside-symlink hard link preserves existing destination");
            check(!Files.exists(badLinkRoot.resolve("ghost-dir"), LinkOption.NOFOLLOW_LINKS),
                    "rejected hard link does not create parent directory");
            check(Arrays.equals(Files.readAllBytes(keepNulHard), new byte[]{13}),
                    "NUL hard linkpath preserves existing destination");
            check(Arrays.equals(Files.readAllBytes(keepNulSym), new byte[]{14}),
                    "NUL symlink target preserves existing destination");
            check(Arrays.equals(Files.readAllBytes(badLinkRoot.resolve("after-bad-links")), new byte[]{15}),
                    "entry after rejected links extracted");

            // GNU base-256 12-byte sizes: reject 64-bit overflow, high-bit negatives whose lower
            // 8 bytes look positive, and sizes whose 512-byte padding overflows long; accept valid ones.
            byte[][] badBase256 = {
                // 2^64 (previously truncated to 0)
                {(byte) 0x80, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0},
                // negative base-256 with positive low 8 bytes (previously truncated to 5)
                {(byte) 0xc0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 5},
                // Long.MAX_VALUE (512-byte padding overflows long)
                {(byte) 0x80, 0, 0, 0, 0x7f, (byte) 0xff, (byte) 0xff, (byte) 0xff,
                 (byte) 0xff, (byte) 0xff, (byte) 0xff, (byte) 0xff},
            };
            for (int idx = 0; idx < badBase256.length; idx++) {
                byte[] bHdr = new byte[512];
                System.arraycopy("big".getBytes(StandardCharsets.UTF_8), 0, bHdr, 0, 3);
                System.arraycopy(badBase256[idx], 0, bHdr, 124, 12);
                bHdr[156] = '0';
                ByteArrayOutputStream bTar = new ByteArrayOutputStream();
                bTar.write(bHdr);
                bTar.write(new byte[1024]);
                try {
                    PackageBootstrap.extractTar(new ByteArrayInputStream(bTar.toByteArray()),
                            Files.createDirectory(tmp.resolve("b256-bad-" + idx)).toFile(),
                            PackageBootstrap::setPosixMode);
                    throw new AssertionError("invalid base-256 size accepted: case " + idx);
                } catch (IOException expected) { }
            }
            Path validB256Root = Files.createDirectory(tmp.resolve("b256-ok"));
            byte[] okHdr = new byte[512];
            System.arraycopy("ok".getBytes(StandardCharsets.UTF_8), 0, okHdr, 0, 2);
            okHdr[124] = (byte) 0x80;
            okHdr[135] = 4;
            okHdr[156] = '0';
            ByteArrayOutputStream okB256Tar = new ByteArrayOutputStream();
            okB256Tar.write(okHdr);
            byte[] payloadBlock = new byte[512];
            System.arraycopy("test".getBytes(StandardCharsets.UTF_8), 0, payloadBlock, 0, 4);
            okB256Tar.write(payloadBlock);
            okB256Tar.write(new byte[1024]);
            PackageBootstrap.extractTar(new ByteArrayInputStream(okB256Tar.toByteArray()),
                    validB256Root.toFile(), PackageBootstrap::setPosixMode);
            check("test".equals(new String(Files.readAllBytes(validB256Root.resolve("ok")),
                    StandardCharsets.UTF_8)), "valid GNU base-256 size extracted");

            File root = tmp.resolve("root").toFile();
            PackageBootstrap.Archive apk1 = archive(buildSampleTar("v1"));
            PackageBootstrap.Archive apk2 = archive(buildSampleTar("v2-upgraded"));
            download(tmp);

            // 1. Disabled by default: stock guest environment keeps zero /private/var/jb or /bin/sh.
            PackageBootstrap.installOrRefresh(apk1, root, false);
            check(!new File(root, "private/var/jb").exists(), "stock root has no /private/var/jb");
            check(!Files.exists(new File(root, "bin/sh").toPath(), LinkOption.NOFOLLOW_LINKS),
                    "stock root has no /bin/sh symlink");

            // 2. First opt-in extraction records 0440 restrictive modes, blocks ../ traversal, repairs
            //    dpkg/status blank-line separation, writes the managed commands, and replaces the
            //    tree of an older version: nothing of it is left, and links in it are not followed.
            File jb = new File(root, "private/var/jb");
            Path kept = Files.createDirectories(tmp.resolve("linked-from-older"));
            Files.write(kept.resolve("file"), new byte[]{1});
            check(new File(jb, "Library/dpkg").mkdirs() && new File(jb, "Applications/Sileo.app").mkdirs(), "older tree");
            Files.write(new File(jb, "Library/dpkg/status").toPath(), new byte[0]);
            Files.write(new File(jb, ".installed_dopamine").toPath(), new byte[0]);
            Files.createSymbolicLink(new File(jb, "link").toPath(), kept);
            check(!PackageBootstrap.isInstalled(root) && PackageBootstrap.isOlder(root), "older tree is not this bootstrap");
            PackageBootstrap.installOrRefresh(null, root, true);
            check(new File(jb, "Applications/Sileo.app").isDirectory(), "older tree stays until there is another");

            Map<String, Integer> recordedModes = new HashMap<>();
            PackageBootstrap.ModeSetter recorder = (f, mode, dir) -> {
                PackageBootstrap.setPosixMode(f, mode, dir);
                String pth = f.getCanonicalPath();
                if (pth.endsWith(".new")) pth = pth.substring(0, pth.length() - 4);
                recordedModes.put(pth, mode);
            };
            try {
                PackageBootstrap.installOrRefresh(apk1, root, true, (file, mode, dir) -> {
                    if (file.getName().equals("Applications")) throw new IOException("interrupted");
                    recorder.setMode(file, mode, dir);
                });
                throw new AssertionError("expected interruption after dpkg/status");
            } catch (IOException expected) {
                if (!"interrupted".equals(expected.getMessage())) throw expected;
            }
            check(new File(root, "private/var/jb/Library/dpkg/status").isFile(), "partial status");
            check(!PackageBootstrap.isInstalled(root), "partial bootstrap is not ready");
            check(!PackageBootstrap.isOlder(root) && !new File(jb, "Applications/Sileo.app").exists()
                    && Files.isRegularFile(kept.resolve("file")), "older tree removed, not what it links to");
            PackageBootstrap.installOrRefresh(apk1, root, false, recorder);
            check(!PackageBootstrap.isInstalled(root), "disabled boot must not complete extraction");
            PackageBootstrap.installOrRefresh(apk1, root, true, recorder);
            check(new File(root, "private/var/jb/Applications/irisin.app/irisin").isFile(), "retried extraction");

            // An archive fwprep did not write whole (close fails) leaves nothing installed.
            File cut = tmp.resolve("cut/root").toFile();
            try {
                PackageBootstrap.installOrRefresh(() -> new FilterInputStream(new ByteArrayInputStream(buildSampleTar("cut"))) {
                    @Override public void close() throws IOException {
                        throw new IOException("fwprep failed");
                    }
                }, cut, true, recorder);
                throw new AssertionError("expected the archive's failure");
            } catch (IOException expected) {
                if (!"fwprep failed".equals(expected.getMessage())) throw expected;
            }
            check(!PackageBootstrap.isInstalled(cut), "failed archive is not an installation");
            PackageBootstrap.installOrRefresh(null, tmp.resolve("none/root").toFile(), true, recorder);
            check(!tmp.resolve("none/root").toFile().exists(), "nothing downloaded, nothing installed");

            check(PackageBootstrap.isInstalled(root), "bootstrap marked installed");
            PackageBootstrap.installOrRefresh(null, root, true, recorder);
            check(PackageBootstrap.isInstalled(root), "existing install needs no archive");
            check(new File(jb, LONG).isFile(), "UTF-8 PAX path");
            check(LONG.equals(Files.readSymbolicLink(new File(jb, "alias").toPath()).toString()), "PAX linkpath");
            check(!new File(root, "private/var/escape.txt").exists(), "tar traversal blocked");
            File roConf = new File(jb, "etc/readonly.conf");
            check(Integer.valueOf(0440).equals(recordedModes.get(roConf.getCanonicalPath())),
                    "readonly.conf preserves 0440 guest mode");
            check(roConf.canWrite(), "host readonly.conf remains owner-writable for xattrs");

            String status = new String(PackageBootstrap.readAll(new File(jb, "Library/dpkg/status")),
                    StandardCharsets.UTF_8);
            check(status.contains("Version: 99:1.2.0-idroid\n\nPackage: dpkg\n"),
                    "missing blank line between launchctl and dpkg repaired");
            check(status.contains("\n\nPackage: libkrw0-plugin\n"),
                    "virtual package stanzas blank-line separated");
            File launchctl = new File(jb, "usr/bin/launchctl");
            for (String command : new String[] {"usr/bin/uicache", "usr/bin/ldrestart",
                    "sbin/reboot", "usr/bin/launchctl"}) {
                File f = new File(jb, command);
                check(new String(PackageBootstrap.readAll(f), StandardCharsets.UTF_8).startsWith("#!/var/jb/bin/sh\n")
                        && Integer.valueOf(0755).equals(recordedModes.get(f.getCanonicalPath())), "managed " + command);
            }

            // 3. Upgrade preservation: what the user removed stays removed with a newer archive at
            //    hand, and a managed command that a package replaced comes back.
            byte[] managed = PackageBootstrap.readAll(launchctl);
            Files.write(launchctl.toPath(), "a package's".getBytes(StandardCharsets.UTF_8));
            deleteTree(new File(jb, "Applications/irisin.app").toPath());
            check(new File(jb, "etc/apt/sources.list.d/added.sources").delete(), "delete repo");
            check(new File(jb, "usr/bin/bundled-tool").delete(), "delete bundled tool");

            PackageBootstrap.installOrRefresh(apk2, root, true, recorder);
            check(!new File(jb, "Applications/irisin.app").exists(),
                    "a removed package manager is not restored on upgrade");
            check(!new File(jb, "etc/apt/sources.list.d/added.sources").exists(),
                    "removed APT source list is not restored on upgrade");
            check(!new File(jb, "usr/bin/bundled-tool").exists(),
                    "removed package binary is not restored on upgrade");
            check(Arrays.equals(managed, PackageBootstrap.readAll(launchctl)), "managed launchctl restored");

            // A migration interrupted after moving some plugins resumes without losing them.
            File ti = new File(jb, "usr/lib/TweakInject");
            File dl = new File(jb, "Library/MobileSubstrate/DynamicLibraries");
            check(ti.mkdirs() && dl.mkdirs(), "create split tweak directories");
            Files.write(new File(ti, "AlreadyMoved.dylib").toPath(), "a".getBytes(StandardCharsets.UTF_8));
            Files.write(new File(dl, "Remaining.dylib").toPath(), "b".getBytes(StandardCharsets.UTF_8));
            PackageBootstrap.normalizeTweakInjectLayout(jb, PackageBootstrap::setPosixMode);
            check(Files.isSymbolicLink(dl.toPath()), "DynamicLibraries converted to symlink");
            check(Paths.get("/var/jb/usr/lib/TweakInject").equals(Files.readSymbolicLink(dl.toPath())),
                    "DynamicLibraries points to TweakInject");
            check(new File(ti, "AlreadyMoved.dylib").isFile()
                    && new File(ti, "Remaining.dylib").isFile(), "tweak files retained");

            // A resumed migration merges overlapping subdirectories instead of throwing
            // DirectoryNotEmptyException, without following symlinked destination directories.
            File tiSub = new File(jb, "usr/lib/TweakInject");
            File dlSub = new File(jb, "Library/MobileSubstrate/DynamicLibraries");
            check(Files.deleteIfExists(dlSub.toPath()), "remove symlink before nested merge test");
            File tiNested = new File(tiSub, "Sub.bundle/nested");
            File dlNested = new File(dlSub, "Sub.bundle/nested");
            check(tiNested.mkdirs() && dlNested.mkdirs(), "create overlapping tweak subdirectories");
            Files.write(new File(tiNested, "existing.plist").toPath(), "old-keep".getBytes(StandardCharsets.UTF_8));
            Files.write(new File(tiNested, "shared.dylib").toPath(), "old".getBytes(StandardCharsets.UTF_8));
            Files.write(new File(dlNested, "shared.dylib").toPath(), "new".getBytes(StandardCharsets.UTF_8));
            Files.write(new File(dlNested, "added.dylib").toPath(), "added".getBytes(StandardCharsets.UTF_8));
            PackageBootstrap.normalizeTweakInjectLayout(jb, PackageBootstrap::setPosixMode);
            check(Files.isSymbolicLink(dlSub.toPath()), "DynamicLibraries symlinked after nested merge");
            check("old-keep".equals(new String(PackageBootstrap.readAll(new File(tiNested, "existing.plist")), StandardCharsets.UTF_8))
                    && "new".equals(new String(PackageBootstrap.readAll(new File(tiNested, "shared.dylib")), StandardCharsets.UTF_8))
                    && "added".equals(new String(PackageBootstrap.readAll(new File(tiNested, "added.dylib")), StandardCharsets.UTF_8)),
                    "nested merge retains existing files, updates collisions, and moves new files");

            // A symlinked directory at the destination must never be followed during merge.
            File outsideSub = Files.createTempDirectory(tmp, "ti-outside").toFile();
            check(Files.deleteIfExists(dlSub.toPath()), "remove symlink before symlink-dst test");
            File dlLinkTest = new File(dlSub, "LinkDir");
            check(dlLinkTest.mkdirs(), "create source LinkDir");
            Files.write(new File(dlLinkTest, "payload").toPath(), "x".getBytes(StandardCharsets.UTF_8));
            Path tiLinkDst = new File(tiSub, "LinkDir").toPath();
            Files.createSymbolicLink(tiLinkDst, outsideSub.toPath());
            boolean symlinkDstRefused = false;
            try {
                PackageBootstrap.normalizeTweakInjectLayout(jb, PackageBootstrap::setPosixMode);
            } catch (IOException expected) {
                symlinkDstRefused = true;
            }
            check(symlinkDstRefused && !new File(outsideSub, "payload").exists()
                    && Files.isSymbolicLink(tiLinkDst)
                    && new File(dlLinkTest, "payload").isFile(),
                    "normalizeTweakInjectLayout does not follow symlinked destination directory");
            Files.deleteIfExists(tiLinkDst);
            deleteTree(dlSub.toPath());
            Files.createSymbolicLink(dlSub.toPath(), Paths.get("/var/jb/usr/lib/TweakInject"));

            // 4. Tar extraction refuses entries whose parent resolves through a symlink outside destRoot,
            //    rejects dangling parent symlinks, replaces symlinked directory targets, and never chmods outside.
            File outside = Files.createTempDirectory(tmp, "outside").toFile();
            File tarDest = Files.createTempDirectory(tmp, "tardest").toFile();
            String outsideCanon = outside.getCanonicalPath();
            boolean[] chmodOutside = { false };
            ByteArrayOutputStream evilTar = new ByteArrayOutputStream();
            writeTarEntry(evilTar, "Pax", 0644, (byte) 'x', null, pax("linkpath=" + outside.getAbsolutePath()));
            writeTarEntry(evilTar, "escape", 0777, (byte) '2', "x", null);
            writeTarEntry(evilTar, "escape/pwned", 0644, (byte) '0', null,
                    "bad".getBytes(StandardCharsets.UTF_8));
            writeTarEntry(evilTar, "dangling", 0777, (byte) '2', "/nonexistent-target", null);
            writeTarEntry(evilTar, "dangling/pwned", 0644, (byte) '0', null,
                    "bad".getBytes(StandardCharsets.UTF_8));
            writeTarEntry(evilTar, "escape", 0755, (byte) '5', null, null);
            writeTarEntry(evilTar, "ok/good", 0644, (byte) '0', null,
                    "ok".getBytes(StandardCharsets.UTF_8));
            evilTar.write(new byte[1024]);
            PackageBootstrap.extractTar(new ByteArrayInputStream(evilTar.toByteArray()), tarDest,
                    (f, m, d) -> {
                        String c = f.getCanonicalPath();
                        if (c.equals(outsideCanon) || c.startsWith(outsideCanon + File.separator)) {
                            chmodOutside[0] = true;
                        }
                    });
            check(!new File(outside, "pwned").exists(),
                    "tar extraction blocks symlink-parent escape outside destRoot");
            check(!chmodOutside[0],
                    "tar extraction never sets permissions outside destRoot");
            check(Files.isDirectory(new File(tarDest, "escape").toPath(), LinkOption.NOFOLLOW_LINKS)
                    && !Files.isSymbolicLink(new File(tarDest, "escape").toPath()),
                    "directory entry replaces symlink rather than following it");
            check(new File(tarDest, "ok/good").isFile(),
                    "tar extraction still writes safe entries after blocked escape");

            // 5. Self-hardlinks, hardlinks aliased through an in-root symlinked directory, and
            //    hardlinks whose target symlink resolves to dst must not delete the existing file;
            //    alternating /./ prefixes normalize the same as hardlink targets.
            File linkDest = Files.createTempDirectory(tmp, "linkdest").toFile();
            ByteArrayOutputStream linkTar = new ByteArrayOutputStream();
            writeTarEntry(linkTar, "/./.", 0700, (byte) '5', null, null);
            writeTarEntry(linkTar, "/./self.txt", 0644, (byte) '0', null,
                    "keep-self".getBytes(StandardCharsets.UTF_8));
            writeTarEntry(linkTar, "self.txt", 0644, (byte) '1', "self.txt", null);
            writeTarEntry(linkTar, "realdir/item.txt", 0644, (byte) '0', null,
                    "keep-item".getBytes(StandardCharsets.UTF_8));
            writeTarEntry(linkTar, "aliasdir", 0777, (byte) '2', "realdir", null);
            writeTarEntry(linkTar, "aliasdir/item.txt", 0644, (byte) '1', "realdir/item.txt", null);
            writeTarEntry(linkTar, "realdir/sym-to-item", 0777, (byte) '2', "item.txt", null);
            writeTarEntry(linkTar, "realdir/item.txt", 0644, (byte) '1', "realdir/sym-to-item", null);
            writeTarEntry(linkTar, "realdir/sym-replace", 0777, (byte) '2', "item.txt", null);
            writeTarEntry(linkTar, "realdir/sym-replace", 0644, (byte) '1', "realdir/item.txt", null);
            linkTar.write(new byte[1024]);
            java.util.List<String> modePaths = new java.util.ArrayList<>();
            boolean[] sawDir0700 = {false};
            PackageBootstrap.extractTar(new ByteArrayInputStream(linkTar.toByteArray()), linkDest,
                    (file, mode, dir) -> {
                        modePaths.add(file.getPath());
                        if (dir && mode == 0700) sawDir0700[0] = true;
                        PackageBootstrap.setPosixMode(file, mode, dir);
                    });
            String expectedSelf = new File(linkDest, "self.txt.new").getPath();
            check(!sawDir0700[0]
                    && modePaths.contains(expectedSelf)
                    && !modePaths.contains(new File(linkDest, "./self.txt.new").getPath()),
                    "alternating /./ prefixes are normalized before resolving dst: " + modePaths);
            check("keep-self".equals(new String(
                    PackageBootstrap.readAll(new File(linkDest, "self.txt")), StandardCharsets.UTF_8)),
                    "self-hardlink preserves existing file and normalizes /./ prefix");
            check("keep-item".equals(new String(
                    PackageBootstrap.readAll(new File(linkDest, "realdir/item.txt")), StandardCharsets.UTF_8)),
                    "aliased and symlink-target hardlinks preserve existing file");
            Path replaced = new File(linkDest, "realdir/sym-replace").toPath();
            check(Files.exists(replaced, LinkOption.NOFOLLOW_LINKS)
                    && !Files.isSymbolicLink(replaced)
                    && Files.isSameFile(replaced, new File(linkDest, "realdir/item.txt").toPath()),
                    "hardlink replaces a symlink leaf pointing to target without deleting target");

            // 6. Procursus launchctl stanzas place Status: well below Package: and before other
            //    packages; ensureVirtualPackages must hold Status and pin Version strictly inside
            //    the launchctl stanza without altering neighboring packages or launchctl-* names.
            File statusFile = tmp.resolve("procursus-status").toFile();
            String procursusStatus =
                    "Package: launchctl-extra\n"
                    + "Version: 1.0\n"
                    + "Status: install ok installed\n\n"
                    + "Package: launchctl\n"
                    + "Essential: yes\n"
                    + "Priority: required\n"
                    + "Section: System\n"
                    + "Architecture: iphoneos-arm64\n"
                    + "Version: 1.2.0\n"
                    + "Depends: libiosexec1 (>= 1.3.1)\n"
                    + "Status: install ok installed\n\n"
                    + "Package: dpkg\n"
                    + "Version: 1.22.0\n"
                    + "Status: install ok installed\n";
            Files.write(statusFile.toPath(), procursusStatus.getBytes(StandardCharsets.UTF_8));
            PackageBootstrap.ensureVirtualPackages(statusFile);
            String heldStatus = new String(PackageBootstrap.readAll(statusFile), StandardCharsets.UTF_8);
            check(heldStatus.contains("Package: launchctl-extra\nVersion: 1.0\nStatus: install ok installed\n"),
                    "launchctl-extra stanza stays untouched");
            check(heldStatus.contains("Package: launchctl\nEssential: yes\nPriority: required\nSection: System\n"
                    + "Architecture: iphoneos-arm64\nVersion: 99:1.2.0-idroid\nDepends: libiosexec1 (>= 1.3.1)\n"
                    + "Status: hold ok installed\n"),
                    "launchctl stanza with separated Status is held and pinned: " + heldStatus);
            check(heldStatus.contains("Package: dpkg\nVersion: 1.22.0\nStatus: install ok installed\n"),
                    "neighboring dpkg stanza stays untouched");
            // Idempotency: re-running must not rewrite an already-held status file.
            check(statusFile.setLastModified(1_000_000_000_000L), "set stable mtime");
            long heldMtime = statusFile.lastModified();
            PackageBootstrap.ensureVirtualPackages(statusFile);
            check(statusFile.lastModified() == heldMtime
                    && heldStatus.equals(new String(PackageBootstrap.readAll(statusFile), StandardCharsets.UTF_8)),
                    "ensureVirtualPackages is idempotent for already-held launchctl");

            // 7. Non-installed Status values (e.g. deinstall ok config-files) are not rewritten to hold,
            //    and a blank line terminates the launchctl stanza so a following field cannot match.
            File deinstStatus = tmp.resolve("deinst-status").toFile();
            String deinstInput =
                    "Package: launchctl\n"
                    + "Version: 1.2.0\n"
                    + "Status: deinstall ok config-files\n\n"
                    + "Status: install ok installed\n";
            Files.write(deinstStatus.toPath(), deinstInput.getBytes(StandardCharsets.UTF_8));
            PackageBootstrap.ensureVirtualPackages(deinstStatus);
            String deinstOut = new String(PackageBootstrap.readAll(deinstStatus), StandardCharsets.UTF_8);
            check(deinstOut.contains("Package: launchctl\nVersion: 99:1.2.0-idroid\nStatus: deinstall ok config-files\n\n"
                    + "Status: install ok installed\n"),
                    "non-installed Status preserved and stanza ends at blank line: " + deinstOut);

            // 8. When hard links are denied (e.g. Android SELinux EACCES), the copy fallback must
            //    preserve the target file's permissions instead of forcing 0755 on mode-0 hardlinks.
            Path denyLinkRoot = Files.createDirectory(tmp.resolve("deny-link-root"));
            ByteArrayOutputStream denyLinkTar = new ByteArrayOutputStream();
            writeTarEntry(denyLinkTar, "data/plain.txt", 0644, (byte) '0', null,
                    "hello".getBytes(StandardCharsets.UTF_8));
            writeTarEntry(denyLinkTar, "data/private.key", 0600, (byte) '0', null,
                    "secret".getBytes(StandardCharsets.UTF_8));
            writeTarEntry(denyLinkTar, "bin/tool", 0755, (byte) '0', null,
                    "#!/bin/sh\n".getBytes(StandardCharsets.UTF_8));
            writeTarEntry(denyLinkTar, "data/plain-link.txt", 0, (byte) '1', "data/plain.txt", null);
            writeTarEntry(denyLinkTar, "data/private-link.key", 0, (byte) '1', "data/private.key", null);
            writeTarEntry(denyLinkTar, "bin/tool-link", 0, (byte) '1', "bin/tool", null);
            writeTarEntry(denyLinkTar, "data/placeholder-link.key", 0777, (byte) '1', "data/private.key", null);
            denyLinkTar.write(new byte[1024]);
            Map<String, Integer> linkModes = new HashMap<>();
            PackageBootstrap.extractTar(new ByteArrayInputStream(denyLinkTar.toByteArray()),
                    denyLinkRoot.toFile(),
                    (file, mode, dir) -> {
                        if (!dir) {
                            String rel = denyLinkRoot.relativize(file.toPath()).toString().replaceFirst("\\.new$", "");
                            linkModes.put(rel, mode);
                        }
                        PackageBootstrap.setPosixMode(file, mode, dir);
                    },
                    (lnk, target) -> {
                        throw new java.nio.file.AccessDeniedException(lnk.toString(), target.toString(), "denied");
                    });
            check(Integer.valueOf(0644).equals(linkModes.get("data/plain-link.txt")),
                    "mode-0 hardlink fallback preserves 0644: " + linkModes);
            check(Integer.valueOf(0600).equals(linkModes.get("data/private-link.key")),
                    "mode-0 hardlink fallback preserves 0600: " + linkModes);
            check(Integer.valueOf(0755).equals(linkModes.get("bin/tool-link")),
                    "mode-0 hardlink fallback preserves 0755: " + linkModes);
            check(Integer.valueOf(0600).equals(linkModes.get("data/placeholder-link.key")),
                    "placeholder-mode hardlink fallback matches target 0600: " + linkModes);

        } finally {
            deleteTree(tmp);
        }
    }
}
