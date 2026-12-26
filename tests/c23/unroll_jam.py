"""Check actual x64 paired rows, side exits, vetoes and native C interop."""
from pathlib import Path
import platform
import re
import subprocess as sp
import sys
import tempfile

ON = "--air-unroll-jam"
OFF = "--no-air-unroll-jam"
HEAVY = "-O3-aggressive"
ROWS = """
void flip(float *p) {
  for (int k = 0; k < 32; k += 2, p += 36)
    for (int j = 1; j < 18; j += 2) p[j] = -p[j];
}
"""
WORDS = """
extern int check(unsigned long *, int, int);
int bits(unsigned long *p) {
  int k, j = 0;
  for (k = 0; k < 12; ++k, p += 32)
    for (j = 1; j < 31; j += 2) p[j] ^= 31;
  return check(p, k, j);
}
"""
NEGATIVE = {
    "odd": ROWS.replace("k < 32", "k < 30"),
    "zero": ROWS.replace("k < 32", "k < 0"),
    "short stride": ROWS.replace("p += 36", "p += 12"),
    "different cell": ROWS.replace("-p[j]", "-p[j-1]"),
    "volatile": ROWS.replace("float *", "volatile float *"),
    "break": ROWS.replace("p[j] = -p[j];", "{ if (!p[j]) break; p[j] = -p[j]; }"),
    "call": "extern float g(float);" + ROWS.replace("-p[j]", "g(p[j])"),
    "outer input": WORDS.replace("^= 31", "^= k"),
    "variable": ROWS.replace("*p)", "*p, int n)").replace("k < 32", "k < n"),
    "ms ABI": "__attribute__((ms_abi)) " + ROWS,
}
DRIVER = r"""
#include <stdint.h>
#include <string.h>
void flip(float *);
int bits(unsigned long *);
static unsigned long *end;
int check(unsigned long *p, int k, int j) {
  return p == end && k == 12 && j == 31;
}
int main(void) {
  float f[578];
  uint32_t expected[578], state = 1234567;
  unsigned long a[386], want[386];
  for (int t = 0; t < 128; t++) {
    for (int i = 0; i < 578; ++i) {
      state = state * 1664525u + 1013904223u;
      expected[i] = t ? state : (i & 1 ? 0x80000000u : 0u);
    }
    memcpy(f, expected, sizeof f);
    for (int i = 0; i < 386; ++i) a[i] = want[i] = (unsigned long)state * (i+1);
    flip(f+1);
    end = a+385;
    if (!bits(a+1)) return 2;
    for (int r = 0; r < 16; ++r)
      for (int j = 1; j < 18; j += 2) expected[1+r*36+j] ^= 0x80000000u;
    for (int r = 0; r < 12; ++r)
      for (int j = 1; j < 31; j += 2) want[1+r*32+j] ^= 31;
    if (memcmp(f, expected, sizeof f) || memcmp(a, want, sizeof a)) return 1;
  }
}
"""


def main(cc, host):
    if sys.platform != "linux" or platform.machine() != "x86_64":
        return 77
    with tempfile.TemporaryDirectory() as tmp:
        path = Path(tmp)
        src, obj = path / "rows.c", path / "rows.o"

        def build(code, *flags):
            src.write_text(code)
            sp.run([cc, *flags, "-c", src, "-o", obj], check=True)
            return obj.read_bytes()

        code = ROWS + WORDS
        base = build(code, HEAVY)
        assert base == build(code, HEAVY, ON, OFF)
        for flags in [("-O2",), ("-O3",), (HEAVY, "-fno-unroll-loops"),
                      (HEAVY, "-fasynchronous-unwind-tables")]:
            assert build(code, *flags) == build(code, *flags, ON), flags
        for reason, source in NEGATIVE.items():
            assert build(source, HEAVY) == build(source, HEAVY, ON), reason
        for source in [ROWS, WORDS]:
            assert build(source, HEAVY) != build(source, HEAVY, ON)
        assert build(code, HEAVY, OFF, ON) != base
        asm = sp.check_output(["objdump", "-d", "--disassemble=flip", obj], text=True)
        assert len(re.findall(r"\bv?xorp[sd]\b", asm)) == 2, asm
        driver, exe = path / "driver.c", path / "check"
        driver.write_text(DRIVER)
        sp.run([host, "-O2", driver, obj, "-o", exe], check=True)
        sp.run([exe], check=True)
    return 0


if __name__ == "__main__":
    sys.exit(main(*sys.argv[1:]))
