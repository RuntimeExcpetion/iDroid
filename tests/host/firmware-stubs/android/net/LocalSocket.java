// SPDX-License-Identifier: GPL-3.0-or-later
package android.net;

public class LocalSocket implements AutoCloseable {
    public void connect(LocalSocketAddress address) throws java.io.IOException { throw new java.io.IOException(); }
    public Credentials getPeerCredentials() { return null; }
    public void setFileDescriptorsForSend(java.io.FileDescriptor[] fds) { }
    public java.io.OutputStream getOutputStream() { return null; }
    @Override public void close() { }
}
