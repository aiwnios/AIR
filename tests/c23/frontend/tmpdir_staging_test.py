#!/usr/bin/env python3
"""Native inline assembly is memory-backed; the explicit legacy path honors TMPDIR."""
import os
from pathlib import Path
import shutil
import subprocess as sp
import tempfile
import unittest

CC = os.environ.get("AIR_C23_FRONTEND")
SOURCE = """\
int f(int x){ __asm__("addl %1, %0" : "+r"(x) : "r"(1)); return x; }
int main(void){ return f(2) != 3; }
"""


@unittest.skipUnless(CC, "set AIR_C23_FRONTEND to the standalone frontend or aircc")
@unittest.skipUnless(shutil.which("strace"), "strace is required to observe staging paths")
class TmpdirStagingTests(unittest.TestCase):
    def test_inline_asm_staging_uses_tmpdir(self):
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp) / "asm.c"
            trace = Path(tmp) / "trace.txt"
            scratch = Path(tmp) / "scratch"
            scratch.mkdir()
            src.write_text(SOURCE)
            env = dict(os.environ, TMPDIR=str(scratch), AIRCC_INTERNAL_AS="0")
            run = sp.run(["strace", "-f", "-e", "trace=openat,open", "-o", str(trace),
                          CC, "--emit-air-asm", "-o", "/dev/null", str(src)],
                         capture_output=True, text=True, timeout=120, env=env)
            self.assertEqual(run.returncode, 0, run.stderr)
            text = trace.read_text(errors="replace")
        self.assertIn(str(scratch) + "/air-c23-inline-", text)
        self.assertNotIn("/tmp/air-c23-inline-", text)

    def test_native_inline_asm_needs_no_staging_file(self):
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp) / "asm.c"
            trace = Path(tmp) / "trace.txt"
            src.write_text(SOURCE)
            env=dict(os.environ,TMPDIR=str(Path(tmp)/"nonexistent"),
                     AIRCC_INTERNAL_AS="1", AIRCC_AS="/bin/false")
            run=sp.run(["strace","-f","-e","trace=openat,open,execve","-o",str(trace),
                        CC,"--emit-air-asm","-o","/dev/null",str(src)],
                       capture_output=True,text=True,timeout=120,env=env)
            self.assertEqual(run.returncode,0,run.stderr)
            text=trace.read_text(errors="replace")
            self.assertNotIn("/air-c23-inline-",text)
            self.assertNotIn('execve("/bin/false"',text)


if __name__ == "__main__":
    unittest.main()
