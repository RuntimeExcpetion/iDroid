# SPDX-License-Identifier: GPL-3.0-or-later
"""Check the frames saved by the panel commands and their output errors."""
import sys
import tempfile
import threading
import unittest
from pathlib import Path
from unittest.mock import Mock, patch

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools"))
import panel  # noqa: E402


class OutputDirectoryTest(unittest.TestCase):
    def run_command(self, argv, keep=()):
        with patch.object(panel.socket, "create_connection"), patch.object(panel, "Frames") as frames, \
             patch.object(panel.time, "sleep"), patch.object(panel, "write_png") as png:
            frames.return_value.cond = threading.Condition()
            frames.return_value.keep = list(keep)
            try:
                panel.main(list(argv))
                outcome = None
            except SystemExit as e:
                outcome = e
        return outcome, png

    def test_watch_refuses_a_directory_that_is_not_there(self):
        missing = "/nonexistent-idroid-dir"
        with patch.object(panel.time, "sleep") as sleep:
            exit_, png = self.run_command(["watch", missing])
        self.assertIsNotNone(exit_)
        self.assertIn(missing, str(exit_.code))
        png.assert_not_called()
        sleep.assert_not_called()

    def test_save_refuses_a_directory_that_is_not_there(self):
        missing = "/nonexistent-idroid-dir"
        exit_, png = self.run_command(["rec", "save", missing])
        self.assertIsNotNone(exit_)
        self.assertIn(missing, str(exit_.code))
        png.assert_not_called()

    def test_a_directory_that_is_there_still_takes_the_frames(self):
        with tempfile.TemporaryDirectory() as d:
            exit_, png = self.run_command(["save", d], keep=[(1, 1, 7, b"\x00" * 4)])
            self.assertIsNone(exit_)
            png.assert_called_once()
            self.assertTrue(str(png.call_args[0][0]).startswith(d))
            exit_, png = self.run_command(["watch", d])
            self.assertIsNone(exit_)


    def test_wake_says_when_the_panel_stays_off(self):
        with patch.object(panel.socket, "create_connection"), patch.object(panel, "Frames") as frames, \
             patch.object(panel.time, "sleep"):
            frames.return_value.cond = threading.Condition()
            frames.return_value.on = False
            frames.return_value.closed = False
            with self.assertRaises(SystemExit) as caught:
                panel.main(["wake"])
        self.assertIn("still off", str(caught.exception.code))

    def test_wake_stays_quiet_when_the_panel_comes_on(self):
        with patch.object(panel.socket, "create_connection"), patch.object(panel, "Frames") as frames, \
             patch.object(panel.time, "sleep"):
            frames.return_value.cond = threading.Condition()
            frames.return_value.on = True
            frames.return_value.closed = False
            panel.main(["wake"])

    def test_read_message_rejects_bad_magic_and_dimensions(self):
        import struct

        class FakeSock:
            def __init__(self, data):
                self.data = bytearray(data)

            def recv(self, n):
                out = bytes(self.data[:n])
                del self.data[:n]
                return out

        with self.assertRaises(ValueError):
            panel.read_message(FakeSock(struct.pack("<4I", 0x12345678, 1, 1, 0)))
        with self.assertRaises(ValueError):
            panel.read_message(FakeSock(struct.pack("<4I", panel.FRAME, 0, 10, 0)))
        with self.assertRaises(ValueError):
            panel.read_message(FakeSock(struct.pack("<4I", panel.FRAME, 10000, 10000, 0)))

    def test_frames_settled_reports_validation_error(self):
        import struct

        class FakeSock:
            def __init__(self, data):
                self.data = bytearray(data)

            def recv(self, n):
                out = bytes(self.data[:n])
                del self.data[:n]
                return out

        reader = panel.Frames(FakeSock(struct.pack("<4I", panel.FRAME, 0, 10, 0)))
        reader.start()
        reader.join(timeout=2)
        with self.assertRaises(EOFError) as caught:
            reader.settled(0.1)
        self.assertIn("invalid panel frame dimensions", str(caught.exception))

    def test_listen_rejects_zero_rate_or_channels(self):
        import struct

        class FakeSock:
            def __init__(self, data):
                self.data = bytearray(data)

            def recv(self, n):
                out = bytes(self.data[:n])
                del self.data[:n]
                return out

        for rate, channels in ((0, 2), (48000, 0)):
            with self.assertRaises(SystemExit):
                panel._listen(FakeSock(struct.pack("<4I", panel.AUDIO, rate, channels, 16)), "out.wav", 0.1)


class ShotTest(unittest.TestCase):
    def shot(self, actions, redraws=1):
        # The initial frame is already quiet when the command releases the finger.
        frames = panel.Frames(None)
        frames.start = Mock()
        frames.last = (1, 1, 1, b"old!")
        now = 10.0
        waits = []

        def advance(seconds):
            nonlocal now
            now += seconds

        def wait(timeout):
            if len(waits) < redraws:
                timeout = min(timeout, 0.1)
                frames.last = (1, 1, 2, b"new!")
                frames.at = now + timeout
            waits.append(timeout)
            advance(timeout)

        with patch.object(panel, "Frames", return_value=frames), patch.object(panel, "time") as clock, \
             patch.object(frames.cond, "wait", wait), patch.object(panel, "write_png") as png:
            clock.monotonic.side_effect = clock.time.side_effect = lambda: now
            clock.sleep.side_effect = advance
            panel._run_panel(Mock(), actions + [("shot", "out.png")])
        return png.call_args.args[-1], sum(waits)

    def test_waits_for_a_redraw_after_release(self):
        pixels, waited = self.shot([("hold", 0.5, 0.5, 2)])
        self.assertEqual(pixels, b"new!")
        self.assertAlmostEqual(waited, 0.1 + 1.5)

    def test_no_redraw_and_already_quiet_shots(self):
        tap = ("tap", 0.5, 0.5)
        self.assertEqual(self.shot([tap], redraws=0), (b"old!", 1.5))
        self.assertEqual(self.shot([tap, ("sleep", 2)]), (b"old!", 0))
        self.assertEqual(self.shot([]), (b"old!", 0))

    def test_continuous_redraws_stop_at_the_deadline(self):
        pixels, waited = self.shot([("key", "home")], redraws=50)
        self.assertEqual(pixels, b"new!")
        self.assertAlmostEqual(waited, 3.0)


if __name__ == "__main__":
    unittest.main()
