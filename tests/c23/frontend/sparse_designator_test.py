#!/usr/bin/env python3
"""Sparse designators must not materialize every skipped element."""
import os
from pathlib import Path
import resource
import subprocess as sp
import tempfile
import unittest

CC = os.environ.get("AIR_C23_FRONTEND")
INDEX = 10000000
SOURCE = "int a[] = {[%d] = 1};\nint main(void){return a[%d] != 1;}\n" % (INDEX, INDEX)


def limit_memory():
    limit = 256 * 1024 * 1024
    resource.setrlimit(resource.RLIMIT_AS, (limit, limit))


def sanitized():
    """The sanitizer runtime reserves terabytes of shadow address space."""
    try:
        out = sp.run(["ldd", CC], capture_output=True, text=True, timeout=10).stdout
    except OSError:
        return False
    return "libasan" in out or "libubsan" in out


@unittest.skipUnless(CC, "set AIR_C23_FRONTEND to the standalone frontend or aircc")
class SparseDesignatorTests(unittest.TestCase):
    def run_frontend(self, *options):
        if sanitized():
            self.skipTest("address-space limit is incompatible with sanitizer shadow memory")
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "sparse.c"
            path.write_text(SOURCE)
            return sp.run([CC, *options, path], capture_output=True, text=True,
                          timeout=120, preexec_fn=limit_memory)

    def test_large_designator_under_bounded_memory(self):
        run = self.run_frontend("-fsyntax-only")
        self.assertEqual(run.returncode, 0, run.stderr[-1000:])
        self.assertNotIn("out of memory", run.stderr)

    def test_large_designator_sets_array_size(self):
        run = self.run_frontend("--emit-cir", "-o", "-")
        self.assertEqual(run.returncode, 0, run.stderr[-1000:])
        self.assertIn("object @a size=%d " % (4 * (INDEX + 1)), run.stdout)


if __name__ == "__main__":
    unittest.main()
