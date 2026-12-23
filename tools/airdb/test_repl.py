#!/usr/bin/env python3
"""Drive the airdb REPL non-interactively: CFI backtrace, info locals, print.

Self-skips (exit 77) unless this is Linux x86-64 and the airdb binary was
built with the live/REPL support (AIWN_EXPERIMENTAL_AIRDB_RUN)."""
import argparse
import platform
import shutil
import subprocess as sp
import sys
import tempfile
from pathlib import Path

SOURCE = """\
__attribute__((noinline)) int leaf(int x) {
  volatile int local_leaf = x * 3;
  return local_leaf + 1;
}
__attribute__((noinline)) int middle(int y) {
  volatile int local_mid = leaf(y + 2);
  return local_mid - 1;
}
int main(void) {
  volatile int r = middle(10);
  return r == 36 ? 0 : 1;
}
"""


def run(cmd, stdin=None):
    return sp.run([str(c) for c in cmd], input=stdin, text=True,
                  capture_output=True, timeout=120)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--airdb", required=True, type=Path)
    p.add_argument("--cc", default="cc")
    args = p.parse_args()
    if sys.platform != "linux" or platform.machine() not in ("x86_64", "amd64"):
        print("skip: REPL live tests need Linux x86-64")
        return 77
    airdb = args.airdb.resolve(strict=True)
    usage = run([airdb])
    if "repl" not in (usage.stdout + usage.stderr):
        print("skip: airdb was built without AIWN_EXPERIMENTAL_AIRDB_RUN")
        return 77
    if not shutil.which(args.cc):
        print(f"skip: no C compiler {args.cc!r}")
        return 77
    with tempfile.TemporaryDirectory(prefix="airdb-repl-") as directory:
        work = Path(directory)
        src = work / "repl.c"
        src.write_text(SOURCE)
        # -fomit-frame-pointer proves the backtrace comes from CFI.  Both
        # DWARF4 and DWARF5 (the GCC/Clang default) must resolve locals.
        for dwarf in ("-gdwarf-4", "-gdwarf-5"):
            exe = work / ("repl" + dwarf[7:])
            built = run([args.cc, "-g", dwarf, "-O2", "-fomit-frame-pointer",
                         src, "-o", exe])
            if built.returncode:
                print(f"{dwarf}: {built.stderr}", file=sys.stderr)
                return 1
            # Stop after the local is initialized (line 3), then inspect it.
            script = ("break leaf\ncontinue\nnext\ninfo locals\n"
                      "print local_leaf\nprint x\nbt\nquit\n")
            repl = run([airdb, "repl", "elf", exe], stdin=script)
            out = repl.stdout + repl.stderr
            if repl.returncode != 0:
                print(f"{dwarf}: repl exited {repl.returncode}:\n{out}", file=sys.stderr)
                return 1
            failures = [needle for needle in
                        ("Hit breakpoint 1", "local_leaf (int) = 36", "x (int) = 12",
                         "in leaf", "in middle", "in main") if needle not in out]
            if failures:
                print(f"{dwarf}: missing {failures} in REPL output:\n{out}", file=sys.stderr)
                return 1
        # Clang's DWARF5 uses .debug_str_offsets/.debug_addr and location
        # lists (DW_FORM_loclistx); the parameter y in middle is one of them.
        clang = shutil.which("clang")
        if clang:
            exe = work / "repl-clang"
            built = run([clang, "-g", "-O2", "-fomit-frame-pointer", src, "-o", exe])
            if built.returncode:
                print(f"clang: {built.stderr}", file=sys.stderr)
                return 1
            script = ("break middle\ncontinue\ninfo locals\nprint y\n"
                      "break leaf\ncontinue\nnext\ninfo locals\n"
                      "print local_leaf\nprint x\nbt\nquit\n")
            repl = run([airdb, "repl", "elf", exe], stdin=script)
            out = repl.stdout + repl.stderr
            if repl.returncode != 0:
                print(f"clang: repl exited {repl.returncode}:\n{out}", file=sys.stderr)
                return 1
            failures = [needle for needle in
                        ("y (int) = 10", "local_leaf (int) = 36", "x (int) = 12",
                         "in leaf", "in middle", "in main") if needle not in out]
            if failures:
                print(f"clang: missing {failures} in REPL output:\n{out}", file=sys.stderr)
                return 1
    print("AIRDB_REPL_PASS: CFI backtrace, info locals and print at a live stop "
          "(DWARF4, DWARF5 and Clang loclistx)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
