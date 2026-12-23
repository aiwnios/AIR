#!/usr/bin/env python3
"""C-flavour atomic fetch_nand must lower as an atomic RMW, not a fence."""
import os
from pathlib import Path
import subprocess as sp
import tempfile
import unittest

CC = os.environ.get("AIR_C23_FRONTEND")
HEAD = "_Atomic unsigned x;\n"
C_NAND = "unsigned c_nand(void){ return __air_atomic_fetch_nand(&x, 5u, 5); }\n"
GNU_NAND = ("unsigned gnu_nand(void){ return __atomic_fetch_nand(&x, 5u, 5); }\n"
            "unsigned gnu_nand_new(void){ return __atomic_nand_fetch(&x, 5u, 5); }\n")


@unittest.skipUnless(CC, "set AIR_C23_FRONTEND to the standalone frontend or aircc")
class AtomicNandTests(unittest.TestCase):
    def lower(self, body):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "nand.c"
            path.write_text(HEAD + body + "int main(void){ return 0; }\n")
            return sp.run([CC, "--emit-air-asm", "-o", "/dev/null", path],
                          capture_output=True, text=True, timeout=60)

    def test_c_fetch_nand_lowers(self):
        run = self.lower(C_NAND)
        self.assertEqual(run.returncode, 0, run.stderr)
        self.assertNotIn("malformed atomic", run.stderr)

    def test_gnu_fetch_nand_still_lowers(self):
        run = self.lower(GNU_NAND)
        self.assertEqual(run.returncode, 0, run.stderr)


if __name__ == "__main__":
    unittest.main()
