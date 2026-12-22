#!/usr/bin/env python3
"""Exercise the exec audit, independently of any project or client compiler."""

from pathlib import Path
import shutil
import subprocess as sp
import tempfile
import unittest
import clean_project_gate as gate


class CompilerAudit(unittest.TestCase):
    def test_driver_roles(self):
        for args in (
            ["-c", "unit.c"],
            ["-S", "x.i"],
            ["-x", "c", "-"],
            ["-E", "-"],
            ["@args"],
            ["stub.ll", "a.o"],
        ):
            with self.subTest(args=args):
                self.assertTrue(
                    gate.forbidden("/usr/bin/x86_64-pc-linux-gnu-gcc", args)
                )
        self.assertFalse(gate.forbidden("/usr/bin/cc", ["a.o", "-lc", "-o", "a"]))
        self.assertFalse(gate.forbidden("/usr/bin/ld", ["a.o", "-lc", "-o", "a"]))
        self.assertTrue(gate.forbidden("/usr/lib/gcc/cc1", []))
        self.assertFalse(gate.forbidden("/usr/bin/as", ["-o", "a.o", "a.s"]))

    @unittest.skipUnless(
        shutil.which("strace") and shutil.which("cpp"),
        "Linux exec auditing needs strace and cpp",
    )
    def test_subprocess_provenance(self):
        with tempfile.TemporaryDirectory() as d:
            out = Path(d)
            (out / "traces").mkdir()
            (out / "invocations").mkdir()
            shim = out / "driver"
            shim.write_text("#!/bin/sh\nexec /usr/bin/true\n")
            shim.chmod(0o755)
            cmd = gate.mk_wrapper(out, shim, "target", [], True)
            self.assertEqual(sp.run([cmd], capture_output=True).returncode, 0)
            skipped = sp.run(
                [cmd, "-c", "input.c", "-o", str(out / "unit.o")], capture_output=True
            )
            self.assertEqual(skipped.returncode, 126, skipped.stderr)
            self.assertIn(b"no airc23-fe process", skipped.stderr)
            ir = out / "unused.ll"
            shim.write_text(f'#!/bin/sh\nprintf garbage > "{ir}"\n')
            cmd = gate.mk_wrapper(out, shim, "target", [], True)
            rejected = sp.run([cmd], capture_output=True)
            self.assertEqual(rejected.returncode, 126, rejected.stderr)
            self.assertIn(b"opened LLVM intermediate/tool", rejected.stderr)
            # This only runs cpp --version, no source is compiled. The use of a
            # hidden external preprocessor must be visible and fail closed.
            shim.write_text("#!/bin/sh\nexec cpp --version\n")
            cmd = gate.mk_wrapper(out, shim, "target", [], True)
            result = sp.run([cmd], capture_output=True)
            self.assertEqual(result.returncode, 126, result.stderr)
            recs = gate.records(out)
            bad = [x for x in recs if x["forbidden_children"]]
            self.assertEqual(len(bad), 3)
            self.assertTrue(
                any("cpp --version" in c for r in bad for c in r["forbidden_children"])
            )


if __name__ == "__main__":
    unittest.main()
