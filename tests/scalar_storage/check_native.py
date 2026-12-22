#!/usr/bin/env python3
"""Exercise the shared storage query and actual C23/HolyC native entry points."""
import argparse
import os
from pathlib import Path
import shutil
import subprocess as sp
import tempfile

HERE = Path(__file__).resolve().parent
MARKER = "SCALAR_STORAGE_NATIVE_OK"


def run(*cmd, cwd=None, env=None, marker=None):
    p = sp.run(cmd, cwd=cwd, env=env, text=True, capture_output=True, timeout=60)
    if p.returncode or (marker is not None and marker not in p.stdout.splitlines()):
        raise RuntimeError(f"{cmd!r} exited {p.returncode}\n{p.stdout}{p.stderr}")


def check(args, work):
    include = HERE.parent.parent / "include"
    exe = work / "query"
    run(args.cc, "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
        "-I", include, HERE / "check_query.c", "-o", exe)
    run(exe, marker="SCALAR_STORAGE_QUERY_OK")

    source = HERE / "native.c"
    for opt in ("-O0", "-O2"):
        for stage, suffix in (("-c", ".o"), ("-S", ".s")):
            out = work / ("main" + suffix)
            run(args.aircc, "-std=c23", opt, stage, source, "-o", out)
            if args.compare_aircc:
                previous = work / ("old" + suffix)
                run(args.compare_aircc, "-std=c23", opt, stage, source, "-o", previous)
                if previous.read_bytes() != out.read_bytes():
                    raise RuntimeError(f"{opt} {stage} differed from the baseline")
        run(args.aircc, "-std=c23", opt, source, "-o", exe)
        run(exe, marker=MARKER)

    env = dict(os.environ, SDL_VIDEODRIVER="dummy", SDL_AUDIODRIVER="dummy", LC_ALL="C")
    with tempfile.TemporaryDirectory(prefix="scalar-storage-", dir=args.drive) as tmp:
        hc = Path(tmp) / "native.HC"
        shutil.copyfile(HERE / hc.name, hc)
        run(args.aircc, "-std=holyc", "--jit", hc, cwd=work, env=env, marker=MARKER)
        for opt in ("none", "speed_and_size"):
            run(args.aiwnios, f"--jit-opt-level={opt}", "-t", args.drive, "-dFc",
                hc.relative_to(args.drive), env=env, marker=MARKER)
    print("C23 and HolyC scalar storage size, sign, offset and neighbor checks passed")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--aircc", type=Path, required=True)
    parser.add_argument("--aiwnios", type=Path, required=True)
    parser.add_argument("--drive", type=Path, required=True)
    parser.add_argument("--cc", required=True)
    parser.add_argument("--compare-aircc", type=Path)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="scalar-storage-check-") as path:
        check(args, Path(path))


if __name__ == "__main__":
    main()
