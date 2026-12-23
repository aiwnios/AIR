#!/usr/bin/env python3
"""A member alignment at or above 2^29 must not wrap the bit alignment.

types.c computed the bit alignment as a*8 in 32 bits.  For a >= 2^29 the
product wraps to zero and roundup() divides by it.
"""
import os
from pathlib import Path
import subprocess as sp
import tempfile
import unittest

CC = os.environ.get("AIR_C23_FRONTEND")
SOURCE = """\
struct S { char c; int x __attribute__((aligned(0x20000000))); };
int probe(void){ return (int)sizeof(struct S); }
"""


@unittest.skipUnless(CC, "set AIR_C23_FRONTEND to the standalone frontend or aircc")
class AlignmentRoundingTests(unittest.TestCase):
    def test_huge_member_alignment_does_not_divide_by_zero(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "align.c"
            path.write_text(SOURCE)
            run = sp.run([CC, "-fsyntax-only", path], capture_output=True,
                         text=True, timeout=60)
        # The record is far too large, so an error is expected: what must
        # never happen is a trap or a sanitizer report from roundup(x, 0).
        self.assertEqual(run.returncode, 1, run.stderr)
        self.assertNotIn("runtime error", run.stderr)
        self.assertNotIn("division by zero", run.stderr)


if __name__ == "__main__":
    unittest.main()
