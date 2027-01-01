// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import java.io.ByteArrayInputStream;
import java.io.File;
import java.io.IOException;
import java.io.InputStream;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.LinkOption;
import java.nio.file.Path;
import java.security.MessageDigest;
import java.util.Arrays;
import java.util.List;
import java.util.Locale;
import java.util.concurrent.atomic.AtomicBoolean;

/** Host JVM tests for {@link PackageDownload}. */
final class PackageDownloadTest {
    private static String sha256(byte[] data) throws Exception {
        MessageDigest d = MessageDigest.getInstance("SHA-256");
        StringBuilder hex = new StringBuilder(64);
        for (byte b : d.digest(data)) hex.append(String.format(Locale.ROOT, "%02x", b & 0xff));
        return hex.toString();
    }

    private static void check(boolean ok, String what) {
        if (!ok) throw new AssertionError("FAIL: " + what);
    }

    private static void expectIOError(RunnableIO r, String what) {
        try {
            r.run();
        } catch (IOException expected) {
            return;
        }
        throw new AssertionError("FAIL (expected IOException): " + what);
    }

    @FunctionalInterface
    private interface RunnableIO {
        void run() throws IOException;
    }

    public static void main(String[] args) throws Exception {
        byte[] payload = "package-payload".getBytes(StandardCharsets.UTF_8);
        String digest = sha256(payload);
        String validLine = "pkg.deb\t" + payload.length + "\t" + digest + "\thttps://example.com/pkg.deb\n";

        List<PackageDownload.Item> parsed = PackageDownload.parse(validLine);
        check(parsed.size() == 1 && "pkg.deb".equals(parsed.get(0).name), "valid listing parses");
        expectIOError(() -> PackageDownload.parse(validLine + validLine), "duplicate name rejected");
        expectIOError(() -> PackageDownload.parse("a\\b\t1\t" + digest + "\thttps://example.com/a"), "backslash rejected");
        expectIOError(() -> PackageDownload.parse("a\rb\t1\t" + digest + "\thttps://example.com/a"), "CR rejected");
        expectIOError(() -> PackageDownload.parse("a\0b\t1\t" + digest + "\thttps://example.com/a"), "NUL rejected");
        expectIOError(() -> PackageDownload.parse("pkg.deb\t1\t" + digest + "\thttps://example.com/a\t"),
                "trailing tab rejected");
        expectIOError(() -> PackageDownload.parse("pkg.deb\t1\t" + digest + "\thttps://"),
                "empty https host rejected");
        expectIOError(() -> PackageDownload.parse("pkg.deb\t1\t" + digest + "\thttps://:443/a"),
                "missing https host rejected");
        expectIOError(() -> PackageDownload.parse("pkg.deb\t1\t" + digest + "\thttps://example.com/a\r\n"),
                "trailing CR in URL rejected");
        expectIOError(() -> PackageDownload.parse("pkg.deb\t1\t" + digest + "\thttps://example.com/a b"),
                "whitespace in URL rejected");
        check(PackageDownload.parse(
                "bootstrap-iphoneos-arm64.tar.zst\t20772810\t" + digest
                + "\thttps://apt.procurs.us/bootstraps/1900/bootstrap-iphoneos-arm64.tar.zst\n"
                + "org.coolstar.sileo_2.5.1_iphoneos-arm64.deb\t2909972\t" + digest
                + "\thttps://github.com/Sileo/Sileo/releases/download/2.5.1/"
                + "org.coolstar.sileo_2.5.1_iphoneos-arm64.deb\n").size() == 2,
                "real fwprep URLs accepted");

        byte[] buf = new byte[64];
        PackageDownload.Item item = parsed.get(0);
        check(PackageDownload.matchesCached(new ByteArrayInputStream(payload), item, buf, new AtomicBoolean(false)),
                "matching cached stream accepted");
        check(!PackageDownload.matchesCached(
                new ByteArrayInputStream("short".getBytes(StandardCharsets.UTF_8)),
                item, buf, new AtomicBoolean(false)),
                "truncated cached stream triggers re-fetch");
        check(!PackageDownload.matchesCached(
                new ByteArrayInputStream("package-payload-extra".getBytes(StandardCharsets.UTF_8)),
                item, buf, new AtomicBoolean(false)),
                "grown cached stream triggers re-fetch");
        expectIOError(() -> PackageDownload.matchesCached(
                new InputStream() {
                    @Override public int read() throws IOException { throw new IOException("disk error"); }
                }, item, buf, new AtomicBoolean(false)),
                "real I/O error still propagates");
        expectIOError(() -> PackageDownload.matchesCached(
                new ByteArrayInputStream(payload), item, buf, new AtomicBoolean(true)),
                "cancellation still propagates");

        Path tmp = Files.createTempDirectory("package-dl-test-");
        try {
            // 1. Pre-existing symlink at .part must be replaced without modifying its target.
            Path dir = tmp.resolve("dl");
            Files.createDirectories(dir);
            Path sentinel = tmp.resolve("sentinel");
            Files.write(sentinel, "keep".getBytes(StandardCharsets.UTF_8));
            Path partLink = dir.resolve("pkg.deb.part");
            Files.createSymbolicLink(partLink, sentinel);

            PackageDownload.fetch(parsed, dir.toFile(),
                    url -> new ByteArrayInputStream(payload),
                    (done, total) -> { },
                    new AtomicBoolean(false));
            check("keep".equals(new String(Files.readAllBytes(sentinel), StandardCharsets.UTF_8)),
                    "sentinel untouched when .part was a symlink");
            check(PackageDownload.ready(dir.toFile()), "ready marker written");
            check(Arrays.equals(payload, Files.readAllBytes(dir.resolve("pkg.deb"))),
                    "downloaded content matches");

            // 2. Cached symlink matching size and digest must not be reused as a regular file.
            Path dir2 = tmp.resolve("dl2");
            Files.createDirectories(dir2);
            Path realFile = tmp.resolve("real.deb");
            Files.write(realFile, payload);
            Files.createSymbolicLink(dir2.resolve("pkg.deb"), realFile);
            AtomicBoolean fetched = new AtomicBoolean(false);
            PackageDownload.fetch(parsed, dir2.toFile(),
                    url -> {
                        fetched.set(true);
                        return new ByteArrayInputStream(payload);
                    },
                    (done, total) -> { },
                    new AtomicBoolean(false));
            check(fetched.get(), "symlinked cached file is re-fetched");
            check(Files.isRegularFile(dir2.resolve("pkg.deb"), LinkOption.NOFOLLOW_LINKS),
                    "symlinked cached file replaced by regular file");

            // 3. Overflowing total download size must fail cleanly before fetching.
            List<PackageDownload.Item> overflow = Arrays.asList(
                    new PackageDownload.Item("a.deb", Long.MAX_VALUE, digest, "https://example.com/a"),
                    new PackageDownload.Item("b.deb", 1, digest, "https://example.com/b"));
            AtomicBoolean overflowFetched = new AtomicBoolean(false);
            try {
                PackageDownload.fetch(overflow, tmp.resolve("dl3").toFile(),
                        url -> {
                            overflowFetched.set(true);
                            return new ByteArrayInputStream(payload);
                        },
                        (done, total) -> { },
                        new AtomicBoolean(false));
                throw new AssertionError("FAIL (expected IOException): total size overflow rejected");
            } catch (IOException expected) {
                check(expected.getMessage() != null && expected.getMessage().contains("overflow"),
                        "total size overflow error message");
            }
            check(!overflowFetched.get(), "overflow rejected before calling fetcher");

            // 4. items() must reject non-zero fwprep exit status even after valid output lines.
            File fakeFwprep = tmp.resolve("fake-fwprep.sh").toFile();
            Files.write(fakeFwprep.toPath(), ("#!/bin/sh\nprintf '" + validLine.replace("\n", "\\n") + "'\nexit 2\n")
                    .getBytes(StandardCharsets.UTF_8));
            check(fakeFwprep.setExecutable(true), "chmod fake-fwprep.sh");
            expectIOError(() -> PackageDownload.items(fakeFwprep), "non-zero fwprep bootstrap list exit rejected");

            // 4b. items() must not stall when the helper writes more than a pipe buffer to stderr.
            File noisyFwprep = tmp.resolve("noisy-fwprep.sh").toFile();
            Files.write(noisyFwprep.toPath(), ("#!/bin/sh\nhead -c 262144 /dev/zero >&2\nprintf '"
                    + validLine.replace("\n", "\\n") + "'\n").getBytes(StandardCharsets.UTF_8));
            check(noisyFwprep.setExecutable(true), "chmod noisy-fwprep.sh");
            List<PackageDownload.Item> noisyItems = PackageDownload.items(noisyFwprep);
            check(noisyItems.size() == 1 && "pkg.deb".equals(noisyItems.get(0).name),
                    "items() succeeds despite 256 KiB stderr");

            // 4c. Repeated items() failures must not accumulate open pipe descriptors.
            File fdDir = new File("/proc/self/fd");
            if (!fdDir.isDirectory()) fdDir = new File("/dev/fd");
            String[] beforeFds = fdDir.list();
            for (int i = 0; i < 16; i++) {
                expectIOError(() -> PackageDownload.items(fakeFwprep), "repeated non-zero exit rejected");
            }
            String[] afterFds = fdDir.list();
            if (beforeFds != null && afterFds != null) {
                check(afterFds.length - beforeFds.length <= 2,
                        "fd count grew after repeated failures: " + beforeFds.length + " -> " + afterFds.length);
            }

            // 5. archive().close() must reap child process and report non-zero exit.
            File fakeTar = tmp.resolve("fake-tar.sh").toFile();
            Files.write(fakeTar.toPath(), "#!/bin/sh\necho hi\nexit 3\n".getBytes(StandardCharsets.UTF_8));
            check(fakeTar.setExecutable(true), "chmod fake-tar.sh");
            PackageBootstrap.Archive archive = PackageDownload.archive(fakeTar, dir.toFile());
            check(archive != null, "archive created");
            expectIOError(() -> {
                try (InputStream in = archive.open()) {
                    byte[] b = new byte[16];
                    while (in.read(b) != -1) { }
                }
            }, "non-zero fwprep bootstrap tar exit reported");

            // 5b. Closing archive() before EOF must stop a lingering helper promptly without a spurious error.
            File slowTar = tmp.resolve("slow-tar.sh").toFile();
            Files.write(slowTar.toPath(), "#!/bin/sh\nprintf hi\nexec sleep 30\n".getBytes(StandardCharsets.UTF_8));
            check(slowTar.setExecutable(true), "chmod slow-tar.sh");
            PackageBootstrap.Archive slowArchive = PackageDownload.archive(slowTar, dir.toFile());
            check(slowArchive != null, "slow archive created");
            long t0 = System.nanoTime();
            InputStream slowIn = slowArchive.open();
            check(slowIn.read() == 'h', "first byte read before early close");
            slowIn.close();
            slowIn.close(); // idempotent double close
            long elapsedMs = (System.nanoTime() - t0) / 1_000_000L;
            check(elapsedMs < 5000L, "early close hung for " + elapsedMs + " ms");

            // 5c. Repeated archive() opens/closes must not accumulate pipe descriptors.
            String[] archiveBeforeFds = fdDir.list();
            for (int i = 0; i < 16; i++) {
                expectIOError(() -> {
                    try (InputStream in = archive.open()) {
                        byte[] b = new byte[16];
                        while (in.read(b) != -1) { }
                    }
                }, "repeated non-zero archive exit rejected");
                try (InputStream in = slowArchive.open()) {
                    check(in.read() == 'h', "early close iteration read");
                }
            }
            String[] archiveAfterFds = fdDir.list();
            if (archiveBeforeFds != null && archiveAfterFds != null) {
                check(archiveAfterFds.length - archiveBeforeFds.length <= 2,
                        "fd count grew after repeated archive closes: "
                                + archiveBeforeFds.length + " -> " + archiveAfterFds.length);
            }
        } finally {
            Files.walk(tmp).sorted((a, b) -> b.compareTo(a)).forEach(p -> p.toFile().delete());
        }
        System.out.println("PackageDownloadTest: PASS");
    }
}
