#!/usr/bin/env python3
"""Differential alias fixtures for the opt-in strict-alias facts.

Each fixture is compiled by GCC (the semantic reference) and by AIRcc with
--air-strict-aliasing off and on. Every arm must produce GCC's output. Two
fixtures additionally pin whether the knob is allowed to change codegen:
  disjoint: two clean restrict roots, so the second load may be forwarded;
  escape:   the restrict pointer is passed to a function, so it may not;
  unknown:  no restrict at all, so it may not.
The overlap fixture is the soundness trap: a byte store overlaps an unsigned
load through the same restrict pointer. Forwarding it would return 2*x.
"""
import pathlib
import subprocess as sp
import sys
import tempfile

FIXTURES = {
    "disjoint": r"""
#include <stdio.h>
int f(int *restrict a, int *restrict b) { int x = *a; *b = 42; return x + *a; }
int main(void) { int p = 1, q = 1; printf("%d\n", f(&p, &q)); return 0; }
""",
    "overlap": r"""
#include <stdio.h>
unsigned f(unsigned *restrict p) {
  unsigned x = *p;
  *((unsigned char *)p + 1) = 0;
  return x + *p;
}
int main(void) { unsigned v = 0x01010101u; printf("%u\n", f(&v)); return 0; }
""",
    "escape": r"""
#include <stdio.h>
static void poke(int *q) { *q = 42; }
int f(int *restrict a) { int x = *a; poke(a); return x + *a; }
int main(void) { int v = 1; printf("%d\n", f(&v)); return 0; }
""",
    "unknown": r"""
#include <stdio.h>
int f(int *a, int *b) { int x = *a; *b = 42; return x + *a; }
int main(void) { int v = 1; printf("%d\n", f(&v, &v)); return 0; }
""",
}

# Whether turning the knob on may change the generated assembly.
MAY_DIFFER = {"disjoint": True, "overlap": None, "escape": False, "unknown": False}


def run(cmd, cwd):
    return sp.run(cmd, cwd=cwd, capture_output=True, text=True)


def main():
    if len(sys.argv) < 2:
        print("usage: aa_restrict.py <aircc> [gcc]", file=sys.stderr)
        return 2
    aircc = str(pathlib.Path(sys.argv[1]).resolve())
    gcc = sys.argv[2] if len(sys.argv) > 2 else "gcc"
    failures = []
    with tempfile.TemporaryDirectory(prefix="aa-restrict-") as td:
        d = pathlib.Path(td)
        for name, code in FIXTURES.items():
            src = d / f"{name}.c"
            src.write_text(code)
            arms = {}
            for tag, cc in (("gcc", [gcc]), ("off", [aircc]),
                           ("on", [aircc, "--air-strict-aliasing"])):
                exe = d / f"{name}-{tag}"
                r = run([*cc, "-O2", str(src), "-o", str(exe)], d)
                if r.returncode:
                    failures.append(f"{name}/{tag}: compile failed: {r.stderr[-400:]}")
                    continue
                r = run([str(exe)], d)
                arms[tag] = (r.returncode, r.stdout)
            asm = {}
            for tag, extra in (("off", []), ("on", ["--air-strict-aliasing"])):
                out = d / f"{name}-{tag}.s"
                r = run([aircc, *extra, "-O2", "-S", str(src), "-o", str(out)], d)
                asm[tag] = out.read_text() if r.returncode == 0 else None
            if "gcc" not in arms:
                continue
            for tag in ("off", "on"):
                if tag not in arms:
                    continue
                if arms[tag] != arms["gcc"]:
                    failures.append(
                        f"{name}/{tag}: runtime {arms[tag]} != gcc {arms['gcc']}")
            want = MAY_DIFFER[name]
            if want is not None and asm["off"] is not None and asm["on"] is not None:
                differs = asm["off"] != asm["on"]
                if differs != want:
                    failures.append(
                        f"{name}: asm {'differs' if differs else 'is identical'}, "
                        f"expected {'difference' if want else 'identity'}")
    if failures:
        print("aa_restrict: FAIL", file=sys.stderr)
        for f in failures:
            print(" ", f, file=sys.stderr)
        return 1
    print("aa_restrict: ok")
    return 0


if __name__ == "__main__":
    sys.exit(main())
