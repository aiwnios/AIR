#!/usr/bin/env python3
"""Check C's mixed zero carrier and the actual x64 sign-test instructions."""
from pathlib import Path
import re
import subprocess as sp
import sys
import tempfile


SOURCE = r"""
unsigned top_is_set(unsigned long x) { return (x & (1ul<<63)) != 0; }
unsigned top_is_clear(unsigned long x) { return (x & (1ul<<63)) == 0; }
unsigned lower_bit(unsigned long x) { return (x & (1ul<<62)) != 0; }
unsigned multi_bit(unsigned long x) { return (x & ((1ul<<63)|1)) != 0; }
unsigned width32(unsigned x) { return (x & (1u<<31)) != 0; }
unsigned zero32_is_set(unsigned x) { return (x & (1ul<<31)) != 0; }
unsigned zero32_is_clear(unsigned x) { return (x & (1ul<<31)) == 0; }
unsigned full_width_bit31(unsigned long x) { return (x & (1ul<<31)) != 0; }
unsigned copied(unsigned long x, unsigned long *out) {
    unsigned long bits = x & (1ul<<63);
    *out = bits;
    return bits != 0;
}
unsigned observe(const volatile unsigned long *p) { return (*p & (1ul<<63)) != 0; }
"""

DRIVER = r"""
unsigned top_is_set(unsigned long), top_is_clear(unsigned long);
unsigned lower_bit(unsigned long), multi_bit(unsigned long), width32(unsigned);
unsigned zero32_is_set(unsigned), zero32_is_clear(unsigned), full_width_bit31(unsigned long);
unsigned copied(unsigned long, unsigned long *), observe(const volatile unsigned long *);

int main(void) {
    unsigned long x=1;
    for (unsigned i=0; i!=2048; ++i) {
        if (i<32) x=((unsigned long)(i&1)<<63)|((unsigned long)(i&2)<<61)|
                    ((unsigned long)(i&4)<<29)|((i&8)>>3)|((unsigned long)(i&16)<<28);
        else x=x*6364136223846793005ul+1442695040888963407ul;
        unsigned sign=(unsigned)(x>>63), next=(unsigned)((x>>62)&1);
        unsigned bit31=(unsigned)((x>>31)&1);
        unsigned long stored=42;
        volatile unsigned long v=x;
        if (top_is_set(x)!=sign || top_is_clear(x)==sign ||
            lower_bit(x)!=next || multi_bit(x)!=(sign || (x&1)) ||
            width32((unsigned)x)!=bit31 || observe(&v)!=sign ||
            zero32_is_set((unsigned)x)!=bit31 || zero32_is_clear((unsigned)x)==bit31 ||
            full_width_bit31(x)!=bit31 ||
            copied(x,&stored)!=sign || stored!=((unsigned long)sign<<63))
            return 1;
    }
    return 0;
}
"""


def main(air, gcc):
    with tempfile.TemporaryDirectory(prefix="air-c23-signbit-") as temp:
        d = Path(temp)
        (d / "sign.c").write_text(SOURCE)
        (d / "driver.c").write_text(DRIVER)
        sp.run([air, "-std=gnu23", "-O2", "-c", "sign.c", "-o", "sign.o"],
               cwd=d, check=True, timeout=90)
        sp.run([gcc, "-O2", "driver.c", "sign.o", "-o", "verify"], cwd=d, check=True, timeout=90)
        sp.run([d / "verify"], cwd=d, check=True, timeout=30)
        dis = sp.check_output(["objdump", "-d", "--no-show-raw-insn", "sign.o"],
                              cwd=d, text=True, timeout=30)
        for name in ("top_is_set", "top_is_clear", "observe", "zero32_is_set"):
            function = dis.split(f"<{name}>:\n", 1)[1].split("\n\n", 1)[0]
            if re.search(r"\b(?:movabs|and)[bwlq]?\s", function):
                raise RuntimeError(f"{name}: retained the old top-bit mask\n{function}")
            if name == "observe" and len(re.findall(r"\bmov[q]?\s+\(%rdi\)", function)) != 1:
                raise RuntimeError(f"{name}: expected one actual load\n{function}")


if __name__ == "__main__":
    main(*sys.argv[1:])
