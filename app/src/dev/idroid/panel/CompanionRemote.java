// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.content.DialogInterface;

import java.io.DataInputStream;
import java.io.EOFException;
import java.io.File;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.net.SocketTimeoutException;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;

/** One short-lived panel connection per request. No Bluetooth pairing or network listener. */
final class CompanionRemote {
    static void show(MainActivity activity, Device peer) {
        boolean watch = peer == Device.WATCH;
        Dialogs.Modal dialog = Dialogs.builder(activity)
                .setTitle(watch ? "Apple Watch" : "iPhone")
                .setMessage(R.string.companion_connecting)
                .setPositiveButton(watch ? R.string.companion_crown : R.string.companion_home, null)
                .setNeutralButton(R.string.companion_refresh, null)
                .setNegativeButton(android.R.string.cancel, null)
                .show();
        File path = new File(peer.home(activity), "panel.sock");
        // The same consumer key goes Home on iPhone and presses the Digital Crown on watchOS.
        dialog.getButton(DialogInterface.BUTTON_POSITIVE).setOnClickListener(v -> query(dialog, path, PanelLink.USAGE_HOME));
        dialog.getButton(DialogInterface.BUTTON_NEUTRAL).setOnClickListener(v -> query(dialog, path, 0));
        query(dialog, path, 0);
    }

    private static void query(Dialogs.Modal dialog, File path, int usage) {
        android.widget.Button send = dialog.getButton(DialogInterface.BUTTON_POSITIVE);
        android.widget.Button refresh = dialog.getButton(DialogInterface.BUTTON_NEUTRAL);
        send.setEnabled(false);
        refresh.setEnabled(false);
        dialog.setMessage(dialog.getContext().getText(usage == 0
                ? R.string.companion_connecting : R.string.companion_sending));
        new Thread(() -> {
            int message;
            try {
                int power = request(path, usage);
                message = power == 0 ? R.string.companion_off : R.string.companion_on;
            } catch (IOException | RuntimeException e) {
                message = usage == 0 ? R.string.companion_unavailable : R.string.companion_unconfirmed;
            }
            int result = message;
            send.post(() -> {
                if (!dialog.isShowing()) return;
                boolean connected = result == R.string.companion_on || result == R.string.companion_off;
                dialog.setMessage(connected && usage != 0
                        ? dialog.getContext().getString(R.string.companion_received, dialog.getContext().getText(result))
                        : dialog.getContext().getText(result));
                refresh.setEnabled(true);
                send.setEnabled(connected);
            });
        }, "companion-panel").start();
    }

    private static final int TIME_SAMPLE = 0x53544449; // IDTS, kernel/hostlink.h
    private static int request(File path, int usage) throws IOException {
        try (HostSocket s = HostSocket.connect(path)) {
            s.setSoTimeout(1500);
            return exchange(s.getInputStream(), s.getOutputStream(), usage);
        }
    }

    static int exchange(InputStream input, OutputStream output, int usage) throws IOException {
        DataInputStream in = new DataInputStream(input);
        ByteBuffer packet = ByteBuffer.allocate(60).order(ByteOrder.LITTLE_ENDIAN);
        packet.putInt(PanelLink.NO_PICTURES).putInt(1);
        output.write(packet.array(), 0, 20);
        in.readFully(packet.array(), 0, 16);
        if (packet.getInt(0) != PanelLink.POWER) throw new IOException("Missing panel state");
        int power = power(packet);
        if (usage == 0) return power;

        // touch_main handles records in order. An IDTS reply on this fresh socket
        // means the peer panel read both edges, not that the guest UI changed.
        packet.clear();
        for (int down = 1; down >= 0; --down)
            packet.putInt(PanelLink.KEY).putInt(PanelLink.PAGE_CONSUMER).putInt(usage).putInt(down).putInt(0);
        packet.putInt(TIME_SAMPLE).putLong(0).putLong(0);
        output.write(packet.array());
        boolean received = false;
        byte[] scratch = null;
        int remaining = 32 * 1024 * 1024;
        long start = System.nanoTime();
        try {
            for (int i = 0; i < 64; ++i) {
                checkDeadline(start);
                int read = in.read(packet.array(), 0, 16);
                if (read < 0) {
                    // A clean close while waiting for wake does not undo a complete ACK.
                    if (received) return power;
                    throw new EOFException("No panel acknowledgement");
                }
                in.readFully(packet.array(), read, 16 - read);
                int magic = packet.getInt(0);
                if (magic == TIME_SAMPLE) {
                    if (packet.getLong(4) <= 0 || packet.getInt(12) != 0 || received)
                        throw new IOException("Invalid panel clock sample");
                    received = true;
                } else if (magic == PanelLink.POWER) {
                    power = power(packet);
                } else if (magic == PanelLink.FRAME) {
                    // An initial frame can race IDNP. Never allocate a full picture.
                    int w = packet.getInt(4), h = packet.getInt(8);
                    if (w <= 0 || h <= 0 || w > 8192 || h > 8192 || w * h > remaining / 4)
                        throw new IOException("Invalid or excessive panel frames");
                    if (scratch == null) scratch = new byte[16384];
                    remaining -= w * h * 4;
                    for (int left = w * h * 4; left > 0; left -= scratch.length) {
                        checkDeadline(start);
                        in.readFully(scratch, 0, Math.min(left, scratch.length));
                    }
                } else if (!PanelLink.linkMagic(magic)) {
                    // A record this app does not know is passed over, as PanelLink's reader does.
                    throw new IOException("Unexpected panel record");
                }
                // A sleeping peer can wake after it has acknowledged the key.
                if (received && power != 0) return power;
            }
        } catch (SocketTimeoutException timeout) {
            if (!received) throw timeout;
        }
        if (!received) throw new IOException("No panel acknowledgement");
        return power;
    }

    private static void checkDeadline(long start) throws SocketTimeoutException {
        if (System.nanoTime() - start >= 1_500_000_000L) throw new SocketTimeoutException();
    }

    private static int power(ByteBuffer packet) throws IOException {
        int value = packet.getInt(4);
        if (value != 0 && value != 1) throw new IOException("Invalid panel state");
        return value;
    }
}
