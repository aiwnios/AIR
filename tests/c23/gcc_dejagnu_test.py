#!/usr/bin/env python3
"""Selector safety unit tests; the functional test requires pinned GCC and runtest."""

from pathlib import Path
import tempfile
import unittest
import gcc_dejagnu as runner


class Select(unittest.TestCase):
    def test_native_resource_package(self):
        with tempfile.TemporaryDirectory() as d:
            base = Path(d)
            cc = base / "aircc"
            with self.assertRaisesRegex(RuntimeError, r"missing .*stdarg.h.*--include-dir"):
                runner.native_resources(cc, None)
            headers = Path(__file__).resolve().parents[2] / "tools/c23/frontend/include"
            root, fingerprints = runner.native_resources(cc, headers)
            self.assertEqual(root, headers)
            self.assertEqual(fingerprints["stdarg.h"], runner.audit.digest(headers / "stdarg.h"))
            (base / "air-c23-include").symlink_to(headers, target_is_directory=True)
            self.assertEqual(runner.native_resources(cc, None), (root, fingerprints))

    def test_exact_compile_and_vetted_execution(self):
        with tempfile.TemporaryDirectory() as d:
            suite = Path(d)
            (suite / "gcc.dg").mkdir()
            (suite / "c-c++-common").mkdir()
            fixture = suite / "gcc.dg"
            (fixture / "c23-probe.c").write_text("/* { dg-do compile } */\n")
            (fixture / "bitint-run.c").write_text("/* { dg-do run } */\n")
            (fixture / "c23-no-action.c").touch()
            selected, excluded = runner.select(suite, "c23-compile", [])
            self.assertEqual(selected, ["c23-probe.c"])
            self.assertEqual(excluded, ["bitint-run.c", "c23-no-action.c"])
            with self.assertRaises(RuntimeError):
                runner.select(suite, "custom-compile", ["bitint-run.c"])
            with self.assertRaises(RuntimeError):
                runner.select(suite, "custom-compile", ["missing.c"])
            for name in runner.VETTED_RUN:
                (fixture / name).write_text("/* { dg-do run } */\n")
            self.assertEqual(
                runner.select(suite, "vetted-run", [])[0], list(runner.VETTED_RUN)
            )
            (suite / "c-c++-common" / "c23-probe.c").touch()
            with self.assertRaises(RuntimeError):
                runner.select(suite, "custom-compile", ["c23-probe.c"])

    def test_profile_shards_and_explicit_actions(self):
        with tempfile.TemporaryDirectory() as d:
            suite = Path(d)
            dg = suite / "gcc.dg"
            dg.mkdir()
            (dg / "dg.exp").touch()
            cases = {
                "c23-a.c": "compile",
                "c23-b.c": "run",
                "c2x-c.c": "preprocess",
                "c2x-d.c": "compile",
                "bitint-e.c": "assemble",
            }
            for name, action in cases.items():
                (dg / name).write_text(f"/* {{ dg-do {action} }} */")
            args = (suite, "standards-compile", [])
            first = runner.profile_selection(*args, (1, 2))
            second = runner.profile_selection(*args, (2, 2))
            self.assertEqual(first[0], ["bitint-e.c", "c2x-c.c"])
            self.assertEqual(second[0], ["c23-a.c", "c2x-d.c"])
            self.assertEqual(first[1], ["c23-b.c"])
            self.assertEqual(first[4]["profile_eligible_by_prefix"]["c2x-"], 2)
            with self.assertRaises(RuntimeError):
                runner.profile_selection(suite, "standards-compile", ["c23-b.c"], (1, 1))
            self.assertEqual(
                runner.profile_selection(suite, "standards-execute", [], (1, 1))[0],
                ["c23-b.c"],
            )
            torture = suite / "gcc.c-torture/execute"
            torture.mkdir(parents=True)
            (torture / "execute.exp").touch()
            (torture / "ordinary.c").touch()
            self.assertEqual(
                runner.profile_selection(suite, "c-torture-execute", [], (1, 1))[0],
                ["ordinary.c"],
            )


if __name__ == "__main__":
    unittest.main()
