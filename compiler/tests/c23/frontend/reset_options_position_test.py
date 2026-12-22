#!/usr/bin/env python3
"""reset_options is an option-stack action, not a target pragma: it is valid
where push_options/pop_options are valid, including inside a function."""
import os
from pathlib import Path
import subprocess as sp
import tempfile
import unittest

CC = os.environ.get("AIR_C23_FRONTEND")
SOURCE = """\
#pragma GCC push_options
#pragma GCC target("bmi")
int first(unsigned x){ return (int)__builtin_ia32_tzcnt_u32(x); }
int f(void){
#pragma GCC reset_options
  return 0;
}
#pragma GCC pop_options
int main(void){ return f(); }
"""


@unittest.skipUnless(CC, "set AIR_C23_FRONTEND to the standalone frontend or aircc")
class ResetOptionsTests(unittest.TestCase):
    def test_reset_options_inside_function(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "reset.c"
            path.write_text(SOURCE)
            run = sp.run([CC, "-fsyntax-only", path], capture_output=True, text=True, timeout=60)
        self.assertEqual(run.returncode, 0, run.stderr)
        self.assertNotIn("must be between file-scope declarations", run.stderr)


if __name__ == "__main__":
    unittest.main()
