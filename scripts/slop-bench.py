#!/usr/bin/env python3
"""Slop benchmark: how much of the -O2 quality does the AIR pipeline recover
from deliberately sloppy input?

Each corpus entry is compiled twice with aircc, once with the frontend at
-O0 (sloppy AIR) and once at -O2 (reference), plus a GCC -O2 object for an
independent size reference.  The gap is reported per file as the -O0 excess
over -O2 in object bytes and in disassembled instruction count.

A preprocessed approximation (clang -E) is generated from each committed
source into the output directory, mirroring the "total bullshit C" shape
without committing machine-generated input.  Real EDG-transpiled C can be
dropped into the corpus directory later and is picked up automatically.
"""
import argparse
import os
from pathlib import Path
import re
import shutil
import subprocess as sp
import tempfile

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent


def run(cmd, cwd):
    cp = sp.run(cmd, cwd=cwd, stdout=sp.PIPE, stderr=sp.STDOUT, text=True)
    if cp.returncode:
        raise SystemExit(f"command failed ({cp.returncode}): {' '.join(map(str, cmd))}\n{cp.stdout[-2000:]}")
    return cp.stdout


def instructions(obj):
    out = run(["objdump", "-d", "--no-show-raw-insn", str(obj)], ROOT)
    return sum(1 for line in out.splitlines() if re.match(r"^\s+[0-9a-f]+:", line))


def compile_object(aircc, source, opt, work, tag):
    obj = work / f"{source.stem}-{tag}.o"
    run([str(aircc), opt, "-std=gnu11", "-D_GNU_SOURCE", "-c", str(source), "-o", str(obj)], ROOT)
    return obj.stat().st_size, instructions(obj)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--aircc", type=Path, default=ROOT / "build" / "aircc")
    p.add_argument("--corpus", type=Path, default=ROOT / "slop")
    p.add_argument("--out", type=Path)
    p.add_argument("--cc", default=os.environ.get("CC", "cc"))
    args = p.parse_args()
    aircc = args.aircc.resolve()
    if not aircc.is_file():
        raise SystemExit(f"missing aircc: {aircc}")
    if not shutil.which("objdump"):
        raise SystemExit("objdump is required")
    entries = sorted(args.corpus.glob("*.c"))
    if not entries:
        raise SystemExit(f"empty corpus: {args.corpus}")
    temp = Path(tempfile.mkdtemp(prefix="slop-bench-")) if not args.out else args.out
    temp.mkdir(parents=True, exist_ok=True)
    rows = []
    for source in entries:
        sizes = {}
        for tag, opt in (("O0", "-O0"), ("O2", "-O2")):
            sizes[tag] = compile_object(aircc, source, opt, temp, tag)
        gcc = temp / f"{source.stem}-gcc.o"
        run([args.cc, "-O2", "-c", str(source), "-o", str(gcc)], ROOT)
        gsize = gcc.stat().st_size
        rows.append((source.name, sizes["O0"], sizes["O2"], gsize))
        # Preprocessed approximation of the same source.
        pre = temp / f"{source.stem}-preprocessed.c"
        if shutil.which("clang"):
            pp = run(["clang", "-E", "-P", str(source)], ROOT)
            pre.write_text(pp)
            sizes = {}
            for tag, opt in (("O0", "-O0"), ("O2", "-O2")):
                sizes[tag] = compile_object(aircc, pre, opt, temp, f"pp{tag}")
            rows.append((pre.name, sizes["O0"], sizes["O2"], 0))
    print(f"{'file':38s} {'O0 bytes':>9s} {'O2 bytes':>9s} {'gap':>7s} "
          f"{'O0 ins':>8s} {'O2 ins':>8s} {'gap':>7s} {'gcc':>8s}")
    for name, o0, o2, g in rows:
        (b0, i0), (b2, i2) = o0, o2
        gapb = (b0 - b2) * 100.0 / b2 if b2 else 0.0
        gapi = (i0 - i2) * 100.0 / i2 if i2 else 0.0
        print(f"{name:38s} {b0:9d} {b2:9d} {gapb:6.1f}% {i0:8d} {i2:8d} {gapi:6.1f}% {g:8d}")
    if not args.out:
        shutil.rmtree(temp, ignore_errors=True)


if __name__ == "__main__":
    main()
