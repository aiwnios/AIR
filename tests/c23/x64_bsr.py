#!/usr/bin/env python3
"""Check the signed 32-bit signature and native x86 reverse bit scan."""
from pathlib import Path
import re
import subprocess as sp
import sys
import tempfile


SOURCE = r"""
#if !__has_builtin(__builtin_ia32_bsrsi)
#error missing builtin probe
#endif
#define BSR __builtin_ia32_bsrsi
_Static_assert(_Generic(BSR(1), int: 1, default: 0), "int result");
int bsr32(int x) { return BSR(x); }
#ifdef AIR_CHECK_CONSTANT_ZERO
int bsr_zero(void) { return BSR(0); } /* compiled but not executed */
#endif
int bsr_wide(unsigned long x) { return BSR(x); }
#define BSR64 __builtin_ia32_bsrdi
_Static_assert(_Generic(BSR64(1), long long: 1, default: 0), "long long result");
extern __inline __attribute__((gnu_inline,always_inline)) long long bsr64_inline(long long x) {
    return BSR64(x);
}
long long bsr64(long long x) { return bsr64_inline(x); }
#ifdef AIR_CHECK_CONSTANT_ZERO
long long bsr64_zero(void) { return BSR64(0); } /* compiled but not executed */
#endif

static int reference(unsigned x) {
    int n = 0;
    while (x >>= 1) ++n;
    return n;
}
int main(void) {
    unsigned x = 1;
    for (unsigned i = 0; i != 31; ++i)
        if (bsr32((int)(1u << i)) != (int)i) return 1;
    for (unsigned i = 0; i != 10000; ++i) {
        x = (x * 1664525u + 1013904223u) | 1;
        if (bsr32((int)x) != reference(x)) return 2;
        if (bsr_wide((0xfeedfaceUL << 32) | x) != reference(x)) return 3;
    }
    volatile int nonconstant = -2;
    if (BSR(nonconstant++) != 31 || nonconstant != -1) return 4;
    if (BSR(-2147483647 - 1) != 31 || BSR(8) != 3 || BSR(1) != 0) return 5;
    for(unsigned i=0;i!=64;i++) if(bsr64((long long)(1ull<<i))!=i) return 6;
    if(bsr64(-1)!=63 || BSR64(1LL<<41)!=41) return 7;
    return 0;
}
"""


def main(air, gcc):
    with tempfile.TemporaryDirectory(prefix="air-c23-bsr-") as temp:
        work = Path(temp)
        (work / "bsr.c").write_text(SOURCE)
        for cc in (air, gcc):
            names = ("bsr32", "bsr_wide", "bsr64")
            if cc == air:
                # Guard AIR's deliberate lowering of literal zero without
                # imposing an instruction on GCC for an undefined operand.
                names += ("bsr_zero", "bsr64_zero")
                target = "-DAIR_CHECK_CONSTANT_ZERO"
            else:
                target = "-march=x86-64"
            for opt in ("-O0", "-O2"):
                args = [cc, "-std=gnu11", opt, "-fno-builtin", target, "-mno-sse2", "bsr.c"]
                sp.run([*args, "-o", "bsr"], cwd=work, check=True)
                sp.run([work / "bsr"], cwd=work, check=True)
                sp.run([*args, "-c", "-o", "bsr.o"], cwd=work, check=True)
                dis = sp.check_output(["objdump", "-dr", "bsr.o"], cwd=work, text=True)
                for name in names:
                    regprefix="r" if name.startswith("bsr64") else "e"
                    body = dis.split(f"<{name}>:", 1)[1].split("\n\n", 1)[0]
                    assert re.search(r"\bbsr[lq]?\s+[^\n]*,%"+regprefix+r"\w+", body), (cc, opt, body)
                    assert not re.search(r"\bcall\w*\s", body), (cc, opt, body)


if __name__ == "__main__":
    main(*sys.argv[1:])
