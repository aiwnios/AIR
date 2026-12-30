"""Known nonnegative i32 arithmetic needs no redundant sign extension."""
from pathlib import Path
import platform
import re
import shutil
import subprocess as sp
import sys
import tempfile

if platform.system() != "Linux" or platform.machine() not in ("x86_64", "amd64"):
    sys.exit(77)
dump = shutil.which("objdump")
if not dump:
    sys.exit(77)
aircc = Path(sys.argv[1]).resolve()
hostcc = sys.argv[2]

units = r"""
unsigned char rgba_lookup(const unsigned char *p, const unsigned char *table) {
  return table[(p[0] * 3 + p[1] * 5 + p[2] * 7 + p[3] * 11) & 63];
}
long add_fits(unsigned char x) { return (long)(2147483392 + x); }
long add_wraps(unsigned char x) { return (long)(2147483393 + x); }
long mul_fits(unsigned short x) { return (long)(x * 32767); }
long mul_wraps(unsigned short x) { return (long)(x * 32769); }
long unsigned_wraps(unsigned x) { return (long)(int)(x * 134217731u); }
long negative_input(signed char x) { return (long)(x + 1); }
unsigned char signed_index(const unsigned char *middle, int x) {
  return middle[x + 1];
}
"""

oracle = r"""
#include <stdint.h>

unsigned char rgba_lookup(const unsigned char *, const unsigned char *);
long add_fits(unsigned char);
long add_wraps(unsigned char);
long mul_fits(unsigned short);
long mul_wraps(unsigned short);
long unsigned_wraps(unsigned);
long negative_input(signed char);
unsigned char signed_index(const unsigned char *, int);

static long sx32(uint32_t n) {
  return n <= 2147483647u ? (long)n : (long)n - 4294967296L;
}

int main(void) {
  unsigned char table[64], p[4];
  for (unsigned i = 0; i < 64; ++i) table[i] = (unsigned char)(13 * i + 5);
  uint32_t s = 132947233u;
  for (unsigned i = 0; i < 65536; ++i) {
    for (unsigned j = 0; j < 4; ++j) {
      s = 1664525u * s + 1013904223u;
      p[j] = (unsigned char)(s >> 24);
    }
    unsigned index = (3u*p[0] + 5u*p[1] + 7u*p[2] + 11u*p[3]) % 64u;
    unsigned char b = (unsigned char)i;
    unsigned short w = (unsigned short)i;
    int offset = (int)(i % 62u) - 32;
    int sb = b < 128 ? (int)b : (int)b - 256;
    if (rgba_lookup(p, table) != table[index]) return 1;
    if (add_fits(b) != 2147483392L + b) return 2;
#ifdef NARROW_WRAPV
    if (add_wraps(b) != sx32(2147483393u + b)) return 2;
#else
    if (b < 255 && add_wraps(b) != 2147483393L + b) return 2;
#endif
    if (mul_fits(w) != 32767L * w || mul_wraps(w) != sx32(32769u * w)) return 3;
    if (unsigned_wraps(s) != sx32(s * 134217731u) || negative_input((signed char)sb) != sb + 1)
      return 4;
    if (signed_index(table + 31, offset) != table[32 + offset]) return 5;
  }
}
"""


def run(*args):
    return sp.check_output(args, stderr=sp.PIPE, timeout=30, text=True)


with tempfile.TemporaryDirectory(prefix="air-narrow-index-") as tmp:
    w = Path(tmp)
    (w / "units.c").write_text(units)
    (w / "oracle.c").write_text(oracle)
    for flags in (("-O2",), ("-O2", "-fwrapv"), ("-O2", "-fno-wrapv"), ("-O0",)):
        run(aircc, *flags, "-c", w / "units.c", "-o", w / "units.o")
        wrapv = "-fwrapv" in flags
        defs = ["-DNARROW_WRAPV"] if wrapv else []
        run(hostcc, "-O2", *defs, w / "oracle.c", w / "units.o", "-o", w / "run")
        run(w / "run")
        if flags[0] == "-O0":
            continue
        for fn, required in (("rgba_lookup", False), ("add_fits", False), ("mul_fits", False),
                             ("unsigned_wraps", True),
                             ("add_wraps", wrapv), ("mul_wraps", True)):
            code = run(dump, "-d", "-Mintel", f"--disassemble={fn}", w / "units.o")
            assert f"<{fn}>:" in code, code
            assert bool(re.search(r"\bmovsxd\b", code)) == required, (fn, flags, code)

print("65,536 bounded-index and wrap-boundary checks per flag mode; redundant SX32 only removed when proved")
