# SPDX-License-Identifier: GPL-3.0-or-later
"""Exercise the Mac soft key path at the end of a real panel output batch."""
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

from test_panel_fallback_publication import block

PANEL = Path(__file__).resolve().parents[2] / "app/src/dev/idroid/panel"

JAVA = r"""
package dev.idroid.panel;

import java.io.ByteArrayOutputStream;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.util.HashMap;
import java.util.function.Supplier;

class SoftTap {
    static class PanelLink {
        static final int KEY = 0x594B4449, PAGE_KEYBOARD = 7, PAGE_CONSUMER = 12;
        boolean running = true;
        Object socket = new Object();
        final PanelOutput outgoing = new PanelOutput();
        __LINK__
    }

    static final int HID_LSHIFT = MacKeyMap.HID_LSHIFT;
    final MacKeyMap.HeldKeys pressedKeys = new MacKeyMap.HeldKeys();
    final HashMap<Integer, Boolean> latched = new HashMap<>();
    final PanelLink link = new PanelLink();
    int lookups, releases;
    final Supplier<PanelLink> linkSupplier = () -> { ++lookups; return link; };
    void releaseLatchedModifiers() { ++releases; }

    __CONTROLS__

    void check(char c, int... expected) throws Exception {
        // 47 ordinary keys leave 84 bytes. A complete shifted tap fits, but
        // separate packet() calls would each reserve room for an 80-byte sample.
        for (int i = 0; i < 47; ++i) sendHid(5, true);
        lookups = 0;
        typeChar(c);
        PanelOutput out = link.outgoing;
        int entries = out.size();
        ByteArrayOutputStream bytes = new ByteArrayOutputStream();
        out.removeFirst().writeTo(bytes);
        if (out.size() != 0) throw new AssertionError("split tap for " + c);
        if (entries != 48) throw new AssertionError("tap must add one entry");
        if (lookups != 1 || releases != 1) throw new AssertionError("wrong link or latch count");
        ByteBuffer b = ByteBuffer.wrap(bytes.toByteArray()).order(ByteOrder.LITTLE_ENDIAN);
        b.position(47 * 20);
        for (int key : expected) {
            if (b.getInt() != PanelLink.KEY || b.getInt() != 7 || b.getInt() != Math.abs(key)
                    || b.getInt() != (key > 0 ? 1 : 0) || b.getInt() != 0)
                throw new AssertionError("wrong key or order for " + c);
        }
        if (b.hasRemaining()) throw new AssertionError("extra keys");
    }

    public static void main(String[] args) throws Exception {
        new SoftTap().check('A', HID_LSHIFT, 4, -4, -HID_LSHIFT);
        new SoftTap().check('a', 4, -4);
        SoftTap held = new SoftTap();
        held.pressedKeys.press(1, HID_LSHIFT);
        held.check('A', 4, -4);
        SoftTap latched = new SoftTap();
        latched.latched.put(HID_LSHIFT, true);
        latched.check('A', 4, -4);
    }
}
"""


class MacSoftTapTest(unittest.TestCase):
    @unittest.skipUnless(shutil.which("javac") and shutil.which("java"), "requires JDK")
    def test_tap_stays_in_one_batch(self):
        controls = (PANEL / "MacControls.java").read_text(encoding="utf-8")
        link = (PANEL / "PanelLink.java").read_text(encoding="utf-8")
        taps = [block(controls, "private void " + name + "(")
                for name in ("typeChar", "tapCharKey", "tapHid", "sendHid")]
        # Use the live key encoders and enqueue methods, without Android's socket.
        methods = [link[link.index("synchronized void hidKey("):link.index("static void tap(File")],
                   block(link, "private ByteBuffer packet("), block(link, "private synchronized void send(")]
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp) / "SoftTap.java"
            src.write_text(JAVA.replace("__CONTROLS__", "\n".join(taps)).replace("__LINK__", "\n".join(methods)),
                           encoding="utf-8")
            classes = [PANEL / name for name in ("MacKeyMap.java", "PanelOutbox.java", "PanelOutput.java")]
            subprocess.run(["javac", "--release", "8", "-encoding", "UTF-8", "-d", tmp, src, *classes],
                           check=True, timeout=30)
            subprocess.run(["java", "-cp", tmp, "dev.idroid.panel.SoftTap"], check=True, timeout=10)


if __name__ == "__main__":
    unittest.main()
