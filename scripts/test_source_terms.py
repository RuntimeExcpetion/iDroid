# SPDX-License-Identifier: GPL-3.0-or-later
"""Tests of scripts/source-terms.py's comment parsing."""

import importlib.util
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

spec = importlib.util.spec_from_file_location(
    "source_terms", Path(__file__).resolve().parent / "source-terms.py")
source_terms = importlib.util.module_from_spec(spec)
spec.loader.exec_module(source_terms)


class Terms(unittest.TestCase):
    def test_block_with_unstarred_blank_line(self):
        for opening in ("/* ", "/*\n * "):
            with self.subTest(opening=opening):
                text = (
                    opening + "Copyright 2024 Example\n"
                    "\n"
                    " * Permission is granted.\n"
                    " * Keep this notice.\n"
                    " */\n"
                    "#define EXTRA 1\n"
                    "int x;\n"
                )
                self.assertEqual(source_terms.terms(text), (
                    "Copyright 2024 Example\n\nPermission is granted.\nKeep this notice.",
                    "permission is granted. keep this notice."))

    def test_block_ends_before_code_on_same_line(self):
        text = ("/* Copyright 2024 Example\n"
                " * Permission is granted. **/ int value; /* unrelated */\n")
        self.assertEqual(source_terms.terms(text), (
            "Copyright 2024 Example\nPermission is granted.", "permission is granted."))

    def test_identical_blocks_before_different_macros_are_grouped(self):
        block = "/* Copyright 2024 Example\n * Permission is granted.\n */\n"
        with tempfile.TemporaryDirectory() as root:
            paths = []
            for name in ("AAA", "BBB"):
                path = Path(root) / (name + ".c")
                path.write_text(block + "#define %s 1\n" % name, encoding="utf-8")
                paths.append(str(path))
            output = subprocess.check_output(
                [sys.executable, source_terms.__file__, root],
                input="\n".join(paths), text=True)
        self.assertEqual(output, "--- AAA.c and 1 more\n"
                         "Copyright 2024 Example\nPermission is granted.\n\n")

    def test_notice_followed_by_terms_without_blank_line(self):
        text = (
            "/* Copyright (c) 2024 Example\n"
            " * Permission is hereby granted, free of charge, to any person\n"
            " * obtaining a copy of this software.\n"
            " */\n"
            "int x;\n"
        )
        found = source_terms.terms(text)
        self.assertIsNotNone(found)
        body, key = found
        self.assertIn("Copyright (c) 2024 Example", body)
        self.assertIn("permission is hereby granted", key)

    def test_wrapped_copyright_notice_still_skipped(self):
        text = (
            "// Copyright (c) 2024 Example Authors\n"
            "// and contributors\n"
            "//\n"
            "// Redistribution and use in source and binary forms are permitted.\n"
        )
        found = source_terms.terms(text)
        self.assertIsNotNone(found)
        self.assertNotIn("contributors", found[1])

    def test_notice_starting_with_c_symbol(self):
        text = (
            "/* (C) 2024 Fixture Authors\n"
            " * Permission to share this synthetic fixture is granted.\n"
            " */\n"
            "int x;\n"
        )
        self.assertEqual(source_terms.terms(text), (
            "(C) 2024 Fixture Authors\n"
            "Permission to share this synthetic fixture is granted.",
            "permission to share this synthetic fixture is granted."))

    def test_copyright_symbol_starts_a_notice(self):
        notice = "© 2024 Fixture Authors"
        grant = "Permission to share this fixture is granted."
        for text in (f"// {notice}\n// {grant}\n", f"/* {notice}\n * {grant}\n */\n"):
            with self.subTest(text=text):
                self.assertEqual(source_terms.terms(text), (f"{notice}\n{grant}", grant.lower()))

    def test_later_copyright_clause_keeps_c_symbol_notice(self):
        text = (
            "/* (C) 2024 Fixture Authors\n"
            " * Permission to share this synthetic fixture is granted.\n"
            " * Retain this copyright notice and permission.\n"
            " */\n"
            "int x;\n"
        )
        self.assertEqual(source_terms.terms(text), (
            "(C) 2024 Fixture Authors\n"
            "Permission to share this synthetic fixture is granted.\n"
            "Retain this copyright notice and permission.",
            "permission to share this synthetic fixture is granted. "
            "retain this copyright notice and permission."))

    def test_c_expression_does_not_hide_later_notice(self):
        text = (
            "int y = (c) 0;\n"
            "/* cast (c) 0 to int */\n"
            "/* (C) 2024 Fixture Authors\n"
            " * Permission to share this synthetic fixture is granted.\n"
            " */\n"
        )
        self.assertEqual(source_terms.terms(text), (
            "(C) 2024 Fixture Authors\n"
            "Permission to share this synthetic fixture is granted.",
            "permission to share this synthetic fixture is granted."))

    def test_unstarred_block_c_symbol_notice(self):
        text = (
            "/*\n"
            "(C) 2024 Fixture Authors\n"
            "Permission to share this synthetic fixture is granted.\n"
            "*/\n"
        )
        self.assertEqual(source_terms.terms(text), (
            "(C) 2024 Fixture Authors\n"
            "Permission to share this synthetic fixture is granted.",
            "permission to share this synthetic fixture is granted."))


class ExtraTermsTest(unittest.TestCase):
    def test_spdx_header_skips_notice(self):
        notice = "// Copyright 2020 Example\n// Permission is hereby granted.\n"
        self.assertIsNotNone(source_terms.terms(notice))
        self.assertIsNone(source_terms.terms("// SPDX-License-Identifier: MIT\n" + notice))

    def test_same_terms_share_one_key(self):
        a = "// Copyright 2020 A\n// Permission is hereby granted, free of charge.\n"
        b = "/* Copyright 2021 B\n * Permission is hereby granted, free of charge.\n */\n"
        self.assertEqual(source_terms.terms(a)[1], source_terms.terms(b)[1])

    def test_different_terms_do_not_share_key(self):
        a = "// Copyright 2020 A\n// Permission is hereby granted.\n"
        b = "// Copyright 2020 A\n// Redistribution is permitted.\n"
        self.assertNotEqual(source_terms.terms(a)[1], source_terms.terms(b)[1])

    def test_hash_and_semicolon_comments(self):
        a = "# Copyright 2022 Script\n# Permission is granted to use this.\n"
        self.assertIn("Permission is granted", source_terms.terms(a)[0])
        b = "; Copyright 2022 Lisp\n; Permission is granted to use this.\n"
        self.assertIsNotNone(source_terms.terms(b))


class CliTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)

    def write(self, rel, text):
        path = self.root / rel
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text, encoding="utf-8")
        return path

    def test_groups_identical_terms_and_strips_root(self):
        body = "// Copyright 2020 X\n// Permission is hereby granted.\n"
        a = self.write("src/a.c", body)
        b = self.write("src/b.c", body)
        c = self.write(
            "src/c.c",
            "// SPDX-License-Identifier: MIT\n// Copyright 2020 Z\n// Permission is hereby granted.\n",
        )
        proc = subprocess.run(
            [sys.executable, source_terms.__file__, str(self.root)],
            input=f"{a}\n{b}\n{c}\n",
            capture_output=True,
            text=True,
        )
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(proc.stdout.count("--- "), 1)
        self.assertIn("--- src/a.c and 1 more", proc.stdout)
        self.assertIn("Permission is hereby granted.", proc.stdout)
        self.assertNotIn("c.c", proc.stdout)

    def test_relative_path_without_root_uses_mesa_prefix(self):
        body = "// Copyright 2020 X\n// Permission is granted.\n"
        a = self.write("mesa/src/mesa/a.c", body)
        b = self.write("notmesa/src/b.c", body)
        for path, shown in ((a, "src/mesa/a.c"), (a.relative_to(self.root), "src/mesa/a.c"),
                            (b.relative_to(self.root), "notmesa/src/b.c")):
            with self.subTest(path=path):
                output = subprocess.check_output(
                    [sys.executable, source_terms.__file__],
                    input=f"{path}\n", text=True, cwd=self.root,
                )
                self.assertEqual(output.splitlines()[0], f"--- {shown}")

    def test_explicit_root_keeps_mesa_inside_the_tree(self):
        a = self.write("mesa/src/a.c", "// Copyright 2020 X\n// Permission is granted.\n")
        output = subprocess.check_output(
            [sys.executable, source_terms.__file__, str(self.root)],
            input=f"{a}\n", text=True,
        )
        self.assertEqual(output.splitlines()[0], "--- mesa/src/a.c")

    def test_missing_file_is_skipped(self):
        proc = subprocess.run(
            [sys.executable, source_terms.__file__],
            input=f"{self.root / 'nope.c'}\n",
            capture_output=True,
            text=True,
        )
        self.assertEqual(proc.returncode, 0)
        self.assertEqual(proc.stdout, "")

    def test_blank_input_produces_nothing(self):
        proc = subprocess.run(
            [sys.executable, source_terms.__file__],
            input="\n\n",
            capture_output=True,
            text=True,
        )
        self.assertEqual(proc.returncode, 0)
        self.assertEqual(proc.stdout, "")


if __name__ == "__main__":
    unittest.main()
