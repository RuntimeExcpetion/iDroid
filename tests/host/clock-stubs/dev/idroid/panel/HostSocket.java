// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;

import java.io.ByteArrayInputStream;
import java.io.ByteArrayOutputStream;
import java.io.Closeable;
import java.io.File;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;

/** A stand-in peer: the reply it was given, and the request it was sent. */
final class HostSocket implements Closeable {
    private final ByteArrayInputStream in;
    private final ByteArrayOutputStream out = new ByteArrayOutputStream();

    private HostSocket(byte[] reply) { this.in = new ByteArrayInputStream(reply); }

    static HostSocket replying(byte[] reply) { return new HostSocket(reply); }

    static HostSocket connect(File path) throws IOException { throw new IOException("no peer"); }

    InputStream getInputStream() { return in; }

    OutputStream getOutputStream() { return out; }

    void setSoTimeout(int ms) { }

    byte[] sent() { return out.toByteArray(); }

    @Override public void close() throws IOException { }
}
