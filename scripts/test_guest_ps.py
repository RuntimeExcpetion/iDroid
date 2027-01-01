# SPDX-License-Identifier: GPL-3.0-or-later
"""Exercise the device profiling scripts against Linux procfs, without running simpleperf."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


SCRIPTS = Path(__file__).resolve().parent


@unittest.skipUnless(Path("/proc/self/comm").exists(), "requires Linux procfs")
class GuestPsTest(unittest.TestCase):
    def test_named_guests(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            # Do not run a real profiler or invoke su. Record only which PID was requested.
            (root / "su").write_text('#!/bin/sh\nprintf "%s\\n" "$*" >> "$CALLS"\n')
            (root / "su").chmod(0o755)
            calls = root / "calls"
            env = {**os.environ, "PATH": directory + os.pathsep + os.defpath, "CALLS": str(calls)}
            for binary, name in (
                ("ikernel-fixture", "SpringBoard"),
                ("ikernel-fixture", "System Settings"),
                ("ikernel-fixture", "Guest ) Editor"),
                ("libikernel.so", "App Guest"),
            ):
                guest = root / binary
                shutil.copy2("/bin/sh", guest)
                # Linux takes comm from the invoked name, while /proc/PID/exe
                # resolves the link. This also works with read-only procfs.
                command = root / name
                command.symlink_to(guest)
                with self.subTest(binary=binary, name=name), subprocess.Popen(
                    [str(command), "-c",
                     'i=0; while [ "$i" -lt 130000 ]; do i=$((i+1)); done; echo ready; read -r ack'],
                    stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True
                ) as proc:
                    try:
                        self.assertEqual(proc.stdout.readline(), "ready\n")
                        stat = Path(f"/proc/{proc.pid}/stat").read_text().rsplit(") ", 1)[1].split()
                        row = f"{proc.pid} {name} cpu {stat[11]} thr {stat[17]}"
                        self.assertGreater(int(stat[11]), 0)
                        listed = subprocess.check_output(["sh", SCRIPTS / "guest-ps.sh"], text=True)
                        self.assertIn(row, listed.splitlines())
                        self.assertEqual(subprocess.check_output(
                            ["sh", SCRIPTS / "guest-ps.sh", name.split()[0] + " "], text=True), "")
                        calls.write_text("")
                        # A scan of every task on a busy host can take tens of seconds.
                        sampled = subprocess.run(["sh", SCRIPTS / "sample-guest.sh", name, "0", "1"],
                                                 env=env, capture_output=True, text=True, check=True, timeout=60)
                        self.assertEqual(sampled.stderr, "")
                        self.assertIn("sampling " + row, sampled.stdout.splitlines())
                        self.assertIn(f" -p {proc.pid} ", calls.read_text())
                    finally:
                        proc.stdin.close()


if __name__ == "__main__":
    unittest.main()
