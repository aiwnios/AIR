#!/usr/bin/env python3
"""Replay pinned preprocessor / compilation workloads from a verbose GCC make log."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import resource
import shlex
import subprocess
import tempfile
import time

STAGES = {"pp": ["-E", "-P"], "syntax": ["-fsyntax-only"],
          "o0": ["-O0", "-c"], "o2": ["-O2", "-c"]}


def load_flags(log, units):
    result = {}
    for line in log.read_text().splitlines():
        if not line.startswith("gcc ") or " -c " not in line:
            continue
        try:
            args = iter(shlex.split(line)[1:])
        except ValueError:
            # Ignore incomplete recipes in parallel make output. Required
            # units are checked below; never silently drop one.
            continue
        selected, source = [], None
        for value in args:
            if value in ("-o", "-MF", "-MQ", "-MT"):
                next(args)
            elif value.endswith(".c"):
                source = value
            elif not (value in ("-c", "-MMD", "-MD", "-MP")
                      or value.startswith(("-O", "-g", "-W", "-fvisibility=",
                                           "-fno-omit-frame-pointer", "-mno-omit-leaf-frame-pointer"))):
                selected.append(value)
        if source in units:
            result[source] = selected
    missing = set(units) - result.keys()
    if missing:
        raise ValueError(f"No recorded compile command for {sorted(missing)}")
    return result


def cpu():
    usage = resource.getrusage(resource.RUSAGE_CHILDREN)
    return usage.ru_utime + usage.ru_stime


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--project", required=True, choices=["git", "cpython"])
    parser.add_argument("--source", required=True, type=Path, help="Configured tree with generated upstream headers")
    parser.add_argument("--make-log", required=True, type=Path, help="Output of verbose build with CC=gcc")
    parser.add_argument("--headers", required=True, type=Path, help="Shared air-c23-include directory")
    parser.add_argument("--cc", required=True, action="append", metavar="NAME=/path/to/aircc")
    parser.add_argument("--rounds", default=5, type=int)
    parser.add_argument("--cpu", type=int, help="Reserved Linux logical CPU")
    parser.add_argument("--stages", nargs="+", choices=STAGES, default=list(STAGES))
    parser.add_argument("--verify", action="store_true", help="Compare exact pp and object bytes outside timed rounds")
    options = parser.parse_args()
    if options.rounds < 1:
        parser.error("--rounds must be positive")
    if options.cpu is not None:
        os.sched_setaffinity(0, {options.cpu})
        assert os.sched_getaffinity(0) == {options.cpu}
    units = json.loads(Path(__file__).with_name("units.json").read_text())[options.project]
    flags = load_flags(options.make_log, units)
    arms = [(name, str(Path(path).resolve(strict=True))) for name, path in (a.split("=", 1) for a in options.cc)]
    if len(set(name for name, _ in arms)) != len(arms):
        parser.error("--cc labels must be unique; use two labels for the same binary as an A/A control")
    env = dict(os.environ, AIRC23_INCLUDE=str(options.headers.resolve(strict=True)), SOURCE_DATE_EPOCH="1700000000")

    def build(binpath, unit, stage, target):
        cmd = [binpath, *flags[unit], *STAGES[stage]]
        if stage != "syntax":
            cmd.extend(["-o", str(target)])
        subprocess.run([*cmd, unit], check=True, cwd=options.source, env=env, stdout=subprocess.DEVNULL)

    if options.verify:
        with tempfile.TemporaryDirectory() as work:
            output = Path(work) / "unit.out"
            for stage in ("pp", "o2"):
                for unit in units:
                    hashes = []
                    for _, binpath in arms:
                        output.unlink(missing_ok=True)
                        build(binpath, unit, stage, output)
                        hashes.append(hashlib.sha256(output.read_bytes()).hexdigest())
                    if len(set(hashes)) != 1:
                        raise ValueError(f"{unit} {stage}: {hashes}")
    for rd in range(options.rounds):
        order = arms[rd % len(arms):] + arms[:rd % len(arms)]
        if (rd // len(arms)) % 2:
            order.reverse()
        for stage in options.stages:
            for name, exe in order:
                c = w = 0.0
                for unit in units:
                    begin_c, begin_w = cpu(), time.monotonic()
                    build(exe, unit, stage, os.devnull)
                    w += time.monotonic() - begin_w
                    c += cpu() - begin_c
                print(json.dumps(dict(project=options.project, round=rd, arm=name, stage=stage,
                                      n=len(units), wall=w, cpu=c)), flush=True)


if __name__ == "__main__":
    main()
