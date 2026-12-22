#!/usr/bin/env python3
"""A GNU linemarker without a filename still resets the system-header flag."""
import os
from pathlib import Path
import subprocess as sp
import tempfile
import unittest

CC = os.environ.get("AIR_C23_FRONTEND")
SOURCE = """\
# 1 "sys.h" 1 3
#define X defined(Y)
#if X
#endif
# 5
#if X
#endif
"""


@unittest.skipUnless(CC, "set AIR_C23_FRONTEND to the standalone frontend or aircc")
class LinemarkerSystemTests(unittest.TestCase):
    def test_marker_without_name_clears_system_header(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "mark.i"
            path.write_text(SOURCE)
            run = sp.run([CC, "-E", "-Wexpansion-to-defined", path],
                         capture_output=True, text=True, timeout=60)
        self.assertEqual(run.returncode, 0, run.stderr)
        warnings = [line for line in run.stderr.splitlines() if "expansion-to-defined" in line]
        self.assertEqual(len(warnings), 1, run.stderr)


if __name__ == "__main__":
    unittest.main()
