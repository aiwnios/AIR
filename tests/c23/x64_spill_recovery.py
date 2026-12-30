"""Regression for early spills when a later block opens a preserved GPR."""
from pathlib import Path
import platform
import re
import subprocess as sp
import sys
import tempfile

if platform.system() != "Linux" or platform.machine() not in ("x86_64", "amd64"):
    sys.exit(77)
cc, host = sys.argv[1:]

# Adapted from SQLite's public-domain sqlite3GetVarint. The early paths
# used to spill even though a later block paid for RBX in the prologue.
VARINT = r"""
typedef unsigned long long u64;
typedef unsigned char u8;
typedef unsigned u32;
#define MASK ((127u<<14) | 127u)
#define HIGH ((15u<<28) | MASK)
u8 sqlite3GetVarint(const u8 *p, u64 *v) {
  u32 a,b,s;
  if ((signed char)p[0] >= 0) { *v = p[0]; return 1; }
  if ((signed char)p[1] >= 0) { *v = ((p[0]&127u)<<7) | p[1]; return 2; }
  a = (u32)p[0]<<14; b = p[1]; p += 2; a |= *p;
  if (!(a&128)) {
    a &= MASK; b &= 127; b <<= 7; a |= b; *v = a; return 3;
  }
  a &= MASK; p++; b <<= 14; b |= *p;
  if (!(b&128)) {
    b &= MASK; a <<= 7; a |= b; *v = a; return 4;
  }
  b &= MASK; s = a; p++; a <<= 14; a |= *p;
  if (!(a&128)) {
    b <<= 7; a |= b; s >>= 18; *v = ((u64)s<<32) | a; return 5;
  }
  s <<= 7; s |= b; p++; b <<= 14; b |= *p;
  if (!(b&128)) {
    a &= MASK; a <<= 7; a |= b; s >>= 18; *v = ((u64)s<<32) | a; return 6;
  }
  p++; a <<= 14; a |= *p;
  if (!(a&128)) {
    a &= HIGH; b &= MASK; b <<= 7; a |= b; s >>= 11;
    *v = ((u64)s<<32) | a; return 7;
  }
  a &= MASK; p++; b <<= 14; b |= *p;
  if (!(b&128)) {
    b &= HIGH; a <<= 7; a |= b; s >>= 4; *v = ((u64)s<<32) | a; return 8;
  }
  p++; a <<= 15; a |= *p; b &= MASK; b <<= 8; a |= b;
  s <<= 4; b = p[-4]; b &= 127; b >>= 3; s |= b;
  *v = ((u64)s<<32) | a; return 9;
}
"""

HARNESS = r"""
typedef unsigned long long u64;
typedef unsigned char u8;
extern u8 sqlite3GetVarint(const u8 *, u64 *);

int main(void) {
  u8 p[9];
  for (int n = 1; n <= 9; n++) {
    for (unsigned seed = 0; seed < 256; seed++) {
      u64 want = 0, got = 0;
      for (int i = 0; i < n; i++) {
        unsigned bits = i == 8 ? 8 : 7;
        unsigned data = (seed + i * 73) & ((1u << bits) - 1);
        p[i] = data | (i+1 < n ? 128 : 0);
        want = (want << bits) | data;
      }
      if (sqlite3GetVarint(p, &got) != n || got != want) return n;
    }
  }
  return 0;
}
"""

with tempfile.TemporaryDirectory() as tmp:
    root = Path(tmp)
    src, obj, harness, exe = (root / f for f in ("varint.c", "varint.o", "main.c", "check"))
    src.write_text(VARINT)
    harness.write_text(HARNESS)
    sp.run([cc, "-O3-aggressive", "-c", src, "-o", obj], check=True)
    sp.run([host, harness, obj, "-o", exe], check=True)
    sp.run([exe], check=True)
    asm = sp.check_output(["objdump", "-d", "-Mintel", obj], text=True)
    # x64ra shrink-wraps the frame to the cold 6..9-byte tail (0 callee-saved
    # pushes, 0 early-path spills, and at most 1 spill slot with 1 store + 4
    # cold-exit reloads). Exclude epilogue LEAs.
    refs = [line for line in asm.splitlines() if "[rbp-" in line and "lea" not in line]
    assert len(refs) <= 5, refs
    assert len(re.findall(r"\bpush\b", asm)) <= 2, asm
