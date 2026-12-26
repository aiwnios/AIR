#!/usr/bin/env python3
"""Prepare the pinned project checkouts outside the AIR repository."""

import argparse
import shlex
import subprocess
from pathlib import Path

from run import PINS, PROJECTS, positive, source_pin


def command(args, cwd=None):
    args = [str(x) for x in args]
    print("+", shlex.join(args), flush=True)
    subprocess.run(args, cwd=cwd, check=True)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--source-root", type=Path, required=True)
    p.add_argument("--project", choices=(*PROJECTS, "libdeflate", "box2d", "enkits"), action="append", help="repeat to select, default all projects")
    p.add_argument("--with-tcc", action="store_true", help="also prepare pinned TinyCC comparator")
    p.add_argument("--verify-only", action="store_true", help="check existing pins without cloning or modifying")
    p.add_argument("--build-support", action="store_true", help="generate SQLite amalgamation and/or build TinyCC")
    p.add_argument("--jobs", type=positive, default=2)
    args = p.parse_args()
    root = args.source_root.resolve()
    if args.verify_only and args.build_support:
        p.error("--verify-only cannot build support artifacts")
    # The source clones and their generated files are external inputs, never
    # vendor them into AIR. Require a separate directory outside this repo.
    air_root = Path(__file__).resolve().parents[2]
    if root == air_root or air_root in root.parents:
        p.error("--source-root must be outside the AIR checkout")
    if not args.verify_only:
        root.mkdir(parents=True, exist_ok=True)
    names = list(dict.fromkeys(args.project or PROJECTS))
    if args.with_tcc:
        names.append("tcc")
    for name in names:
        repo = root / name
        sha, url = PINS[name]
        if not repo.exists() and not args.verify_only:
            repo.mkdir()
            command(["git", "init", "-q", repo])
            command(["git", "-C", repo, "remote", "add", "origin", url])
            command(["git", "-C", repo, "fetch", "--depth", "1", "origin", sha])
            command(["git", "-C", repo, "checkout", "-q", "--detach", "FETCH_HEAD"])
        pin = source_pin(repo, name)
        print(f"{name}: {pin['commit']}")
    if args.build_support and "sqlite" in names:
        repo = root / "sqlite"
        if not (repo / "sqlite3.c").is_file() or not (repo / "sqlite3.h").is_file():
            command(["./configure", "--disable-shared", "--disable-readline"], cwd=repo)
            command(["make", "-j", args.jobs, "sqlite3.c"], cwd=repo)
        source_pin(repo, "sqlite")
    if args.build_support and "tcc" in names:
        repo = root / "tcc"
        if not (repo / "tcc").is_file() or not (repo / "libtcc1.a").is_file():
            command(["./configure", "--cc=gcc"], cwd=repo)
            command(["make", "-j", args.jobs], cwd=repo)
        source_pin(repo, "tcc")


if __name__ == "__main__":
    main()
