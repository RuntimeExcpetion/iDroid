# SPDX-License-Identifier: GPL-3.0-or-later

from __future__ import annotations

import contextlib
import importlib.util
import io
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

SCRIPT = Path(__file__).resolve().parent / "abi-compare.py"
SPEC = importlib.util.spec_from_file_location("abi_compare", SCRIPT)
abi_compare = importlib.util.module_from_spec(SPEC)
sys.modules[SPEC.name] = abi_compare
SPEC.loader.exec_module(abi_compare)


class RecordTest(unittest.TestCase):
    def test_records_parse_pairs_and_ignore_blank_lines(self):
        with tempfile.TemporaryDirectory() as d:
            p = Path(d) / "r.txt"
            p.write_text("a: 1\n\nb: two: words\nend: reached\n", encoding="utf-8")
            self.assertEqual(
                abi_compare.records(p),
                [("a", "1"), ("b", "two: words"), ("end", "reached")],
            )

    def test_missing_record_is_none(self):
        self.assertIsNone(abi_compare.records("/nonexistent/record.txt"))

    def test_record_error_missing(self):
        self.assertEqual(abi_compare.record_error(None), "is missing")

    def test_record_error_duplicate_key(self):
        rows = [("a", "1"), ("a", "2"), ("end", "reached")]
        self.assertIn("duplicate record key", abi_compare.record_error(rows))

    def test_record_error_missing_end(self):
        self.assertIn("does not end", abi_compare.record_error([("a", "1")]))
        self.assertIn("does not end", abi_compare.record_error([]))
        self.assertIn("does not end", abi_compare.record_error([("a", "1"), ("end", "no")]))

    def test_valid_record(self):
        self.assertIsNone(abi_compare.record_error([("a", "1"), ("end", "reached")]))


class DeviationsTest(unittest.TestCase):
    def write(self, text):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        p = Path(tmp.name) / "deviations.txt"
        p.write_text(text, encoding="utf-8")
        return p

    def test_parses_comments_and_fields(self):
        p = self.write("# comment\n\ntest | key | value | because\n")
        self.assertEqual(
            abi_compare.deviations(p),
            {"test": {"key": ("value", "because")}},
        )

    def test_bad_line_exits(self):
        p = self.write("test | key | value\n")
        with self.assertRaises(SystemExit) as cm:
            abi_compare.deviations(p)
        self.assertIn("not 'test | key | value | why'", str(cm.exception.code))

    def test_duplicate_deviation_key_exits(self):
        p = self.write("test | key | a | why\ntest | key | b | why2\n")
        with self.assertRaises(SystemExit) as cm:
            abi_compare.deviations(p)
        self.assertIn("listed twice", str(cm.exception.code))


class CompareTest(unittest.TestCase):
    def expected(self):
        return [("a", "1"), ("b", "2"), ("end", "reached")]

    def test_identical_records_pass(self):
        wrong, used = abi_compare.compare("t", self.expected(), list(self.expected()), {})
        self.assertEqual(wrong, [])
        self.assertEqual(used, [])

    def test_missing_expected_record(self):
        wrong, _ = abi_compare.compare("t", None, self.expected(), {})
        self.assertIn("no record of XNU's is kept", wrong[0])

    def test_empty_actual_record(self):
        wrong, _ = abi_compare.compare("t", self.expected(), [], {})
        self.assertEqual(wrong, ["it recorded nothing (did it run?)"])

    def test_key_mismatch_shows_diff(self):
        got = [("a", "1"), ("c", "3"), ("end", "reached")]
        wrong, _ = abi_compare.compare("t", self.expected(), got, {})
        self.assertIn("it recorded other keys", wrong[0])
        self.assertTrue(any("-b: 2" in line for line in wrong))
        self.assertTrue(any("+c: 3" in line for line in wrong))

    def test_value_mismatch_is_reported(self):
        got = [("a", "1"), ("b", "9"), ("end", "reached")]
        wrong, used = abi_compare.compare("t", self.expected(), got, {})
        self.assertEqual(wrong, ["b: XNU '2', here '9'"])
        self.assertEqual(used, [])

    def test_listed_deviation_with_matching_value_is_used(self):
        got = [("a", "1"), ("b", "9"), ("end", "reached")]
        wrong, used = abi_compare.compare("t", self.expected(), got, {"b": ("9", "why")})
        self.assertEqual(wrong, [])
        self.assertEqual(used, ["b: XNU '2', here '9' (why)"])

    def test_stale_deviation_when_answers_match_xnu(self):
        wrong, _ = abi_compare.compare("t", self.expected(), self.expected(), {"b": ("9", "why")})
        self.assertIn("listed as a deviation", wrong[0])

    def test_deviation_with_third_value_is_reported(self):
        got = [("a", "1"), ("b", "8"), ("end", "reached")]
        wrong, _ = abi_compare.compare("t", self.expected(), got, {"b": ("9", "why")})
        self.assertIn("the deviation listed '9'", wrong[0])

    def test_deviation_for_unknown_key_is_reported(self):
        wrong, _ = abi_compare.compare("t", self.expected(), self.expected(), {"z": ("1", "why")})
        self.assertIn("records no such key", wrong[0])

    def test_invalid_expected_record_is_reported(self):
        wrong, _ = abi_compare.compare("t", [("a", "1")], [("a", "1")], {})
        self.assertIn("does not end with 'end: reached'", wrong[0])


class MainTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        (self.root / "expected").mkdir()
        (self.root / "got").mkdir()
        self.write("expected/t.txt", "a: 1\nend: reached\n")
        self.write("got/t.txt", "a: 1\nend: reached\n")

    def write(self, rel, text):
        p = self.root / rel
        p.write_text(text, encoding="utf-8")
        return p

    def run_cli(self, *args):
        proc = subprocess.run(
            [sys.executable, str(SCRIPT), *map(str, args)],
            capture_output=True,
            text=True,
        )
        return proc

    def test_compare_pass(self):
        proc = self.run_cli(self.root / "expected", self.root / "got", "t")
        self.assertEqual(proc.returncode, 0)
        self.assertIn("ok      abi t", proc.stdout)

    def test_compare_fail(self):
        self.write("got/t.txt", "a: 2\nend: reached\n")
        proc = self.run_cli(self.root / "expected", self.root / "got", "t")
        self.assertEqual(proc.returncode, 1)
        self.assertIn("FAILED  abi t", proc.stdout)
        self.assertIn("not XNU's", proc.stdout)

    def test_deviations_file_applied(self):
        self.write("got/t.txt", "a: 2\nend: reached\n")
        dev = self.write("dev.txt", "t | a | 2 | explained\n")
        proc = self.run_cli("--deviations", dev, self.root / "expected", self.root / "got", "t")
        self.assertEqual(proc.returncode, 0)
        self.assertIn("1 listed deviations", proc.stdout)
        self.assertIn("deviation: a:", proc.stdout)

    def test_all_flags_extra_deviation_test(self):
        dev = self.write("dev.txt", "t | a | 2 | explained\nother | a | 2 | why\n")
        proc = self.run_cli("--all", "--deviations", dev, self.root / "expected", self.root / "got", "t")
        self.assertEqual(proc.returncode, 1)
        self.assertIn("no such test", proc.stdout)

    def test_all_ignores_deviation_entries_for_tests_present(self):
        dev = self.write("dev.txt", "t | a | 2 | explained\n")
        proc = self.run_cli("--all", "--deviations", dev, self.root / "expected", self.root / "got", "t")
        self.assertEqual(proc.returncode, 1)  # the deviation is stale because got matched XNU
        self.assertNotIn("no such test", proc.stdout)
        self.assertIn("listed as a deviation", proc.stdout)

    def test_kernel_name_in_message(self):
        self.write("got/t.txt", "a: 2\nend: reached\n")
        proc = self.run_cli("--kernel", "ikernel", self.root / "expected", self.root / "got", "t")
        self.assertIn("records of ikernel are not XNU's", proc.stdout)

    def test_malformed_records_fail_validation_and_comparison(self):
        for line in ("name", "name:value", ": value"):
            with self.subTest(line=line):
                bad = self.write("got/t.txt", f"a: 1\n{line}\nend: reached\n")
                proc = self.run_cli("--check-record", bad)
                self.assertEqual(proc.returncode, 1)
                self.assertIn(f"{bad}:2:", proc.stderr)
                proc = self.run_cli(self.root / "expected", self.root / "got", "t")
                self.assertEqual(proc.returncode, 1)
                self.assertIn(f"{bad}:2:", proc.stdout)

    def test_empty_value_is_a_record(self):
        path = self.write("empty.txt", "name: \nend: reached\n")
        self.assertEqual(self.run_cli("--check-record", path).returncode, 0)

    def test_check_record_command(self):
        good = self.write("good.txt", "a: 1\nend: reached\n")
        bad = self.write("bad.txt", "a: 1\n")
        self.assertEqual(self.run_cli("--check-record", good).returncode, 0)
        proc = self.run_cli("--check-record", bad)
        self.assertEqual(proc.returncode, 1)
        self.assertIn("does not end with", proc.stderr)
        proc = self.run_cli("--check-record", self.root / "missing.txt")
        self.assertEqual(proc.returncode, 1)
        self.assertIn("is missing", proc.stderr)


if __name__ == "__main__":
    unittest.main()
