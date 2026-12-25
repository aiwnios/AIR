"""Check both switch lowering paths and fallthrough into a shared return."""
import os
from pathlib import Path
import re
import subprocess
import tempfile
import unittest

CC = os.environ.get("AIR_C23_FRONTEND")
SOURCE = """
int lookup(int x, int *p) {
    switch (x) {
    case 1: return 49;
    case 2: ++*p;
    case 3: return 49;
    case 4 ... 6: return 7;
    default: return 49;
    }
}
"""


@unittest.skipUnless(CC, "set AIR_C23_FRONTEND to the standalone frontend")
class SwitchReturns(unittest.TestCase):
    def lower(self, *flags, source=SOURCE):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "switch.c"
            path.write_text(source)
            return subprocess.check_output(
                [CC, *flags, "--emit-cir", "-o", "-", path], text=True, timeout=30)

    def test_share_literals(self):
        for flags in [("-O2",), ("-O3", "--optimize-switches")]:
            with self.subTest(flags=flags):
                ir = self.lower(*flags)
                self.assertEqual(ir.count("const i32 0x31\n"), 1)
                block = re.search(r"(bb\d+):\n +%\d+ = const i32 0x31\n", ir).group(1)
                self.assertIn("jump " + block + "\n", ir)
                self.assertIn("store i32", ir)
                if "--optimize-switches" in flags:
                    self.assertIn("default=" + block, ir)
                    self.assertIn("[0x3+0x0:" + block + "]", ir)

    def test_unoptimized_and_debug(self):
        for flags in [("-O0",), ("-O1",), ("-O2", "-g")]:
            with self.subTest(flags=flags):
                self.assertEqual(self.lower(*flags).count("const i32 0x31\n"), 3)

    def test_keep_effectful_return(self):
        src = SOURCE.replace("case 3: return 49;", "case 3: return (++*p, 49);")
        self.assertEqual(self.lower("-O2", source=src).count("store i32"), 2)
