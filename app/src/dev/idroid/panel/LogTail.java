// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import java.io.File;
import java.io.IOException;
import java.io.RandomAccessFile;

/**
 * The last bytes of a log that another process writes and can truncate meanwhile: ikernel.log,
 * which a boot opens afresh (ProcessBuilder's redirectOutput).
 */
final class LogTail {
    private LogTail() { }

    /**
     * The last {@code tail} bytes of {@code log}, or all of it when it is shorter. The length is
     * read once, so a log truncated between the read and the copy gives an EOFException rather
     * than a buffer sized from a length that no longer holds.
     */
    static byte[] read(File log, int tail) throws IOException {
        try (RandomAccessFile f = new RandomAccessFile(log, "r")) {
            long length = f.length();
            long from = Math.max(0, length - tail);
            f.seek(from);
            byte[] bytes = new byte[(int) (length - from)];
            f.readFully(bytes);
            return bytes;
        }
    }
}
