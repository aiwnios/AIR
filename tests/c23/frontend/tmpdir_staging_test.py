#!/usr/bin/env python3
"""Frontend inline assembly always uses the in-memory integrated assembler."""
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
class TmpdirStagingTests(unittest.TestCase):
    def test_inline_asm_ignores_legacy_external_selection(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            src = root / "asm.c"
            src.write_text(SOURCE)
            marker = root / "called"
            poison = root / "as"
            poison.write_text(f"#!/bin/sh\ntouch '{marker}'\nexit 97\n")
            poison.chmod(0o755)
            outputs = []
            for old_mode in ("0", "1"):
                env = dict(os.environ, TMPDIR=str(root / "nonexistent"),
                           AIRCC_INTERNAL_AS=old_mode, AIRCC_AS=str(poison),
                           PATH=str(root) + os.pathsep + os.environ.get("PATH", ""))
                run = sp.run([CC, "--emit-air-asm", "-o", "-", str(src)],
                             capture_output=True, timeout=120, env=env)
                self.assertEqual(run.returncode, 0, run.stderr)
                self.assertFalse(marker.exists())
                outputs.append(run.stdout)
            self.assertEqual(*outputs)

    @unittest.skipUnless(shutil.which("strace"), "strace not available")
    def test_native_inline_asm_needs_no_staging_file(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            trace = root / "trace.txt"
            probe = sp.run(["strace", "-o", str(trace), "--", "true"], capture_output=True)
            if probe.returncode:
                self.skipTest("ptrace unavailable")
            src = root / "asm.c"
            src.write_text(SOURCE)
            for old_mode in ("0", "1"):
                env = dict(os.environ, TMPDIR=str(root / "nonexistent"),
                           AIRCC_INTERNAL_AS=old_mode, AIRCC_AS="/bin/false")
                run = sp.run(["strace", "-f", "-e", "trace=openat,open,execve,execveat",
                              "-o", str(trace), CC, "--emit-air-asm", "-o", "/dev/null", str(src)],
                             capture_output=True, text=True, timeout=120, env=env)
                self.assertEqual(run.returncode, 0, run.stderr)
                text = trace.read_text(errors="replace")
                self.assertNotIn("/air-c23-inline-", text)
                self.assertNotIn("/air-c23-placement-", text)
                self.assertNotIn('execve("/bin/false"', text)


if __name__ == "__main__":
    unittest.main()
