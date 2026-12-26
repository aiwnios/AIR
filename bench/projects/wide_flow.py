"""Matched native AIRcc comparison. Requires prepared sqlite, lua and tcc trees."""
import argparse
import csv
import hashlib
import json
import resource
import os
from pathlib import Path
import statistics
import subprocess
import sys
import tempfile
import time
from native_cross_policy import cross_options

CASES = Path(__file__).resolve().parent / "cases"


def workload(src, project):
    root = src / project
    flags = ["-I" + str(root)]
    if project == "sqlite":
        flags += ["-DB_SQLITE", "-DSQLITE_THREADSAFE=0", "-DSQLITE_OMIT_LOAD_EXTENSION"]
        return [root / "sqlite3.c", CASES / "bench.c"], flags, ["800", "index"]
    if project == "lua":
        files = sorted(p for p in root.glob("*.c") if p.stem not in ("ltests", "onelua"))
        return files, flags + ["-DLUA_USE_LINUX"], [CASES / "lua.lua", "10"]
    flags += ["-DONE_SOURCE=1"]
    return [root / "tcc.c"], flags, ["-B" + str(root), "-c", root / "tcc.c", *flags, "-o", "self.o"]


def measure(directory, cc, mode, level, project, src, runs, cross=False):
    files, flags, args = workload(src, project)
    env = os.environ.copy()
    env.pop("AIR_WIDE_FLOW", None)
    env.pop("AIR_CROSS_SSA", None)
    env.pop("AIR_CROSS_SSA_TRACE", None)
    report = directory / "report.jsonl"
    if cross:
        env["AIR_OPT_REPORT"] = str(report)
    if mode == "on" and not cross:
        env["AIR_WIDE_FLOW"] = "1"

    def run(cmd):
        result = subprocess.run(cmd, cwd=directory, env=env, capture_output=True, timeout=180)
        if result.returncode:
            sys.stderr.buffer.write(result.stderr)
            result.check_returncode()
        return result

    opts = ["-std=gnu11", level, "-D_GNU_SOURCE", "--air-dom-gvn", "--air-simple-pre", "--air-licm"]
    if cross:
        cross_options(cc, opts, env, ssa=mode == "on")
    objects = [directory / (p.stem + ".o") for p in files]
    def cpu():
        usage = resource.getrusage(resource.RUSAGE_CHILDREN)
        return usage.ru_utime + usage.ru_stime

    before = cpu()
    start = time.monotonic()
    for path, obj in zip(files, objects):
        run([cc, *opts, *flags, "-c", path, "-o", obj])
    compile_ms = (time.monotonic() - start) * 1000
    cpu_ms = (cpu() - before) * 1000
    metrics = ()
    if cross:
        spills = sum(json.loads(line)["spills"] for line in report.read_text().splitlines())
        asm = run(["objdump", "-d", "--no-show-raw-insn", "-M", "intel", *objects]).stdout
        frames = sum((b"[rbp" in line or b"[rsp" in line) and b"lea " not in line
                     for line in asm.splitlines())
        metrics = (round(cpu_ms, 3), spills, frames)
    hashes = [hashlib.sha256(o.read_bytes()).digest() for o in objects]
    run(["gcc", "-no-pie", *objects, "-lm", "-ldl", "-lpthread", "-o", "exe"])
    text = int(run(["size", "exe"]).stdout.splitlines()[1].split()[0])
    times = []
    answers = set()
    for _ in range(runs + 1):
        start = time.monotonic()
        result = run(["./exe", *args])
        elapsed = time.monotonic() - start
        if project == "tcc":
            output = (directory / "self.o").read_bytes()
        else:
            elapsed = float(result.stderr.split(b"BENCH ")[1].split()[0])
            output = result.stdout
        answers.add(hashlib.sha256(output).hexdigest())
        times.append(1000 * elapsed)
    if len(answers) != 1:
        raise RuntimeError("unstable output")
    return (round(compile_ms, 3), text, round(statistics.median(times[1:]), 3),
            answers.pop(), hashlib.sha256(b"".join(hashes)).hexdigest(), *metrics)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("source-root", "baseline", "candidate"):
        parser.add_argument("--" + name, type=Path, required=True)
    parser.add_argument("--cpu", type=int)
    parser.add_argument("--rounds", type=int, default=3)
    parser.add_argument("--runs", type=int, default=3)
    parser.add_argument("--cross", action="store_true", help="compare cross-block SSA to exact main")
    args = parser.parse_args()
    if args.cpu is not None:
        os.sched_setaffinity(0, {args.cpu})
    writer = csv.writer(sys.stdout)
    writer.writerow(["project", "level", "round", "mode", "compile_ms", "text", "run_ms",
                     "result_sha256", "object_set_sha256"] +
                    (["compile_cpu_ms", "spill_slots", "frame_operands"] if args.cross else []))
    for project in ("sqlite", "lua", "tcc"):
        for level in ("-O2", "-O3"):
            for index in range(args.rounds):
                modes = ["base", "off", "on"]
                results = {}
                for mode in modes[index % 3:] + modes[:index % 3]:
                    cc = args.baseline if mode == "base" else args.candidate
                    with tempfile.TemporaryDirectory() as work:
                        row = measure(Path(work), cc.resolve(), mode, level, project,
                                      args.source_root.resolve(), args.runs, args.cross)
                    results[mode] = row
                    writer.writerow([project, level, index, mode, *row])
                    sys.stdout.flush()
                if len({r[3] for r in results.values()}) != 1:
                    raise RuntimeError("workload outputs disagree")
                if results["base"][4] != results["off"][4]:
                    raise RuntimeError("off-path object mismatch")


if __name__ == "__main__":
    main()
