#!/usr/bin/env python3
"""Run the HolyC record layout probe through the bootstrap and self-host paths."""
import argparse
import os
from pathlib import Path
import shutil
import subprocess as sp
import tempfile

HERE = Path(__file__).resolve().parent
MARKER = "REFLECTION_HOLYC_LAYOUT_OK"


def run(*cmd, cwd=None, env=None):
    p = sp.run(cmd, cwd=cwd, env=env, text=True, capture_output=True, timeout=120)
    if p.returncode or MARKER not in p.stdout.splitlines():
        raise RuntimeError(f"{cmd!r} exited {p.returncode}\n{p.stdout}{p.stderr}")


def check(args):
    env = dict(os.environ, SDL_VIDEODRIVER="dummy", SDL_AUDIODRIVER="dummy", LC_ALL="C")
    with tempfile.TemporaryDirectory(prefix="reflection-holyc-", dir=args.drive) as tmp:
        source = Path(tmp) / "reflect.HC"
        shutil.copyfile(HERE / source.name, source)
        run(args.aircc, "-std=holyc", "--jit", source, cwd=tmp, env=env)
        for opt in ("none", "speed_and_size"):
            run(args.aiwnios, f"--jit-opt-level={opt}", "-t", args.drive, "-dFc",
                source.relative_to(args.drive), cwd=tmp, env=env)
    print("HolyC record, array and union layout passed on the bootstrap and self-host paths")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--aircc", type=Path, required=True)
    parser.add_argument("--aiwnios", type=Path, required=True)
    parser.add_argument("--drive", type=Path, required=True)
    args = parser.parse_args()
    try:
        check(args)
    except RuntimeError as error:
        print(error)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
