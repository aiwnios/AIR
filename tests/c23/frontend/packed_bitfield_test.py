#!/usr/bin/env python3
"""Packed bit-fields may span allocation units, including past 128 bits."""
import os
from pathlib import Path
import subprocess as sp
import tempfile
import unittest

CC = os.environ.get("AIR_C23_FRONTEND")
PROGRAM = r"""
#include <stdio.h>
#include <string.h>
struct __attribute__((packed)) S { unsigned a:3; unsigned __int128 b:128; unsigned c:5; };
#pragma pack(1)
struct P { unsigned short x:5; unsigned y:32; };
#pragma pack()
int main(void){
  struct S s; memset(&s,0,sizeof s);
  s.a=5; s.c=17;
  unsigned __int128 v=((unsigned __int128)0x1122334455667788ULL<<64)|0x99aabbccddeeff01ULL;
  s.b=v;
  if(s.b!=v){printf("FAIL b\n");return 1;}
  if(s.a!=5||s.c!=17){printf("FAIL neighbors\n");return 1;}
  unsigned char top=((unsigned char*)&s)[16];
  if((top&7)!=((unsigned)(v>>125)&7)){printf("FAIL top\n");return 1;}
  if(((top>>3)&0x1f)!=17){printf("FAIL c bits\n");return 1;}
  struct P p; memset(&p,0,sizeof p);
  p.x=0x1f; p.y=0xdeadbeefu;
  if(p.x!=0x1f||p.y!=0xdeadbeefu){printf("FAIL pragma pack\n");return 1;}
  printf("PASS %zu %zu\n",sizeof s,sizeof p);
  return 0;
}
"""


@unittest.skipUnless(CC, "set AIR_C23_FRONTEND to the standalone frontend or aircc")
class PackedBitfieldTests(unittest.TestCase):
    def test_packed_bitfields_cross_units(self):
        driver = Path(CC).with_name("aircc")
        if not driver.exists():
            self.skipTest("aircc driver not found next to the frontend")
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp) / "packed.c"
            exe = Path(tmp) / "packed"
            src.write_text(PROGRAM)
            build = sp.run([driver, "-O2", src, "-o", exe],
                           capture_output=True, text=True, timeout=120)
            self.assertEqual(build.returncode, 0, build.stderr[-2000:])
            run = sp.run([exe], capture_output=True, text=True, timeout=60)
        self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
        self.assertIn("PASS", run.stdout)


if __name__ == "__main__":
    unittest.main()
