#!/usr/bin/env python3
"""Compare AIRcc's record/array/bit-field layout with the host GCC/Clang."""
import argparse
import difflib
from pathlib import Path
import shutil
import subprocess as sp
import sys
import tempfile

HERE = Path(__file__).resolve().parent
SOURCE = HERE / "layout.c"
MARKER = "LAYOUT_PROBE_DONE"


def compile_and_run(cc, source, exe, extra=()):
    build = sp.run([cc, "-std=c23", *extra, source, "-o", exe],
                   text=True, capture_output=True, timeout=120)
    if build.returncode:
        raise RuntimeError(f"{cc} failed to compile {source}:\n{build.stdout}{build.stderr}")
    run = sp.run([exe], text=True, capture_output=True, timeout=60)
    if run.returncode:
        raise RuntimeError(f"{exe} exited {run.returncode}:\n{run.stdout}{run.stderr}")
    lines = run.stdout.splitlines()
    if MARKER not in lines:
        raise RuntimeError(f"{exe} did not finish the probe:\n{run.stdout}{run.stderr}")
    return lines


def check(args, work):
    reference = {}
    candidates = [("gcc", args.cc)] if args.cc else []
    clang = args.clang or shutil.which("clang")
    if clang:
        candidates.append(("clang", clang))
    if not candidates:
        print("no host C compiler to compare against", file=sys.stderr)
        return 77
    for name, cc in candidates:
        reference[name] = compile_and_run(cc, str(SOURCE), str(work / f"layout-{name}"),
                                          ("-O2", "-Wno-overflow"))
    baseline_name = next(iter(reference))
    baseline = reference[baseline_name]
    for opt in ("-O0", "-O2"):
        aircc = compile_and_run(args.aircc, str(SOURCE), str(work / f"layout-aircc{opt}"), (opt,))
        for name, lines in reference.items():
            if aircc != lines:
                diff = "\n".join(difflib.unified_diff(lines, aircc,
                                                     fromfile=f"{name} {opt}",
                                                     tofile="aircc", lineterm=""))
                raise RuntimeError(f"AIRcc layout differs from {name} at {opt}:\n{diff}")
        if aircc != baseline:
            raise RuntimeError("host compilers disagree with each other")
    print(f"AIRcc layout matches {', '.join(reference)} at -O0 and -O2")
    return 0


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--aircc", type=Path, required=True)
    parser.add_argument("--cc", required=True)
    parser.add_argument("--clang")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="air-reflection-layout-") as path:
        try:
            return check(args, Path(path))
        except RuntimeError as error:
            print(error, file=sys.stderr)
            return 1


if __name__ == "__main__":
    sys.exit(main())
