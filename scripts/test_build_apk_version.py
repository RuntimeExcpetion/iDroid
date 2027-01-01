# SPDX-License-Identifier: GPL-3.0-or-later
"""Check the versions build-apk.sh gives Gradle with and without Git history."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


class ApkVersion(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name).resolve()
        (self.root / "scripts").mkdir()
        shutil.copy(Path(__file__).with_name("build-apk.sh"), self.root / "scripts")
        tools = self.root / "tools"
        tools.mkdir()
        # Stop after the versions are written, before the native build inputs are needed.
        ls = tools / "ls"
        ls.write_text("#!/bin/sh\nexit 0\n")
        ls.chmod(0o755)
        (self.root / "sdk").mkdir()
        for name in ("dirname", "sed", "rm", "mkdir", "head", "git"):
            (tools / name).symlink_to(shutil.which(name))
        self.env = dict(PATH=str(tools), HOME=str(self.root), ANDROID_HOME=str(self.root / "sdk"),
                        GIT_CEILING_DIRECTORIES=str(self.root.parent), GIT_CONFIG_NOSYSTEM="1")

    def check_version(self, name, code, **overrides):
        done = subprocess.run(["/bin/sh", "scripts/build-apk.sh"], cwd=self.root,
                              env={**self.env, **overrides}, capture_output=True, text=True,
                              timeout=30)
        self.assertNotEqual(done.returncode, 0, done.stdout + done.stderr)
        written = (self.root / "build/apk/version.properties").read_text()
        self.assertEqual(written, f"name={name}\ncode={code}\n")

    def test_source_archive(self):
        self.check_version("0.0-unknown", "1")

    def test_missing_git(self):
        (Path(self.env["PATH"]) / "git").unlink()
        self.check_version("0.0-unknown", "1")

    def test_name_override(self):
        self.check_version("preview", "1", VERSION_NAME="preview")

    def test_code_override(self):
        self.check_version("0.0-unknown", "12", VERSION_CODE="12")

    def test_tagged_checkout(self):
        def git(*args):
            subprocess.run(["git", "-c", "user.name=Test", "-c", "user.email=test@example.org",
                            *args], cwd=self.root, env={**self.env, "PATH": os.environ["PATH"]},
                           check=True, capture_output=True, timeout=30)

        git("init")
        git("commit", "--allow-empty", "-m", "first")
        git("commit", "--allow-empty", "-m", "second")
        git("tag", "v0.3")
        self.check_version("0.3", "2")
        self.check_version("release", "23", VERSION_NAME="release", VERSION_CODE="23")


if __name__ == "__main__":
    unittest.main()
