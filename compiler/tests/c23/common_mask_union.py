#!/usr/bin/env python3
"""Check that native C shares a compact mask only for one evaluated value."""
from pathlib import Path
import re
import subprocess as sp
import sys
import tempfile


SOURCE = r"""
unsigned long combine(unsigned long x) { return (x & 5ul) | (10ul & x); }
unsigned long separate(unsigned long x, unsigned long y) { return (x & 5ul) | (y & 10ul); }
unsigned long shared(unsigned long x, unsigned long *out) {
    unsigned long low = x & 5ul;
    *out = low;
    return low | (x & 10ul);
}
unsigned long one_read(volatile unsigned long *p) {
    unsigned long x = *p;
    return (x & 5ul) | (x & 10ul);
}
unsigned long two_reads(volatile unsigned long *p) {
    unsigned long low = *p & 5ul;
    return low | (*p & 10ul);
}
unsigned long wide(unsigned long x) { return (x & 5ul) | (x & 0x8000000000000000ul); }
unsigned long combine_xor(unsigned long x) { return (x & 5ul) ^ (15ul & x); }
unsigned long separate_xor(unsigned long x, unsigned long y) { return (x & 5ul) ^ (y & 15ul); }
unsigned long two_reads_xor(volatile unsigned long *p) {
    unsigned long low = *p & 5ul;
    return low ^ (*p & 15ul);
}
unsigned long equal_xor(unsigned long x) { return (x & 5ul) ^ (x & 5ul); }
"""

DRIVER = r"""
unsigned long combine(unsigned long), separate(unsigned long, unsigned long);
unsigned long shared(unsigned long, unsigned long *), wide(unsigned long);
unsigned long one_read(volatile unsigned long *), two_reads(volatile unsigned long *);
unsigned long combine_xor(unsigned long), separate_xor(unsigned long, unsigned long);
unsigned long two_reads_xor(volatile unsigned long *), equal_xor(unsigned long);
int main(void) {
    unsigned long x=1;
    for (unsigned i=0; i!=2048; ++i) {
        if (i<32) x=(unsigned long)((i&16)!=0)<<63 | (i&15);
        else x=x*6364136223846793005ul+1442695040888963407ul;
        unsigned long copy=42, y=x^15;
        volatile unsigned long v=x;
        unsigned long want=x%16;
        if (combine(x)!=want || shared(x,&copy)!=want || copy!=(x&5) ||
            separate(x,y)!=((x&5)+(y&10)) || one_read(&v)!=want || two_reads(&v)!=want ||
            wide(x)!=((x&5)|((x>>63)<<63)) ||
            combine_xor(x)!=(x&10) || separate_xor(x,y)!=((x&5)^(y&15)) ||
            two_reads_xor(&v)!=(x&10) || equal_xor(x)!=0) return 1;
    }
    return 0;
}
"""


def main(air, gcc):
    with tempfile.TemporaryDirectory(prefix="air-c23-common-mask-") as temp:
        d = Path(temp)
        (d / "masks.c").write_text(SOURCE)
        (d / "driver.c").write_text(DRIVER)
        sp.run([air, "-std=gnu23", "-O2", "-c", "masks.c", "-o", "masks.o"],
               cwd=d, check=True, timeout=90)
        sp.run([gcc, "-O2", "driver.c", "masks.o", "-o", "verify"], cwd=d, check=True, timeout=90)
        sp.run([d / "verify"], cwd=d, check=True, timeout=30)
        dis = sp.check_output(["objdump", "-d", "--no-show-raw-insn", "masks.o"],
                              cwd=d, text=True, timeout=30)

        def body(name):
            return dis.split(f"<{name}>:\n", 1)[1].split("\n\n", 1)[0]

        for name in ("combine", "one_read", "combine_xor"):
            code = body(name)
            merge_op = "xor" if name.endswith("_xor") else "or"
            if len(re.findall(r"\band[bwlq]?\s", code)) != 1 or re.search(rf"\b{merge_op}[bwlq]?\s", code):
                raise RuntimeError(f"{name}: retained separate masks\n{code}")
        for name, count in (("one_read", 1), ("two_reads", 2), ("two_reads_xor", 2)):
            code = body(name)
            if len(re.findall(r"\bmov[q]?\s+\(%rdi\)", code)) != count:
                raise RuntimeError(f"{name}: expected {count} actual volatile reads\n{code}")


if __name__ == "__main__":
    main(*sys.argv[1:])
