#!/usr/bin/env python3
"""Native x86-64 LP64 predefines must match the GCC vocabulary."""
import os
from pathlib import Path
import subprocess as sp
import tempfile
import unittest

CC = os.environ.get("AIR_C23_FRONTEND")


@unittest.skipUnless(CC, "set AIR_C23_FRONTEND to the standalone frontend or aircc")
class NativePredefinedTests(unittest.TestCase):
    def macros(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "empty.c"
            path.write_text("")
            run = sp.run([CC, "-dM", "-E", path], capture_output=True, text=True, timeout=30)
        self.assertEqual(run.returncode, 0, run.stderr)
        table = {}
        for line in run.stdout.splitlines():
            if line.startswith("#define "):
                parts = line[8:].split(None, 1)
                table[parts[0]] = parts[1] if len(parts) > 1 else ""
        return table

    def test_native_lp64_width_predefines(self):
        table = self.macros()
        expected = {
            "__SIZEOF_SIZE_T__": "8",
            "__SIZE_WIDTH__": "64",
            "__SIZEOF_PTRDIFF_T__": "8",
            "__PTRDIFF_WIDTH__": "64",
            "__INTPTR_WIDTH__": "64",
            "__INTMAX_WIDTH__": "64",
            "__BIGGEST_ALIGNMENT__": "16",
            "__FINITE_MATH_ONLY__": "0",
            "__FLOAT_WORD_ORDER__": "__ORDER_LITTLE_ENDIAN__",
        }
        for name, value in expected.items():
            with self.subTest(macro=name):
                self.assertIn(name, table)
                self.assertEqual(table[name], value)

    def test_predefine_selects_lp64_configuration(self):
        source = ("#if __SIZEOF_SIZE_T__ != 8\n"
                  "#error wrong size_t configuration\n"
                  "#endif\n"
                  "int main(void){return 0;}\n")
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "lp64.c"
            path.write_text(source)
            run = sp.run([CC, "-fsyntax-only", path], capture_output=True, text=True, timeout=30)
        self.assertEqual(run.returncode, 0, run.stderr)


if __name__ == "__main__":
    unittest.main()
