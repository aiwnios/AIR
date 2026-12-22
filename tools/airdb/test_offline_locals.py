#!/usr/bin/env python3
"""Check the offline `airdb elf <exe> locals NAME` command.

Builds a small probe with the host compiler, then requires the DWARF locals
of a function to match the declarations reported by the `function` command.
"""
import argparse
import json
import shutil
import subprocess as sp
import sys
import tempfile
from pathlib import Path

SOURCE = """\
struct point { int x; long y; };

__attribute__((noinline)) long probe_locals(int seed, struct point *p) {
  long widened = seed;
  struct point copy = *p;
  return widened + copy.x + copy.y;
}

int main(void) {
  struct point p = {2, 3};
  return probe_locals(4, &p) == 9 ? 0 : 1;
}
"""


def run(cmd):
    return sp.run([str(c) for c in cmd], capture_output=True, text=True, timeout=120)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--airdb", required=True, type=Path)
    p.add_argument("--cc", default="cc")
    args = p.parse_args()
    if sys.platform != "linux":
        print("skip: ELF fixture")
        return 77
    airdb = args.airdb.resolve(strict=True)
    if not shutil.which(args.cc):
        print(f"skip: no C compiler {args.cc!r}")
        return 77
    with tempfile.TemporaryDirectory(prefix="airdb-locals-") as directory:
        work = Path(directory)
        src = work / "probe.c"
        exe = work / "probe"
        src.write_text(SOURCE)
        built = run([args.cc, "-g", "-O0", "-fno-omit-frame-pointer", src, "-o", exe])
        assert built.returncode == 0, (built.returncode, built.stderr)
        got = run([airdb, "elf", exe, "locals", "probe_locals"])
        assert got.returncode == 0, got.stderr
        data = json.loads(got.stdout)
        assert data["function"] == "probe_locals", data
        names = {v["name"] for v in data["locals"]}
        assert {"seed", "p", "widened", "copy"} <= names, names
        assert all(v["type"] for v in data["locals"]), data

        # The function command exposes the same declarations.
        fn_cmd = run([airdb, "elf", exe, "function", "probe_locals"])
        assert fn_cmd.returncode == 0, fn_cmd.stderr
        fn = json.loads(fn_cmd.stdout)
        assert fn["declarations"] == data["locals"], (fn["declarations"], data["locals"])

        missing = run([airdb, "elf", exe, "locals", "no_such_function"])
        assert missing.returncode == 3 and not missing.stdout, (missing.returncode, missing.stdout)
        print(f"offline locals OK: {sorted(names)}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
