#!/usr/bin/env python3
"""An unsuffixed decimal above INT64_MAX follows GCC's unsigned extension."""
import os
from pathlib import Path
import subprocess as sp
import tempfile
import unittest

CC = os.environ.get("AIR_C23_FRONTEND")
SOURCE = """\
unsigned long long x = 18446744073709551615;
unsigned long long y = 9223372036854775808;
int main(void){ return (x == 18446744073709551615ULL) && (y == 9223372036854775808ULL) ? 0 : 1; }
"""


@unittest.skipUnless(CC, "set AIR_C23_FRONTEND to the standalone frontend or aircc")
class DecimalLiteralRangeTests(unittest.TestCase):
    def compile(self, *options):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "lit.c"
            path.write_text(SOURCE)
            return sp.run([CC, "-fsyntax-only", *options, path],
                          capture_output=True, text=True, timeout=60)

    def test_large_decimal_is_unsigned_with_warning(self):
        run = self.compile()
        self.assertEqual(run.returncode, 0, run.stderr)
        self.assertIn("so large that it is unsigned", run.stderr)

    def test_pedantic_errors_rejects_large_decimal(self):
        run = self.compile("-pedantic-errors")
        self.assertEqual(run.returncode, 1)
        self.assertIn("so large that it is unsigned", run.stderr)


if __name__ == "__main__":
    unittest.main()
