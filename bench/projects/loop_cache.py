"""Measure two changed SQLite kernels and the original scan/index workloads on pinned x64."""
import argparse
import csv
import os
from pathlib import Path
import subprocess as sp
import sys
import tempfile

from run import CASES, positive, sha256, source_pin


def run(*cmd, **kw):
    return sp.run(cmd, capture_output=True, check=True, text=True, **kw)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for key in ("aircc", "source-root"):
        parser.add_argument("--"+key, type=Path, required=True)
    parser.add_argument("--baseline", type=Path, help="compiler built from unchanged official base")
    parser.add_argument("--gcc-object", type=Path, help="previously built matching SQLite GCC oracle object")
    parser.add_argument("--cpu", type=int, required=True)
    parser.add_argument("--rounds", type=positive, default=9)
    args = parser.parse_args()
    os.sched_setaffinity(0, {args.cpu})
    project = args.source_root / "sqlite"
    print(source_pin(project, "sqlite"), file=sys.stderr)
    src = project / "sqlite3.c"
    print("amalgamation", sha256(src), file=sys.stderr)
    flags = ["-O3", "-std=gnu11", "-D_GNU_SOURCE", "-fno-asynchronous-unwind-tables",
             "-DSQLITE_THREADSAFE=0", "-DSQLITE_OMIT_LOAD_EXTENSION"]
    cases = {"look": ("direct", "10000"), "utf": ("direct", "1500"),
             "scan": ("sql", "7"), "index": ("sql", "800")}
    wr = csv.writer(sys.stdout, lineterminator="\n")
    wr.writerow(["case", "pair", "mode", "seconds", "checksum"])
    with tempfile.TemporaryDirectory() as temp:
        t = Path(temp)
        def app(mode, kind):
            return t / (mode + "-" + kind)
        for cc, mode in [(args.baseline, "base"), (args.aircc, "off"), (args.aircc, "on"), ("gcc", "gcc")]:
            if cc is None:
                continue
            obj = t / (mode+".o")
            if mode=="gcc" and args.gcc_object is not None:
                obj = args.gcc_object
            else:
                env = {k:v for k,v in os.environ.items() if not k.startswith("AIR_")}
                env.update(AIR_LOOP_CACHE_TRACE="1")
                opts = (["--air-loop-cache" if mode=="on" else "--no-air-loop-cache"]
                        if mode in ("on", "off") else [])
                log = run(cc, *flags, *opts, "-c", src, "-o", obj, env=env).stderr
                if mode=="on":
                    print(log, file=sys.stderr)
            print(mode, sha256(obj), run("size", obj).stdout, file=sys.stderr)
            if mode=="base":
                continue
            if mode=="off" and args.baseline:
                assert obj.read_bytes()==(t/"base.o").read_bytes()
            # Change only the test object's symbol visibility, never its body.
            export = t/"export.o"
            run("objcopy", "--globalize-symbol=sqlite3Utf8Read", obj, export)
            run("gcc", "-O2", "-I"+str(project), CASES/"loop_cache.c", export, "-lm", "-ldl", "-o", app(mode,"direct"))
            run("gcc", "-O2", "-DB_SQLITE", "-I"+str(project), CASES/"bench.c", obj, "-lm", "-ldl", "-o", app(mode,"sql"))
        def measure(mode, case):
            kind, repeats = cases[case]
            if kind=="direct":
                s, check = run(app(mode,kind),case,repeats).stdout.split()
            else:
                result = run(app(mode,kind),repeats,case)
                check = result.stdout.strip()
                s = next(x.split()[1] for x in result.stderr.splitlines() if x.startswith("BENCH "))
            return float(s), check
        for case in cases:
            _, oracle = measure("gcc",case)
            for pair in range(-1,args.rounds):
                modes = ("off","on") if pair%2==0 else ("on","off")
                for mode in modes:
                    seconds, checksum = measure(mode,case)
                    if checksum!=oracle:
                        raise ValueError(f"{case} {mode}: {checksum} != GCC {oracle}")
                    if pair>=0:
                        wr.writerow([case,pair,mode,seconds,checksum])
                sys.stdout.flush()

if __name__=="__main__":
    main()
