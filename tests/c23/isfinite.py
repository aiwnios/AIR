#!/usr/bin/env python3
"""Test single evaluation and exact floating-format classification."""
from pathlib import Path
import subprocess as sp
import sys
import tempfile


SOURCE = r"""
#include <fenv.h>
#if !__has_builtin(__builtin_isfinite)
#error missing builtin probe
#endif
#define FIN __builtin_isfinite
_Static_assert(_Generic(FIN(1.0), int: 1, default: 0), "int result");
_Static_assert(FIN(2.5 / 2.0) && !FIN(__builtin_inf()) && !FIN(__builtin_nan("")),
               "constant classification");
static volatile float fs[] = { -0.0f, 0x1p-149f, 0x1.fffffep127f, -__builtin_inff(),
                               __builtin_nanf("5"), __builtin_nansf("7") };
static volatile double ds[] = { -0.0, 0x1p-1074, 0x1.fffffffffffffp1023, __builtin_inf(),
                                __builtin_nan("5"), __builtin_nans("7") };
static volatile long double ls[] = { -0.0L, 0x1p-16445L, 0x1.fffffffffffffffep16383L,
                                    -__builtin_infl(), __builtin_nanl("5"), __builtin_nansl("7") };
int main(void) {
    int i = 0;
    if (!FIN(ds[i++]) || i != 1) return 1;
    if (!FIN(fs[i++]) || i != 2) return 2;
    if (!FIN(ls[i++]) || i != 3) return 3;
    for (i = 0; i != 6; ++i) {
        if (!!FIN(fs[i]) != (i < 3)) return 4;
        if (!!FIN(ds[i]) != (i < 3)) return 5;
        if (!!FIN(ls[i]) != (i < 3)) return 6;
    }
#ifdef __AIRCC__
    /* GCC may compare against the largest finite value with UCOMIS. AIR
       can classify the encoded exponent without raising FE_INVALID. */
    feclearexcept(FE_ALL_EXCEPT);
    if (FIN(fs[5]) || FIN(ds[5]) || FIN(ls[5])) return 7;
    if (fetestexcept(FE_INVALID)) return 8;
#endif
    return 0;
}
"""


def main(air, gcc):
    with tempfile.TemporaryDirectory(prefix="air-c23-isfinite-") as temp:
        work = Path(temp)
        (work / "isfinite.c").write_text(SOURCE)
        (work / "nonfloat.c").write_text("int f(int x) { return __builtin_isfinite(x); }\n")
        for cc in (air, gcc):
            for opt in ("-O0", "-O2"):
                args = [cc, "-std=gnu11", opt, "-fno-builtin"]
                sp.run([*args, "isfinite.c", "-lm", "-o", "isfinite"], cwd=work, check=True)
                sp.run([work / "isfinite"], cwd=work, check=True)
                bad = sp.run([*args, "-fsyntax-only", "nonfloat.c"], cwd=work, capture_output=True)
                assert bad.returncode and b"__builtin_isfinite" in bad.stderr, (cc, opt, bad.stderr)


if __name__ == "__main__":
    main(*sys.argv[1:])
