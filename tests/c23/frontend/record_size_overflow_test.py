#!/usr/bin/env python3
"""Rounding a near-4 GiB record up to its alignment must not wrap to zero."""
import os
from pathlib import Path
import subprocess as sp
import tempfile
import unittest

CC = os.environ.get("AIR_C23_FRONTEND")
SOURCE = """\
struct S { _Alignas(16) char c; char a[0xfffffffe]; };
int main(void){ return sizeof(struct S) != 0; }
"""


@unittest.skipUnless(CC, "set AIR_C23_FRONTEND to the standalone frontend or aircc")
class RecordSizeOverflowTests(unittest.TestCase):
    def test_record_size_does_not_wrap(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "big.c"
            path.write_text(SOURCE)
            run = sp.run([CC, "-fsyntax-only", path], capture_output=True, text=True, timeout=60)
        self.assertEqual(run.returncode, 1)
        self.assertIn("record too large", run.stderr)
        self.assertNotIn("inconsistent shared layout", run.stderr)


if __name__ == "__main__":
    unittest.main()
