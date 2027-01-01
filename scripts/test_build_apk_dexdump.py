# SPDX-License-Identifier: GPL-3.0-or-later
"""Check that build-apk.sh runs its hidden-API leak check on a Windows-shaped SDK.

The check reads the package's classes.dex back with the SDK's dexdump. Windows ships it as dexdump.exe,
so the script has to look for that name too; otherwise the check is skipped without a word.
"""
from pathlib import Path
import subprocess
import tempfile
import unittest
import zipfile

ROOT = Path(__file__).resolve().parents[1]
SCRIPT = ROOT / "scripts" / "build-apk.sh"


def gate_block():
    """The script's own lines that find dexdump and run the leak check."""
    lines = SCRIPT.read_text(encoding="utf-8").splitlines()
    start = next((i for i, line in enumerate(lines) if "dexdump" in line), None)
    if start is None:
        raise AssertionError("build-apk.sh: the dexdump check is not where this test expects it")
    for end in range(start, len(lines)):
        if lines[end] == "done" and lines[end - 1].strip() == "fi" and "leaked" in lines[end - 3]:
            return "\n".join(lines[start:end + 1])
    raise AssertionError("build-apk.sh: the dexdump check has no end")


class DexdumpGate(unittest.TestCase):
    def run_gate(self, names, secondary=False, leak=True):
        """Run the check with a build-tools directory holding `names`, each a stub dexdump."""
        with tempfile.TemporaryDirectory() as d:
            bt = Path(d, "sdk", "build-tools", "36.0.0")
            bt.mkdir(parents=True)
            for name in names:
                tool = bt / name
                tool.write_text('#!/bin/sh\ncat "$1"\n')
                tool.chmod(0o755)
            dexes = {"classes.dex": ""}
            if secondary:
                dexes["classes2.dex"] = ""
            if leak:
                dexes[max(dexes, key=len)] = "Class descriptor : Landroid/net/wifi/IWifiManager;\n"
            Path(d, "apk").mkdir()
            with zipfile.ZipFile(Path(d, "app.apk"), "w") as apk:
                for name, text in dexes.items():
                    apk.writestr(name, text)
                apk.writestr("resources.arsc", "")
            script = ("set -e\n"
                      "SDK=sdk\n"
                      "APK=app.apk\n"
                      "O=apk\n"
                      f"{gate_block()}\n"
                      'echo "gate passed"\n')
            done = subprocess.run(["sh", "-c", script], cwd=d, capture_output=True, text=True,
                                  timeout=30)
            return done.returncode, done.stdout + done.stderr

    def test_no_leak_passes(self):
        code, output = self.run_gate(["dexdump"], secondary=True, leak=False)
        self.assertEqual(code, 0, output)
        self.assertIn("gate passed", output)

    def test_secondary_dex_is_checked(self):
        code, output = self.run_gate(["dexdump"], secondary=True)
        self.assertEqual(code, 1, output)
        self.assertIn("compile-only hidden-api stub leaked into classes2.dex", output)

    def test_a_leaked_stub_fails_the_build_with_dexdump_exe(self):
        code, output = self.run_gate(["dexdump.exe"])
        self.assertEqual(code, 1, output)
        self.assertIn("compile-only hidden-api stub leaked", output)

    def test_a_leaked_stub_fails_the_build_with_dexdump(self):
        code, output = self.run_gate(["dexdump"])
        self.assertEqual(code, 1, output)
        self.assertIn("compile-only hidden-api stub leaked", output)

    def test_no_dexdump_skips_the_check(self):
        code, output = self.run_gate([])
        self.assertEqual(code, 0, output)
        self.assertIn("gate passed", output)


if __name__ == "__main__":
    unittest.main()
