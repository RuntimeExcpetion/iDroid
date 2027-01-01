# SPDX-License-Identifier: GPL-3.0-or-later
"""Exercise the Camera2 stream smoke test without Android or a camera socket."""
import contextlib
import importlib.util
import io
import json
from pathlib import Path
import struct
import unittest
from unittest.mock import call, patch


STREAM_PATH = Path(__file__).resolve().parents[2] / "spikes/camera/test-stream.py"


def load_stream():
    spec = importlib.util.spec_from_file_location("idroid_camera_stream", STREAM_PATH)
    module = importlib.util.module_from_spec(spec)
    with patch("subprocess.check_output") as inventory, patch("subprocess.Popen") as link:
        spec.loader.exec_module(module)
        inventory.assert_not_called()
        link.assert_not_called()
    return module


stream = load_stream()


class StreamProcess:
    def __init__(self, shots):
        self.stdin = io.BytesIO()
        frames = [(0, timestamp) for timestamp in range(1, 7)]
        frames += [(1, 6) for _ in range(shots)]
        frames += [(0, timestamp) for timestamp in range(7, 11)]
        self.stdout = io.BytesIO(struct.pack("<4I", 2, 2, 2, 2) + b"".join(
            struct.pack("<BQ", kind, timestamp) + bytes(6) for kind, timestamp in frames))
        self.terminated = False

    def __enter__(self):
        return self

    def __exit__(self, *args):
        pass

    def terminate(self):
        self.terminated = True


class CameraStreamTest(unittest.TestCase):
    def test_import_never_reads_inventory_or_opens_a_socket(self):
        load_stream()

    def test_three_lenses_keep_their_wire_modes_and_order(self):
        inventory = {"Front Camera": {}, "Back Ultra Wide Camera": {}, "Back Camera": {}}
        self.assertEqual(stream.inventory_lenses(inventory), [
            ("Back Camera", 5), ("Back Ultra Wide Camera", 6), ("Front Camera", 7)])

    def test_ultra_wide_only_is_a_usable_inventory(self):
        self.assertEqual(stream.inventory_lenses({"Back Ultra Wide Camera": {}}),
                         [("Back Ultra Wide Camera", 6)])

    def test_front_and_rear_keep_the_existing_selection(self):
        self.assertEqual(stream.inventory_lenses({"Front Camera": {}, "Back Camera": {}}),
                         [("Back Camera", 5), ("Front Camera", 7)])
        self.assertEqual(stream.inventory_lenses({"Front Camera": {}}), [("Front Camera", 7)])
        self.assertEqual(stream.inventory_lenses({"Back Camera": {}}), [("Back Camera", 5)])

    def test_empty_or_unknown_inventory_has_no_streams(self):
        self.assertEqual(stream.inventory_lenses({}), [])
        self.assertEqual(stream.inventory_lenses({"Back Dual Wide Camera": {}}), [])

    def run_main(self, inventory, argv, expected_lenses, shots, package="dev.idroid.panel"):
        run_as = ["adb", "shell", "-T", "run-as", package]
        with patch.object(stream.subprocess, "check_output", return_value=json.dumps(inventory).encode()) as read, \
             patch.object(stream, "check_stream") as check:
            stream.main(argv)
        read.assert_called_once_with([*run_as, "cat", "files/camera-capabilities.json"])
        self.assertEqual(check.call_args_list,
                         [call(run_as, name, mode, shots) for name, mode in expected_lenses])

    def test_default_run_checks_all_three_and_reopens_the_first(self):
        self.run_main({"Back Camera": {}, "Back Ultra Wide Camera": {}, "Front Camera": {}}, [],
                      [("Back Camera", 5), ("Back Ultra Wide Camera", 6),
                       ("Front Camera", 7), ("Back Camera", 5)], 1)

    def test_burst_and_custom_package_keep_existing_behavior(self):
        self.run_main({"Back Camera": {}, "Front Camera": {}},
                      ["--burst", "--package", "dev.idroid.test"],
                      [("Back Camera", 5), ("Front Camera", 7), ("Back Camera", 5)],
                      2, package="dev.idroid.test")

    def test_ultra_wide_only_is_checked_and_reopened(self):
        self.run_main({"Back Ultra Wide Camera": {}}, [],
                      [("Back Ultra Wide Camera", 6), ("Back Ultra Wide Camera", 6)], 1)

    def test_front_only_reopens_the_front_stream(self):
        self.run_main({"Front Camera": {}}, [],
                      [("Front Camera", 7), ("Front Camera", 7)], 1)

    def test_no_inventory_exits_without_opening_a_stream(self):
        with patch.object(stream.subprocess, "check_output", return_value=b"{}"), \
             patch.object(stream, "check_stream") as check, contextlib.redirect_stderr(io.StringIO()) as error:
            with self.assertRaises(SystemExit) as caught:
                stream.main([])
        self.assertEqual(caught.exception.code, 0)
        self.assertIn("No front, rear or ultra wide YUV camera", error.getvalue())
        check.assert_not_called()

    def test_ultra_wide_uses_existing_single_and_burst_capture_commands(self):
        run_as = ["adb", "shell", "-T", "run-as", "dev.idroid.panel"]
        for shots in (1, 2):
            with self.subTest(shots=shots):
                process = StreamProcess(shots)
                with patch.object(stream.subprocess, "Popen", return_value=process) as open_link, \
                     contextlib.redirect_stdout(io.StringIO()) as output:
                    stream.check_stream(run_as, "Back Ultra Wide Camera", 6, shots)
                open_link.assert_called_once_with(
                    [*run_as, "toybox", "nc", "-W", "8", "-U", "files/camera.sock"],
                    stdin=stream.subprocess.PIPE, stdout=stream.subprocess.PIPE)
                self.assertEqual(process.stdin.getvalue(), b"\x06" + b"\x01" * shots)
                self.assertTrue(process.terminated)
                self.assertIn(f"10 previews at 2 × 2, {shots} still(s)", output.getvalue())


if __name__ == "__main__":
    unittest.main()
