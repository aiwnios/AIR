#!/usr/bin/env python3
"""Exercise the expression result, argument checking, and builtin probe."""
from pathlib import Path
import subprocess as sp
import sys
import tempfile


VALID = r"""
#define EXPECT __builtin_expect_with_probability
#if !__has_builtin(__builtin_expect_with_probability)
#error missing builtin probe
#endif
_Static_assert(_Generic(EXPECT(1, 0, 0.9), long: 1, default: 0), "long result");
static volatile long operand = -10000000000L, calls, hints;
static long take(void) { ++calls; return operand; }
int main(void) {
    if (EXPECT(take(), 0, 0.0) != operand || calls != 1) return 1;
    if (EXPECT(take(), 1, 1) != operand || calls != 2) return 2;
    if (EXPECT(take(), -2, (0.25f + 0.5f) / 2.0) != operand || calls != 3) return 3;
    if (EXPECT(take(), ++hints, 0x1.0000000000000002p0L) != operand || hints != 1 || calls != 4)
        return 4; /* probability rounds to 1 after the declared double conversion */
    if (EXPECT(2.9, 1.5, 1 ? 0.9 : take()) != 2 || calls != 4) return 5;
    if (EXPECT(3, ++hints, 0.5) != 3 || hints != 1) return 6;
    if (__builtin_expect(take(), 1) != operand || calls != 5) return 7;
    return 0;
}
"""


def run(cc, *args, cwd, ok=True, diagnostic=""):
    cmd = [cc, *args]
    result = sp.run(cmd, cwd=cwd, text=True, capture_output=True)
    if (result.returncode == 0) != ok or diagnostic not in result.stderr:
        raise AssertionError(f"{cmd}: {result.returncode}\n{result.stderr}")


def main(air, *references):
    with tempfile.TemporaryDirectory(prefix="air-expect-test-") as temp:
        work = Path(temp)
        (work / "valid.c").write_text(VALID)
        for cc in (air, *references):
            for opt in ("-O0", "-O2"):
                run(cc, "-std=gnu11", opt, "-fno-builtin", "valid.c", "-o", "valid", cwd=work)
                sp.run([work / "valid"], cwd=work, check=True)

        for args, diagnostic in (
            ("x, 1, p", "constant floating-point"),
            ("x, 1, ++p", "constant floating-point"),
            ("x, 1, -0.01", "outside [0.0, 1.0]"),
            ("x, 1, 0.25 + 0.875", "outside [0.0, 1.0]"),
            ("x, 1, __builtin_nan(\"\")", "outside [0.0, 1.0]"),
            ("x, 1, __builtin_inf()", "outside [0.0, 1.0]"),
            ("x, bad, 0.5", "incompatible assignment"),
            ("x, 1", "expected"),
            ("x, 1, 0.5, 0", "expected"),
        ):
            (work / "invalid.c").write_text(
                "extern void hot(void), cold(void);\n"
                "void f(long x, double p) { struct { int a; } bad = {0};\n"
                f"    if (__builtin_expect_with_probability({args})) hot(); else cold();\n"
                "}\n"
            )
            # GCC reports probability errors only when optimizing a live branch.
            for cc in (air, *references):
                run(cc, "-std=gnu11", "-O2", "-c", "invalid.c", "-o", "invalid.o", cwd=work,
                    ok=False, diagnostic=diagnostic if cc == air else "error:")
                assert not (work / "invalid.o").exists()


if __name__ == "__main__":
    main(*sys.argv[1:])
