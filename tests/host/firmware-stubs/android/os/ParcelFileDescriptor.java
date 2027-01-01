// SPDX-License-Identifier: GPL-3.0-or-later
package android.os;

public class ParcelFileDescriptor implements AutoCloseable {
    public java.io.FileDescriptor getFileDescriptor() { return null; }
    @Override public void close() { }
}
