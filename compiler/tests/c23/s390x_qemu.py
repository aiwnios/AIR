#!/usr/bin/env python3
"""s390x C23 output-stage smoke test: AIR asm text -> ELF -> QEMU run.

1. Compiles a call-free freestanding C function with
   `aircc --target=s390x-linux-gnu -ffreestanding -S`, assembles the generated
   assembly text with clang's s390x integrated assembler, links a static ELF
   with ld.lld, runs it under qemu-s390x and compares the guest exit status
   with an independent Python reference and with the same function compiled
   natively by aircc.
2. Same flow for a function that reads and writes a global variable, and
   checks the assembled ELF object carries R_390_PC32DBL and R_390_64.

Exit 77 (CTest SKIP) when the cross tools are not installed.
"""
import argparse
import shutil
import subprocess as sp
import sys
import tempfile
from pathlib import Path

PROG = """long pgo_sum(long n) {
  long i, s = 0;
  for (i = 1; i <= n; i++) {
    if (i & 1) s += i * 3;
    else s -= i >> 1;
  }
  return s;
}
"""

START = """\t.text
\t.globl _start
\t.type _start,@function
_start:
\tlghi\t%r2, 1000
\tbrasl\t%r14, pgo_sum
\tlghi\t%r1, 252
\tsvc\t1
\tj\t.
"""

REF = """#include <stdio.h>
long pgo_sum(long n);
int main(void) { printf("%ld\\n", pgo_sum(1000)); return 0; }
"""

GLOB = """long counter = 3;
long bump(long n) { counter += n; return counter; }
"""

GLOB_START = """\t.text
\t.globl _start
\t.type _start,@function
_start:
\tlghi\t%r2, 7
\tbrasl\t%r14, bump
\tlghi\t%r2, 5
\tbrasl\t%r14, bump
\tlghi\t%r1, 252
\tsvc\t1
\tj\t.
"""

GLOB_REF = """#include <stdio.h>
long bump(long n);
int main(void) { bump(7); printf("%ld\\n", bump(5)); return 0; }
"""

DATA = """typedef struct Pair { long a; long b; } Pair;
long table[4] = {11, 22, 33, 44};
Pair pair = {5, 7};
const char text[] = "s390x";
long dpath(long n) {
  long i, s = 0;
  for (i = 0; i < n; i++) s += table[i & 3];
  pair.a += n;
  pair.b -= n;
  s += pair.a * 2 + pair.b;
  s += text[n & 3];
  return s;
}
"""

DATA_START = """\t.text
\t.globl _start
\t.type _start,@function
_start:
\tlghi\t%r2, 6
\tbrasl\t%r14, dpath
\tlghi\t%r1, 252
\tsvc\t1
\tj\t.
"""

DATA_REF = """#include <stdio.h>
long dpath(long n);
int main(void) { printf("%ld\\n", dpath(6)); return 0; }
"""


def reference():
    s = 0
    for i in range(1, 1001):
        s += i * 3 if i & 1 else -(i >> 1)
    return s


def run(cmd, **kw):
    return sp.run(cmd, check=True, capture_output=True, text=True, **kw)


def build_and_run(tmp, aircc, target, source, start, native_ref, expected):
    stem = source
    run([str(aircc), target, "-ffreestanding", "-O2", "-S", f"{stem}.c",
         "-o", f"{stem}.s"], cwd=tmp)
    run(["clang", target, "-c", f"{stem}.s", "-o", f"{stem}.o"], cwd=tmp)
    run(["clang", target, "-c", f"{start}.s", "-o", f"{start}.o"], cwd=tmp)
    run(["ld.lld", "-m", "elf64_s390", "-static", "-e", "_start",
         "-o", f"{stem}.elf", f"{start}.o", f"{stem}.o"], cwd=tmp)
    guest = sp.run(["qemu-s390x", f"./{stem}.elf"], cwd=tmp)
    want = expected & 0xFF
    if guest.returncode != want:
        print(f"FAIL {stem}: qemu-s390x exit {guest.returncode}, expected {want}")
        return False
    native = None
    try:
        run([str(aircc), "-O2", f"{stem}.c", f"{native_ref}.c", "-o",
             f"{stem}-native"], cwd=tmp)
        native = int(run([f"./{stem}-native"], cwd=tmp).stdout.strip())
    except (sp.CalledProcessError, OSError, ValueError) as err:
        print(f"note: native reference unavailable ({err}); Python reference used")
    if native is not None and (native & 0xFF) != want:
        print(f"FAIL {stem}: native reference {native} disagrees with s390x {want}")
        return False
    print(f"PASS {stem}: qemu exit {want}, native {native}, reference {expected}")
    return True


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--aircc", required=True, type=Path)
    args = ap.parse_args()
    missing = [t for t in ("clang", "ld.lld", "qemu-s390x", "llvm-readelf")
               if not shutil.which(t)]
    if missing:
        print("SKIP: missing " + ", ".join(missing))
        return 77
    aircc = args.aircc.resolve()
    target = "--target=s390x-linux-gnu"
    with tempfile.TemporaryDirectory(prefix="c23-s390x-") as tmp:
        tmp = Path(tmp)
        for name, text in (("prog", PROG), ("prog_ref", REF),
                           ("glob", GLOB), ("glob_ref", GLOB_REF),
                           ("data", DATA), ("data_ref", DATA_REF)):
            (tmp / f"{name}.c").write_text(text)
        (tmp / "prog_start.s").write_text(START)
        (tmp / "glob_start.s").write_text(GLOB_START)
        (tmp / "data_start.s").write_text(DATA_START)

        if not build_and_run(tmp, aircc, target, "prog", "prog_start",
                             "prog_ref", reference()):
            return 1
        if not build_and_run(tmp, aircc, target, "glob", "glob_start",
                             "glob_ref", 3 + 7 + 5):
            return 1
        table = [11, 22, 33, 44]
        n = 6
        expected = sum(table[i & 3] for i in range(n))
        expected += (5 + n) * 2 + (7 - n)
        expected += ord("s390x"[n & 3])
        if not build_and_run(tmp, aircc, target, "data", "data_start",
                             "data_ref", expected):
            return 1

        relocs = run(["llvm-readelf", "-r", "glob.o"], cwd=tmp).stdout
        text = (tmp / "glob.s").read_text()
        if "R_390_PC32DBL" not in text:
            print("FAIL: no s390x PC-relative relocation in the emitted assembly")
            return 1
        for kind in ("R_390_PC32DBL", "R_390_64"):
            if kind not in relocs:
                print(f"FAIL: {kind} missing from the s390x ELF object")
                return 1
    print("PASS s390x freestanding runs and ELF relocations")
    return 0


if __name__ == "__main__":
    sys.exit(main())
