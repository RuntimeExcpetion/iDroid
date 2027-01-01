// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;

import java.io.ByteArrayInputStream;
import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FilterOutputStream;
import java.io.IOException;
import java.io.OutputStream;
import java.io.RandomAccessFile;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.StandardOpenOption;
import java.util.Random;
import java.util.concurrent.FutureTask;
import java.util.concurrent.TimeUnit;
import java.util.zip.ZipEntry;
import java.util.zip.ZipInputStream;
import java.util.zip.ZipOutputStream;

// Run against the panel APK with app_process. Change the file just after tail samples its length.
public class LogTailTest {
    // Odd seconds need the ZIP extended timestamp in addition to the DOS time.
    private static final long MODIFIED = 1760000001000L;

    private static void check(String initial, int limit, String append, String expected) throws Exception {
        File log = File.createTempFile("tail", ".log");
        try {
            Files.write(log.toPath(), initial.getBytes(StandardCharsets.UTF_8));
            if (!log.setLastModified(MODIFIED)) throw new AssertionError("mtime");
            ByteArrayOutputStream zip = new ByteArrayOutputStream();
            try (ZipOutputStream out = new ZipOutputStream(zip) {
                @Override public void putNextEntry(ZipEntry entry) throws IOException {
                    super.putNextEntry(entry);
                    if (append == null) Files.write(log.toPath(), new byte[0]);
                    else Files.write(log.toPath(), append.getBytes(StandardCharsets.UTF_8), StandardOpenOption.APPEND);
                }
            }) {
                LogShare.tail(out, "test.log", log, limit);
            }
            try (ZipInputStream in = new ZipInputStream(new ByteArrayInputStream(zip.toByteArray()))) {
                ZipEntry entry = in.getNextEntry();
                if (entry == null || entry.getTime() != MODIFIED) throw new AssertionError("source time");
                ByteArrayOutputStream data = new ByteArrayOutputStream();
                for (int b; (b = in.read()) >= 0;) data.write(b);
                String actual = data.toString("UTF-8").replaceFirst("^\\[the first [^\\n]+\\]\\n", "");
                if (!expected.equals(actual)) throw new AssertionError("Got " + actual);
            }
        } finally {
            log.delete();
        }
    }

    private static File archive(File dir, int value) throws IOException {
        return LogShare.archive(dir, out -> {
            out.putNextEntry(new ZipEntry("sample"));
            out.write(value);
        });
    }

    private static void previousBoot() throws IOException {
        File dir = Files.createTempDirectory("boot").toFile();
        File log = new File(dir, "ikernel.log");
        File previous = new File(dir, "ikernel.previous.log");
        File gpu = new File(dir, "gpu-host.log");
        File lost = new File(dir, LogShare.LOST_GPU);
        try {
            byte[] large = new byte[65540];
            large[3] = '\n';
            large[large.length - 2] = '\n';
            large[large.length - 1] = 'a';
            Files.write(log.toPath(), large);
            if (!log.setLastModified(MODIFIED)) throw new AssertionError("mtime");
            LogShare.beforeBoot(dir);
            if (previous.lastModified() != MODIFIED) throw new AssertionError("previous boot time");
            if (previous.length() != 65536) throw new AssertionError("exact line boundary");
            large[3] = 'x';
            Files.write(log.toPath(), large);
            LogShare.beforeBoot(dir);
            if (previous.length() != 1 || Files.readAllBytes(previous.toPath())[0] != 'a')
                throw new AssertionError("partial line");
            Files.write(gpu.toPath(), large);
            LogShare.saveTail(dir, gpu.getName(), LogShare.LOST_GPU);
            Files.delete(gpu.toPath());
            Files.delete(log.toPath());
            LogShare.beforeBoot(dir);
            if (lost.length() != 1 || Files.readAllBytes(lost.toPath())[0] != 'a')
                throw new AssertionError("GPU failure tail lost on restart");
            if (previous.exists()) throw new AssertionError("stale boot");
        } finally {
            log.delete();
            gpu.delete();
            lost.delete();
            previous.delete();
            dir.delete();
        }
    }

    private static void rotation() throws IOException {
        previousBoot();
        File dir = Files.createTempDirectory("share").toFile();
        try {
            File first = archive(dir, 1);
            try {
                LogShare.archive(dir, out -> { throw new IOException("write failed"); });
                throw new AssertionError("failure swallowed");
            } catch (IOException expected) {
                if (!first.isFile() || dir.list().length != 1) throw new AssertionError("failed retry");
            }
            File second = archive(dir, 2);
            if (LogProvider.uri(first).equals(LogProvider.uri(second))) throw new AssertionError("same URI");
            try (ZipInputStream in = new ZipInputStream(Files.newInputStream(first.toPath()))) {
                if (in.getNextEntry() == null || in.read() != 1) throw new AssertionError("first changed");
            }
            // Two exports in the same clock tick must retain the most recently shared file.
            if (!first.setLastModified(second.lastModified())) throw new AssertionError("mtime");
            File third = archive(dir, 3);
            if (first.exists() || !second.isFile() || !third.isFile() || dir.list().length != 2)
                throw new AssertionError("rotation");
        } finally {
            for (File file : dir.listFiles()) file.delete();
            dir.delete();
        }
    }

    private static void excerpt(String content, int limit, String expected) throws IOException {
        File log = File.createTempFile("excerpt", ".log");
        try {
            Files.write(log.toPath(), content.getBytes(StandardCharsets.UTF_8));
            StringBuilder out = new StringBuilder();
            LogShare.appendExcerpt(out, log, limit);
            String header = expected.isEmpty() ? "" : "\n--- " + log.getName() + " ---\n";
            if (!(header + expected).equals(out.toString())) throw new AssertionError(out.toString());
        } finally {
            log.delete();
        }
    }

    private static void writeFailures() throws IOException {
        File archiveDir = Files.createTempDirectory("share-fail").toFile();
        File logsDir = Files.createTempDirectory("logs-fail").toFile();
        File log = new File(logsDir, "ikernel.log");
        File locked = new File(logsDir, "locked.log");
        byte[] data = new byte[100000];
        new Random(42).nextBytes(data);
        Files.write(log.toPath(), data);
        Files.write(locked.toPath(), "secret\n".getBytes(StandardCharsets.UTF_8));
        locked.setReadable(false, false);
        boolean unreadable = false;
        try (RandomAccessFile probe = new RandomAccessFile(locked, "r")) {
            probe.length();
        } catch (IOException expected) {
            unreadable = true;
        }
        try {
            File first = archive(archiveDir, 1);
            // 1. A write failure during a chunk must propagate rather than being closed over.
            ByteArrayOutputStream raw = new ByteArrayOutputStream();
            final boolean[] armed = {false}, failed = {false};
            final int[] writeCloseCalls = {0};
            OutputStream flaky = new FilterOutputStream(raw) {
                @Override public void write(byte[] b, int off, int len) throws IOException {
                    if (armed[0] && !failed[0]) {
                        failed[0] = true;
                        throw new IOException("disk full");
                    }
                    out.write(b, off, len);
                }
                @Override public void write(int b) throws IOException {
                    if (armed[0] && !failed[0]) {
                        failed[0] = true;
                        throw new IOException("disk full");
                    }
                    out.write(b);
                }
            };
            try {
                LogShare.archive(archiveDir, out -> {
                    ZipOutputStream target = new ZipOutputStream(flaky) {
                        @Override public void putNextEntry(ZipEntry entry) throws IOException {
                            super.putNextEntry(entry);
                            armed[0] = true;
                        }
                        @Override public void closeEntry() throws IOException {
                            writeCloseCalls[0]++;
                            super.closeEntry();
                        }
                    };
                    LogShare.tail(target, "ikernel.log", log, data.length);
                    target.close();
                });
                throw new AssertionError("write failure swallowed (closeEntry calls=" + writeCloseCalls[0] + ")");
            } catch (IOException expected) {
                if (!"disk full".equals(expected.getMessage()) || writeCloseCalls[0] != 0)
                    throw new AssertionError("unexpected write failure: " + expected + ", closeCalls=" + writeCloseCalls[0]);
                if (!first.isFile() || archiveDir.list().length != 1)
                    throw new AssertionError("previous archive lost after write failure");
            }

            // 2. A putNextEntry failure must propagate without calling closeEntry.
            final int[] putCloseCalls = {0};
            ZipOutputStream failingPut = new ZipOutputStream(new ByteArrayOutputStream()) {
                @Override public void putNextEntry(ZipEntry entry) throws IOException {
                    throw new IOException("header failed");
                }
                @Override public void closeEntry() throws IOException {
                    putCloseCalls[0]++;
                    super.closeEntry();
                }
            };
            try {
                LogShare.tail(failingPut, "ikernel.log", log, data.length);
                throw new AssertionError("putNextEntry failure swallowed");
            } catch (IOException expected) {
                if (!"header failed".equals(expected.getMessage()) || putCloseCalls[0] != 0)
                    throw new AssertionError("unexpected putNextEntry failure: " + expected + ", closeCalls=" + putCloseCalls[0]);
            }

            // 3. A closeEntry failure must propagate immediately instead of calling closeEntry again.
            final int[] closeAttempts = {0};
            ZipOutputStream failingClose = new ZipOutputStream(new ByteArrayOutputStream()) {
                @Override public void closeEntry() throws IOException {
                    if (++closeAttempts[0] == 1) throw new IOException("close failed");
                    super.closeEntry();
                }
            };
            try {
                LogShare.tail(failingClose, "ikernel.log", log, data.length);
                throw new AssertionError("closeEntry failure swallowed");
            } catch (IOException expected) {
                if (!"close failed".equals(expected.getMessage()) || closeAttempts[0] != 1)
                    throw new AssertionError("unexpected closeEntry failure: " + expected + ", attempts=" + closeAttempts[0]);
            }

            // 4. An unreadable source file must be skipped before touching the archive.
            if (unreadable) {
                ByteArrayOutputStream okZip = new ByteArrayOutputStream();
                final int[] lockedPuts = {0}, lockedCloses = {0};
                try (ZipOutputStream out = new ZipOutputStream(okZip) {
                    @Override public void putNextEntry(ZipEntry entry) throws IOException {
                        if ("locked.log".equals(entry.getName())) lockedPuts[0]++;
                        super.putNextEntry(entry);
                    }
                    @Override public void closeEntry() throws IOException {
                        if (lockedPuts[0] > 0) lockedCloses[0]++;
                        super.closeEntry();
                    }
                }) {
                    LogShare.tail(out, "locked.log", locked, 1024);
                    out.putNextEntry(new ZipEntry("after"));
                    out.write(7);
                    out.closeEntry();
                }
                if (lockedPuts[0] != 0 || lockedCloses[0] != 0)
                    throw new AssertionError("unreadable file touched ZIP: puts=" + lockedPuts[0] + " closes=" + lockedCloses[0]);
                try (ZipInputStream in = new ZipInputStream(new ByteArrayInputStream(okZip.toByteArray()))) {
                    ZipEntry e = in.getNextEntry();
                    if (e == null || !"after".equals(e.getName()) || in.read() != 7 || in.getNextEntry() != null)
                        throw new AssertionError("subsequent entry corrupted");
                }
            }
        } finally {
            locked.setReadable(true, false);
            for (File file : logsDir.listFiles()) file.delete();
            logsDir.delete();
            for (File file : archiveDir.listFiles()) file.delete();
            archiveDir.delete();
        }
    }

    public static void main(String[] args) throws Exception {
        rotation();
        writeFailures();
        excerpt("", 4, "");
        excerpt("aaa\nbbb\n", 4, "bbb\n");
        excerpt("aaa\nbbb\n", 3, "");
        excerpt("abc\n中文", 7, "中文");
        StringBuilder hundred = new StringBuilder();
        for (int i = 0; i < 100; i++) hundred.append(i).append('\n');
        excerpt("old\n" + hundred, 8192, hundred.toString());
        excerpt("old\n" + hundred.toString().trim(), 8192, hundred.toString().trim());
        FutureTask<Void> task = new FutureTask<>(() -> {
            check("aaa\nbbb\n", 6, null, "");
            check("aaa\nbbb\n", 6, "new\n", "bbb\n");
            check("aaa\nbbb\n", 4, "", "bbb\n");
            check("aaa\nbbb\n", 8, "new\n", "aaa\nbbb\n");
            check("xx" + new String(new char[70000]) + "\nbbb\n", 70006, "", "bbb\n");
            check("unfinished", 3, "", "");
            return null;
        });
        Thread reader = new Thread(task);
        reader.setDaemon(true);
        reader.start();
        task.get(5, TimeUnit.SECONDS);
        System.out.println("LogTail OK");
    }
}
