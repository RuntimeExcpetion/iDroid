// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import java.io.File;
import java.io.FilterInputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.InterruptedIOException;
import java.io.OutputStream;
import java.net.HttpURLConnection;
import java.net.URI;
import java.net.URL;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.LinkOption;
import java.nio.file.StandardCopyOption;
import java.nio.file.StandardOpenOption;
import java.security.MessageDigest;
import java.security.NoSuchAlgorithmException;
import java.util.ArrayList;
import java.util.HashSet;
import java.util.List;
import java.util.Locale;
import java.util.Set;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicBoolean;

/**
 * Procursus's rootless bootstrap and Irisin, from their projects' servers. iDroid does not
 * carry them: the user who turns the package manager on downloads them, to
 * {@code HOME/package-download}, and the next boot installs them (PackageBootstrap) and removes
 * the downloads. Which files they are, with their sizes and SHA-256, is fwprep's to say
 * ({@code fwprep bootstrap list}, tools/fwprep/bootstrap.go); a file that is not the one named is
 * not kept, and fwprep checks both again before it unpacks them.
 */
final class PackageDownload {
    static final class Item {
        final String name, sha256, url;
        final long size;

        Item(String name, long size, String sha256, String url) {
            this.name = name;
            this.size = size;
            this.sha256 = sha256;
            this.url = url;
        }
    }

    interface Progress {
        void at(long done, long total);
    }

    interface Fetcher {
        /** The body of the file at an https URL. */
        InputStream open(String url) throws IOException;
    }

    private PackageDownload() { }

    static File dir(File home) {
        return new File(home, "package-download");
    }

    /** Are both files there, whole and checked? */
    static boolean ready(File dir) {
        return new File(dir, "ready").isFile();
    }

    /**
     * The downloads were not what fwprep installs (a file changed on the storage, or this
     * build names other files than the one that fetched them): no longer ready, so that the
     * setting is off and turning it on fetches what is wrong again. The files stay; the ones
     * that are still right are not fetched twice.
     */
    static void reject(File dir) {
        new File(dir, "ready").delete();
    }

    static void clear(File dir) {
        File[] files = dir.listFiles();
        if (files != null) for (File f : files) f.delete();
        dir.delete();
    }

    /** What fwprep names: lines of name, size, SHA-256 and URL, tabs between. */
    static List<Item> parse(String listing) throws IOException {
        List<Item> items = new ArrayList<>();
        Set<String> seen = new HashSet<>();
        for (String line : listing.split("\n")) {
            if (line.isEmpty()) continue;
            String[] f = line.split("\t", -1);
            try {
                if (f.length != 4 || f[0].isEmpty() || f[0].contains("/") || f[0].contains("\\")
                        || f[0].startsWith(".") || f[0].indexOf('\0') >= 0 || f[0].indexOf('\r') >= 0
                        || !seen.add(f[0])
                        || !f[2].matches("[0-9a-fA-F]{64}")
                        || !validHttpsUrl(f[3])) {
                    throw new IOException("unexpected line from fwprep: " + line);
                }
                long size = Long.parseLong(f[1]);
                if (size < 0) throw new IOException("unexpected line from fwprep: " + line);
                items.add(new Item(f[0], size, f[2].toLowerCase(Locale.ROOT), f[3]));
            } catch (NumberFormatException e) {
                throw new IOException("unexpected line from fwprep: " + line);
            }
        }
        if (items.isEmpty()) throw new IOException("fwprep names no files");
        return items;
    }

    private static boolean validHttpsUrl(String url) {
        if (!url.startsWith("https://") || url.indexOf('\r') >= 0 || url.indexOf('\0') >= 0) return false;
        try {
            URI uri = URI.create(url);
            return "https".equals(uri.getScheme()) && uri.getHost() != null && !uri.getHost().isEmpty();
        } catch (IllegalArgumentException e) {
            return false;
        }
    }

    static List<Item> items(File fwprep) throws IOException {
        Process p = new ProcessBuilder(Pin.wrap(fwprep.getPath(), "bootstrap", "list"))
                .redirectError(new File("/dev/null"))
                .start();
        try (InputStream in = p.getInputStream()) {
            try {
                p.getOutputStream().close();
            } catch (IOException ignored) {
            }
            java.io.ByteArrayOutputStream all = new java.io.ByteArrayOutputStream();
            byte[] buf = new byte[4096];
            for (int n; (n = in.read(buf)) != -1; ) {
                if (n > 0) all.write(buf, 0, n);
            }
            int status;
            try {
                status = p.waitFor();
            } catch (InterruptedException e) {
                reap(p);
                Thread.currentThread().interrupt();
                throw new InterruptedIOException("interrupted waiting for fwprep bootstrap list");
            }
            if (status != 0) throw new IOException("fwprep bootstrap list failed (exit " + status + ")");
            return parse(new String(all.toByteArray(), StandardCharsets.UTF_8));
        } finally {
            try {
                p.getErrorStream().close();
            } catch (IOException ignored) {
            }
            reap(p);
        }
    }

    private static void reap(Process p) {
        if (!p.isAlive()) return;
        p.destroy();
        try {
            if (p.waitFor(500, TimeUnit.MILLISECONDS)) return;
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
            p.destroyForcibly();
            return;
        }
        p.destroyForcibly();
        try {
            p.waitFor(500, TimeUnit.MILLISECONDS);
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
        }
    }

    static Fetcher https(String userAgent) {
        return url -> {
            HttpURLConnection c = (HttpURLConnection) new URL(url).openConnection();
            boolean handedOff = false;
            try {
                c.setConnectTimeout(20000);
                c.setReadTimeout(30000);
                c.setRequestProperty("User-Agent", userAgent);
                int code = c.getResponseCode();
                // A redirect to http is not followed, so what answers is an https server.
                if (code != 200) {
                    throw new IOException(new URL(url).getHost() + " answered " + code);
                }
                InputStream stream = new FilterInputStream(c.getInputStream()) {
                    @Override public void close() throws IOException {
                        try {
                            super.close();
                        } finally {
                            c.disconnect();
                        }
                    }
                };
                handedOff = true;
                return stream;
            } finally {
                if (!handedOff) c.disconnect();
            }
        };
    }

    /**
     * Downloads what is not yet in {@code dir}. A file is kept under its name only once its
     * size and SHA-256 are the ones fwprep names; {@code ready} says all of them are.
     */
    static void fetch(List<Item> items, File dir, Fetcher fetcher, Progress progress, AtomicBoolean cancelled)
            throws IOException {
        if (!dir.isDirectory() && !dir.mkdirs()) throw new IOException("cannot create " + dir);
        File ready = new File(dir, "ready");
        Files.deleteIfExists(ready.toPath());
        long total = 0, done = 0;
        for (Item item : items) {
            try {
                total = Math.addExact(total, item.size);
            } catch (ArithmeticException e) {
                throw new IOException("download size overflow", e);
            }
        }
        byte[] buf = new byte[65536];
        for (Item item : items) {
            File file = new File(dir, item.name);
            if (Files.isRegularFile(file.toPath(), LinkOption.NOFOLLOW_LINKS) && file.length() == item.size) {
                try (InputStream in = Files.newInputStream(file.toPath(), LinkOption.NOFOLLOW_LINKS)) {
                    if (matchesCached(in, item, buf, cancelled)) {
                        done += item.size;
                        progress.at(done, total);
                        continue;
                    }
                }
            }
            File part = new File(dir, item.name + ".part");
            Files.deleteIfExists(part.toPath());
            try (InputStream in = fetcher.open(item.url);
                 OutputStream out = Files.newOutputStream(part.toPath(),
                         StandardOpenOption.CREATE_NEW, StandardOpenOption.WRITE)) {
                String got = sha256(in, out, item.size, buf, cancelled, progress, done, total);
                if (!item.sha256.equals(got)) {
                    throw new IOException(item.name + " is not the expected file (SHA-256 differs)");
                }
            } catch (IOException | RuntimeException e) {
                Files.deleteIfExists(part.toPath());
                throw e;
            }
            Files.move(part.toPath(), file.toPath(), StandardCopyOption.REPLACE_EXISTING);
            done += item.size;
        }
        if (!ready.createNewFile()) throw new IOException("cannot create " + ready);
    }

    private static final class SizeMismatchException extends IOException {
        private static final long serialVersionUID = 1L;

        SizeMismatchException(String message) {
            super(message);
        }
    }

    /** True if {@code in} has exactly {@code item.size} bytes and {@code item.sha256}. */
    static boolean matchesCached(InputStream in, Item item, byte[] buf, AtomicBoolean cancelled)
            throws IOException {
        try {
            return item.sha256.equals(sha256(in, null, item.size, buf, cancelled, null, 0, 0));
        } catch (SizeMismatchException changed) {
            return false;
        }
    }

    /** Reads exactly {@code size} bytes to the end of the stream, for their SHA-256 in hex. */
    private static String sha256(InputStream in, OutputStream out, long size, byte[] buf,
            AtomicBoolean cancelled, Progress progress, long before, long total) throws IOException {
        MessageDigest digest;
        try {
            digest = MessageDigest.getInstance("SHA-256");
        } catch (NoSuchAlgorithmException e) {
            throw new IOException(e);
        }
        long got = 0;
        for (int n; (n = in.read(buf)) != -1; ) {
            if (cancelled.get()) throw new InterruptedIOException("cancelled");
            got += n;
            if (got > size) throw new SizeMismatchException("more data than expected");
            digest.update(buf, 0, n);
            if (out != null) out.write(buf, 0, n);
            if (progress != null) progress.at(before + got, total);
        }
        if (got != size) throw new SizeMismatchException("less data than expected");
        StringBuilder hex = new StringBuilder(64);
        for (byte b : digest.digest()) hex.append(String.format(java.util.Locale.ROOT, "%02x", b & 0xff));
        return hex.toString();
    }

    /** The archive fwprep makes of the downloads, or null when they are not there. */
    static PackageBootstrap.Archive archive(File fwprep, File dir) {
        if (!ready(dir)) return null;
        return () -> {
            Process p = new ProcessBuilder(Pin.wrap(fwprep.getPath(), "bootstrap", "tar", dir.getPath()))
                    .redirectError(new File(dir, "fwprep.log")).start();
            closeQuietly(p.getOutputStream());
            return new FilterInputStream(p.getInputStream()) {
                private boolean closed;
                private boolean sawEof;

                @Override public int read() throws IOException {
                    int b = super.read();
                    if (b == -1) sawEof = true;
                    return b;
                }

                @Override public int read(byte[] b, int off, int len) throws IOException {
                    int n = super.read(b, off, len);
                    if (n == -1) sawEof = true;
                    return n;
                }

                @Override public void close() throws IOException {
                    if (closed) return;
                    closed = true;
                    IOException closeErr = null;
                    try {
                        super.close();
                    } catch (IOException e) {
                        closeErr = e;
                    } finally {
                        closeQuietly(p.getOutputStream());
                        closeQuietly(p.getErrorStream());
                        if (!sawEof || closeErr != null) {
                            reap(p);
                        } else {
                            try {
                                int status = p.waitFor();
                                if (status != 0) {
                                    closeErr = new IOException("fwprep bootstrap tar failed (" + dir + "/fwprep.log)");
                                }
                            } catch (InterruptedException e) {
                                reap(p);
                                Thread.currentThread().interrupt();
                                closeErr = new InterruptedIOException();
                            }
                        }
                    }
                    if (closeErr != null) throw closeErr;
                }
            };
        };
    }

    private static void closeQuietly(java.io.Closeable c) {
        if (c == null) return;
        try {
            c.close();
        } catch (IOException ignored) {
            // Closing helper pipes during cleanup must not mask the archive result or error.
        }
    }
}
