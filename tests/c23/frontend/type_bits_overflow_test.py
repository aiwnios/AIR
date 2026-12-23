#!/usr/bin/env python3
"""Records of 2^29 bytes or more have no representable 32-bit bit width.

Type.bits (and AirReflectType.bits) are unsigned bit counts.  size*8 used to
wrap at 512 MiB, so a record that fit Type.size was later rejected as having
"inconsistent shared layout metadata".  Records are always reflected at
definition, so the record constructor diagnoses the limit; bare array types
(which are not reflected unless a variable is declared) stay usable.
"""
import os
from pathlib import Path
import subprocess as sp
import tempfile
import unittest

CC = os.environ.get("AIR_C23_FRONTEND")
AT_LIMIT = """\
struct S { char a[0x1fffffff]; };
int p(void){ return (int)sizeof(struct S); }
"""
ARRAY_MEMBER_OVER = """\
struct S { char a[0x20000000]; };
int p(void){ return (int)sizeof(struct S); }
"""
RECORD_OVER = """\
struct S { char a[0x10000000]; char b[0x10000000]; };
int p(void){ return (int)sizeof(struct S); }
"""
BARE_ARRAY_OK = """\
typedef char A[0x40000000];
int p(void){ return (int)sizeof(A); }
"""


@unittest.skipUnless(CC, "set AIR_C23_FRONTEND to the standalone frontend or aircc")
class TypeBitsOverflowTests(unittest.TestCase):
    def run_source(self, source):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "bits.c"
            path.write_text(source)
            return sp.run([CC, "-fsyntax-only", path], capture_output=True,
                          text=True, timeout=120)

    def test_last_representable_size_is_accepted(self):
        run = self.run_source(AT_LIMIT)
        self.assertEqual(run.returncode, 0, run.stderr)

    def test_array_member_at_512_mib_is_diagnosed(self):
        run = self.run_source(ARRAY_MEMBER_OVER)
        self.assertEqual(run.returncode, 1, run.stderr)
        self.assertIn("record too large", run.stderr)
        self.assertNotIn("inconsistent shared layout", run.stderr)

    def test_record_at_512_mib_is_diagnosed(self):
        run = self.run_source(RECORD_OVER)
        self.assertEqual(run.returncode, 1, run.stderr)
        self.assertIn("record too large", run.stderr)
        self.assertNotIn("inconsistent shared layout", run.stderr)

    def test_bare_array_type_stays_usable(self):
        run = self.run_source(BARE_ARRAY_OK)
        self.assertEqual(run.returncode, 0, run.stderr)


if __name__ == "__main__":
    unittest.main()
