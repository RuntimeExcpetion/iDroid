// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;

import java.util.HashMap;
import java.util.HashSet;
import java.util.Map;
import java.util.Set;
import java.util.function.BooleanSupplier;

/**
 * The files an Android app has open for writing through the Files provider, by identity (device
 * and inode, which a rename keeps): how many descriptors, and which of them createDocument made
 * that no writer has closed yet (empty, but not a finished save).
 *
 * <p>A descriptor that never opened is not a save: it releases its count, and the file stays
 * "made, not yet saved into" until a writer really closes one. A mark that only a delete can end
 * would keep SendToAndroid waiting on a document nobody is going to finish.
 *
 * <p>Kept free of Android imports so a host JVM test runs it (tests/host/FileWritesTest.java).
 */
final class FileWrites {
    private final Map<String, Integer> writers = new HashMap<>();
    private final Set<String> placeholders = new HashSet<>();

    /** A descriptor opened for writing on that file. */
    synchronized void opened(String key) {
        if (key == null) return;
        Integer count = writers.get(key);
        writers.put(key, count == null ? 1 : count + 1);
    }

    /** A descriptor closed after a save: the last of them ends "only made, not saved into". */
    synchronized void closed(String key) {
        release(key, true);
    }

    /**
     * A descriptor that never opened. It cannot write, so its count goes back, but nothing was
     * saved into the file: the mark stays for the writer that does finish.
     */
    synchronized void failed(String key) {
        release(key, false);
    }

    private void release(String key, boolean saved) {
        if (key == null) return;
        Integer count = writers.get(key);
        if (count == null) return;
        if (count > 1) writers.put(key, count - 1);
        else {
            writers.remove(key);
            if (saved) placeholders.remove(key);
        }
    }

    /** A file createDocument made: empty until a writer closes it. */
    synchronized void made(String key) {
        if (key != null) placeholders.add(key);
    }

    synchronized boolean writing(String key) {
        return key != null && writers.containsKey(key);
    }

    synchronized boolean placeholder(String key) {
        return key != null && placeholders.contains(key);
    }

    /** The file-type mask of st_mode, and the type of a regular file. */
    private static final int S_IFMT = 0170000, S_IFREG = 0100000;

    /**
     * Whether a directory entry is a regular file, whose own identity is the one to forget: a
     * link's target keeps its mark when the link goes, and a folder never has one.
     */
    static boolean ownFile(int mode) {
        return (mode & S_IFMT) == S_IFREG;
    }

    /**
     * Forgets a file's mark once the caller has established that the entry it identified is the
     * one that went. The unlink frees the inode, and a concurrent createDocument takes it for a
     * new document that registers its own mark, so the two cannot be apart.
     */
    synchronized boolean deleted(String key, BooleanSupplier unlink) {
        boolean gone = unlink.getAsBoolean();
        if (gone && key != null) placeholders.remove(key);
        return gone;
    }
}
