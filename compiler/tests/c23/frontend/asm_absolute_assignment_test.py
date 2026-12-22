#!/usr/bin/env python3
"""Ordinary assembler assignments must not be mistaken for location snapshots."""
import os
from pathlib import Path
import subprocess as sp
import tempfile
import unittest

CC = os.environ.get("AIR_C23_FRONTEND")
SOURCE = """\
int f(void){ __asm__("foo = 123\\n\\tbar = -1"); return 0; }
int main(void){ return f(); }
"""


@unittest.skipUnless(CC, "set AIR_C23_FRONTEND to the standalone frontend or aircc")
class AsmAbsoluteAssignmentTests(unittest.TestCase):
    def test_absolute_assignment_lowers(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "asm.c"
            path.write_text(SOURCE)
            run = sp.run([CC, "--emit-air-asm", "-o", "/dev/null", path],
                         capture_output=True, text=True, timeout=60)
        self.assertEqual(run.returncode, 0, run.stderr)
        self.assertNotIn("location snapshot", run.stderr)


if __name__ == "__main__":
    unittest.main()
