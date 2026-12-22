#!/usr/bin/env python3
"""Time a checked common SysV driver calling separately compiled callee objects."""
import argparse
import os
from pathlib import Path
import statistics
import subprocess as sp
import tempfile

SRC = Path(__file__).with_name("bench-calls.c")
NAMES = ("nine-gp", "indirect-nine-gp", "variadic-nine-gp")

def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--candidate", required=True)
    parser.add_argument("--cpu", type=int, default=max(os.sched_getaffinity(0)))
    parser.add_argument("--runs", type=int, default=9)
    opt = parser.parse_args()
    if opt.runs < 1:
        parser.error("--runs must be positive")
    compilers = [("air", opt.candidate), ("gcc", "gcc"), ("clang", "clang")]
    values = {}
    with tempfile.TemporaryDirectory(prefix="aircc-call-bench-") as tmp:
        tmp = Path(tmp)
        host = tmp/"host.o"
        sp.run(["gcc", "-O2", "-std=c23", "-DBENCH_HOST", "-c", SRC, "-o", host], check=True)
        for tag, cc in compilers:
            obj = tmp/(tag+".o")
            sp.run([cc, "-O2", "-std=c23", "-c", SRC, "-o", obj], check=True)
            sp.run(["gcc", host, obj, "-o", tmp/tag], check=True)
        os.sched_setaffinity(0, {opt.cpu})
        for i in range(opt.runs):
            cut = i % len(compilers)
            for tag,_ in compilers[cut:] + compilers[:cut]:
                for line in sp.check_output([tmp/tag], text=True).splitlines():
                    case, ns, digest = line.split()
                    values.setdefault((NAMES[int(case)], tag, int(digest)), []).append(float(ns))
    print(f"CPU {opt.cpu}. {opt.runs} runs of 250000 calls per mode. ns/call.")
    for (mode, tag, digest), v in sorted(values.items()):
        print(f"{mode:18} {tag:6} min {min(v):7.3f} median {statistics.median(v):7.3f}"
              f" max {max(v):7.3f} digest {digest}")

if __name__ == "__main__":
    main()
