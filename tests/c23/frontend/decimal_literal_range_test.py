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
    def compile(self, *options, source=SOURCE):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "lit.c"
            path.write_text(source)
            return sp.run([CC, "-fsyntax-only", *options, path],
                          capture_output=True, text=True, timeout=60)

    def test_large_decimal_is_unsigned_with_warning(self):
        run = self.compile()
        self.assertEqual(run.returncode, 0, run.stderr)
        self.assertIn("so large that it is unsigned", run.stderr)

    def test_decimal_fast_path_keeps_base_type_and_suffix_boundaries(self):
        src = """
_Static_assert(_Generic(0, int: 1, default: 0) && 0 == 00, "");
_Static_assert(_Generic(2147483647, int: 1, default: 0), "");
_Static_assert(_Generic(2147483648, long: 1, default: 0), "");
_Static_assert(2147483647 == 0x7fffffff && 010 == 8, "");
_Static_assert(123U == 123 && 123ULL == 123, "");
_Static_assert(1e2 == 100 && 2.5 * 2 == 5, "");
"""
        result = self.compile("-std=c23", source=src)
        self.assertEqual(result.returncode, 0, result.stderr)
        for token in ("09", "1w", "2147483648foo", "18446744073709551616"):
            with self.subTest(token=token):
                result = self.compile(source=f"int x = {token};")
                self.assertNotEqual(result.returncode, 0)

    def test_pedantic_errors_rejects_large_decimal(self):
        run = self.compile("-pedantic-errors")
        self.assertEqual(run.returncode, 1)
        self.assertIn("so large that it is unsigned", run.stderr)


if __name__ == "__main__":
    unittest.main()
