#!/usr/bin/env python3
"""vector_size() on a nested zero-length array must not divide by zero.

apply_vector128() divided UINT_MAX by the transformed element size without
checking it for zero; a zero-length inner array produces exactly that.
"""
import os
from pathlib import Path
import subprocess as sp
import tempfile
import unittest

CC = os.environ.get("AIR_C23_FRONTEND")
SOURCE = """\
typedef int A[3][0];
typedef A B __attribute__((vector_size(16)));
int p(void){ return (int)sizeof(B); }
"""


@unittest.skipUnless(CC, "set AIR_C23_FRONTEND to the standalone frontend or aircc")
class VectorZeroArrayTests(unittest.TestCase):
    def test_zero_size_element_does_not_divide_by_zero(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "vec0.c"
            path.write_text(SOURCE)
            run = sp.run([CC, "-fsyntax-only", path], capture_output=True,
                         text=True, timeout=60)
        self.assertEqual(run.returncode, 0, run.stderr)
        self.assertNotIn("runtime error", run.stderr)
        self.assertNotIn("division by zero", run.stderr)


if __name__ == "__main__":
    unittest.main()
