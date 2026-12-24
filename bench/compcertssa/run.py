#!/usr/bin/env python3
"""Reproduce the native seven-kernel CompCertSSA/AIRcc comparison."""

import argparse
import hashlib
import json
import math
import platform
import re
import shlex
import shutil
import statistics
import subprocess
import sys
import time

try:
    import resource
except ImportError:
    resource = None
from pathlib import Path


SOURCE = Path(__file__).resolve().parent
KERNELS = (
    "map_add", "map_mix", "reduce_sum", "reduce_dot", "byte_count", "recur", "branch_fold"
)
VECTORS_OFF = (
    "--no-air-loop-vectorize", "--no-air-vector-ssa", "--no-air-frame-slp", "-fno-slp-vectorize"
)
VECTORS_ON = (
    "--air-loop-vectorize", "--air-vector-ssa", "--air-frame-slp", "-fslp-vectorize"
)
ARM_NAMES = ("cc-off", "cc-on", "air-o2", "air-o2-off", "air-o2-on", "air-o3", "air-o3-native", "gcc-o2")
TIMING = re.compile(r"kernel=(\d+) elapsed=([.\d]+) checksum=(\d+)")


def positive(value):
    n = int(value)
    if n < 1:
        raise argparse.ArgumentTypeError("must be positive")
    return n


def executable(name):
    path = shutil.which(name)
    if path is None:
        raise ValueError(f"not an executable: {name}")
    return str(Path(path).absolute())


def digest(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--aircc", default="aircc", help="native AIRcc driver executable")
    parser.add_argument("--compcert", default="ccomp", help="CompCertSSA ccomp executable, not stock CompCert")
    parser.add_argument("--gcc", default="gcc", help="GCC or path to executable")
    parser.add_argument("--objdump", default="objdump", help="GNU objdump for disassembly")
    parser.add_argument("--nm", default="nm", help="GNU nm for symbol sizes")
    parser.add_argument("--out", required=True, type=Path, help="new output directory")
    parser.add_argument("--profile", choices=("o2", "o3", "all"), default="all")
    parser.add_argument("--arm", action="append", choices=ARM_NAMES, help="custom compiler/opt arm selection, repeatable; overrides preset profiles")
    parser.add_argument("--baseline", choices=ARM_NAMES, help="custom baseline (default: first --arm)")
    parser.add_argument("--native", action="store_true", help="add AIR O3 -march=native (different ISA arm)")
    parser.add_argument("--cpu", type=int, help="pin all measurement processes using Linux taskset")
    parser.add_argument("--rounds", type=positive, help="timing rounds per kernel (default: one full rotation)")
    parser.add_argument("--compile-rounds", type=positive, default=1, help="compile measurements per arm (default: one measured build)")
    parser.add_argument("--reps", type=positive, default=4096, help="calls per timed invocation (max 1000000)")
    parser.add_argument("--kernel", action="append", choices=KERNELS, help="measure selected kernel(s), repeatable")
    parser.add_argument("--check-only", action="store_true", help="compile/link and check correctness; skip runtime timing loop")
    args = parser.parse_args()
    if args.reps > 1000000:
        parser.error("--reps must be at most 1000000")
    if args.cpu is not None and args.cpu < 0:
        parser.error("--cpu must be nonnegative")
    if args.native and args.profile == "o2":
        parser.error("--native applies to the o3 profile")
    if platform.system() != "Linux" or platform.machine() not in ("x86_64", "AMD64"):
        parser.error("the supported comparison target is x86-64 Linux")
    if args.baseline and not args.arm:
        parser.error("--baseline requires --arm")
    if args.arm and args.native:
        parser.error("select --arm air-o3-native directly for a custom matrix")
    matrices = {}
    if args.arm:
        selected = list(dict.fromkeys(args.arm))
        baseline = args.baseline or selected[0]
        if baseline not in selected:
            parser.error("--baseline must be one of the selected --arm values")
        matrices["custom"] = (baseline, [baseline, baseline + "-aa"] + [arm for arm in selected if arm != baseline])
        build_names = selected
    else:
        profiles = ("o2", "o3") if args.profile == "all" else (args.profile,)
        if "o2" in profiles:
            matrices["o2"] = ("cc-off", ["cc-off", "cc-off-aa", "cc-on", "air-o2", "air-o2-off", "gcc-o2"])
        if "o3" in profiles:
            arms = ["air-o2", "air-o2-aa", "air-o3"]
            if args.native:
                arms.append("air-o3-native")
            matrices["o3"] = ("air-o2", arms + ["cc-on", "gcc-o2"])
        build_names = list(dict.fromkeys(arm for _, arms in matrices.values() for arm in arms if not arm.endswith("-aa")))
        if "o2" in profiles:
            build_names.append("air-o2-on")
    try:
        gcc, objdump, nm = map(executable, (args.gcc, args.objdump, args.nm))
        aircc = executable(args.aircc) if any(name.startswith("air-") for name in build_names) else None
        compcert = executable(args.compcert) if any(name.startswith("cc-") for name in build_names) else None
        pin = [executable("taskset"), "-c", str(args.cpu)] if args.cpu is not None else []
    except ValueError as error:
        parser.error(str(error))
    out = args.out.resolve()
    # Never overwrite an earlier run, even on a failed build or oracle mismatch.
    out.mkdir(parents=True, exist_ok=False)
    commands = []

    def run(command, log=None, metrics=None, quiet=False):
        command = [str(x) for x in command]
        commands.append(command)
        (out / "commands.json").write_text(json.dumps(commands, indent=2) + "\n")
        if not quiet:
            print("+", shlex.join(command), flush=True)
        before_cpu = resource.getrusage(resource.RUSAGE_CHILDREN) if resource is not None and metrics is not None else None
        before_wall = time.perf_counter()
        result = subprocess.run(command, cwd=out, text=True, capture_output=True)
        if metrics is not None:
            metrics["wall_seconds"] = time.perf_counter() - before_wall
            if before_cpu is not None:
                after_cpu = resource.getrusage(resource.RUSAGE_CHILDREN)
                metrics["child_user_seconds"] = after_cpu.ru_utime - before_cpu.ru_utime
                metrics["child_system_seconds"] = after_cpu.ru_stime - before_cpu.ru_stime
                metrics["child_cpu_seconds"] = metrics["child_user_seconds"] + metrics["child_system_seconds"]
            else:
                metrics.update(child_user_seconds=None, child_system_seconds=None, child_cpu_seconds=None)
        if log:
            (out / log).write_text(result.stdout + result.stderr)
        if result.returncode:
            raise RuntimeError(f"command failed ({result.returncode}): {shlex.join(command)}\n"
                               f"{result.stdout}{result.stderr}")
        return result.stdout

    metadata = {
        "platform": platform.platform(), "machine": platform.machine(), "profiles": list(matrices),
        "cpu": args.cpu, "reps": args.reps, "rounds": args.rounds, "compile_rounds": args.compile_rounds,
        "native": "air-o3-native" in build_names, "matrices": matrices,
        "check_only": args.check_only, "compile_measurement_scope": "kernels.c translation unit, includes preprocessing and assembly, excludes linking",
        "source_sha256": {name: digest(SOURCE / name) for name in ("kernels.c", "driver.c", "run.py")},
        "tools": {},
    }
    for key, path, flag in (("aircc", aircc, "--version"), ("compcert", compcert, "-version"),
                            ("gcc", gcc, "--version"), ("objdump", objdump, "--version"), ("nm", nm, "--version")):
        if path is None:
            continue
        metadata["tools"][key] = {"path": path, "sha256": digest(path),
                                  "version": run([path, flag], f"{key}.version.txt").strip()}
    if compcert is not None:
        help_text = run([compcert, "--help"], "compcert.help.txt")
        if not re.search(r"(?m)^\s*-ssa\b[^\n]*\bon\b[^\n]*\boff\b", help_text):
            raise RuntimeError("Compiler does not advertise -ssa on/off; use the CompCertSSA compiler")
    (out / "results.json").write_text(json.dumps(metadata, indent=2) + "\n")

    kernels = SOURCE / "kernels.c"
    driver = SOURCE / "driver.c"
    gcc_flags = ["-O2", "-std=c99"]
    oracle_defines = [f"-D{name}=oracle_{name}" for name in KERNELS]
    common_builds = {"oracle": {}, "driver": {}}
    run([*pin, gcc, *gcc_flags, *oracle_defines, "-c", kernels, "-o", "oracle.o"], "oracle.build.log", common_builds["oracle"])
    run([*pin, gcc, *gcc_flags, "-c", driver, "-o", "driver.o"], "driver.build.log", common_builds["driver"])
    metadata["common_build_timings"] = common_builds
    all_builds = {
        "cc-off": [compcert, "-O2", "-ssa", "off"],
        "cc-on": [compcert, "-O2", "-ssa", "on"],
        "air-o2": [aircc, "-O2", "-std=c99"],
        "air-o2-off": [aircc, "-O2", "-std=c99", *VECTORS_OFF],
        "air-o2-on": [aircc, "-O2", "-std=c99", *VECTORS_ON],
        "air-o3": [aircc, "-O3", "-std=c99"],
        "air-o3-native": [aircc, "-O3", "-std=c99", "-march=native"],
        "gcc-o2": [gcc, *gcc_flags],
    }
    builds = {name: all_builds[name] for name in build_names}
    checks = {}
    compile_runs = {arm: [] for arm in builds}
    # Rotate compilation order on repeated measurements. One-round runs are
    # explicitly one observation, not a statistically controlled compile test.
    if args.compile_rounds > 1 and args.compile_rounds % len(build_names):
        print(f"warning: {args.compile_rounds} compile rounds is not a full rotation of {len(build_names)} arms", file=sys.stderr)
    for r in range(args.compile_rounds):
        shift = r % len(build_names)
        order = build_names[shift:] + build_names[:shift]
        for position, arm in enumerate(order):
            obj = arm + ".o"
            metrics = {"round": r, "position": position}
            run([*pin, *builds[arm], "-c", kernels, "-o", obj], f"{arm}.compile-{r}.log", metrics)
            metrics["object_sha256"] = digest(out / obj)
            compile_runs[arm].append(metrics)
    metadata["compile_timings"] = compile_runs
    metadata["build_flags"] = builds
    metadata["link_timings"] = {}
    for arm in builds:
        obj = arm + ".o"
        link_metrics = {}
        run([*pin, gcc, "driver.o", "oracle.o", obj, "-o", arm], arm + ".link.log", link_metrics)
        metadata["link_timings"][arm] = link_metrics
        run([objdump, "-d", "-M", "intel", obj], arm + ".asm")
        run([nm, "-S", "--size-sort", obj], arm + ".nm")
        checked = run([str(out / arm)], arm + ".check.log").strip()
        if checked != "2304 correct oracle comparisons":
            raise RuntimeError(f"unexpected correctness report for {arm}: {checked}")
        checks[arm] = {"check": checked, "object_sha256": digest(out / obj),
                       "repeated_objects_identical": len({trial["object_sha256"] for trial in compile_runs[arm]}) == 1}
        print(f"{arm}: {checked}", flush=True)

    def ms(value):
        return "n/a" if value is None else f"{1000 * value:.3f}"

    def median_metric(records, key):
        values = [record[key] for record in records if record[key] is not None]
        return statistics.median(values) if values else None

    compile_summary = {}
    print(f"\nCompile kernels.c ({args.compile_rounds} observation(s)/arm); common GCC link measured separately:")
    print(f"{'arm':<18} {'compile wall ms':>16} {'child CPU ms':>15} {'link wall ms':>14} {'link CPU ms':>13}")
    for arm, runs in compile_runs.items():
        wall = median_metric(runs, "wall_seconds")
        cpu = median_metric(runs, "child_cpu_seconds")
        link = metadata["link_timings"][arm]
        compile_summary[arm] = {"median_wall_seconds": wall, "median_child_cpu_seconds": cpu}
        print(f"{arm:<18} {ms(wall):>16} {ms(cpu):>15} {ms(link['wall_seconds']):>14} {ms(link['child_cpu_seconds']):>13}")
    metadata["compile_summary"] = compile_summary
    if "air-o2-on" in checks and "air-o2" in checks:
        # A useful indication of flag defaults, not a correctness requirement.
        metadata["explicit_vector_flags_match_default"] = (
            checks["air-o2"]["object_sha256"] == checks["air-o2-on"]["object_sha256"]
        )
    metadata["checks"] = checks
    (out / "results.json").write_text(json.dumps(metadata, indent=2) + "\n")
    if args.check_only:
        return

    for profile, (baseline, arms) in matrices.items():
        duplicate = baseline + "-aa"
        rounds = args.rounds or len(arms)
        if rounds % len(arms):
            print(f"warning: {profile}: {rounds} rounds is not a full rotation of {len(arms)} arms", file=sys.stderr)
        # Each cyclic order uses the same workload and varies position. One entire
        # rotation balances every arm's position; deliberately retain the A/A duplicate.
        selected = list(dict.fromkeys(args.kernel or KERNELS))
        summary = {}
        raw = []
        for name in selected:
            kernel_id = KERNELS.index(name)
            data = []
            checksums = set()
            for r in range(rounds):
                shift = r % len(arms)
                order = arms[shift:] + arms[:shift]
                times = {}
                for position, arm in enumerate(order):
                    binary = baseline if arm == duplicate else arm
                    output = run([*pin, out / binary, kernel_id, args.reps], quiet=True).strip()
                    match = TIMING.fullmatch(output)
                    if not match or int(match[1]) != kernel_id:
                        raise RuntimeError(f"invalid timing output: {output}")
                    elapsed = float(match[2])
                    if not math.isfinite(elapsed) or elapsed <= 0:
                        raise RuntimeError("nonpositive or invalid elapsed time")
                    checksums.add(int(match[3]))
                    times[arm] = elapsed
                    raw.append({"kernel": name, "round": r, "position": position, "arm": arm,
                                "seconds": elapsed, "checksum": int(match[3])})
                data.append(times)
            if len(checksums) != 1:
                raise RuntimeError(f"timed checksum mismatch for {name}: {checksums}")
            ratios = {arm: [row[arm] / row[baseline] for row in data] for arm in arms}
            summary[name] = {
                "median_ms": {arm: statistics.median(row[arm] * 1000 for row in data) for arm in arms},
                "median_ratio": {arm: statistics.median(ratios[arm]) for arm in arms},
                "aa_ratio_range": [min(ratios[duplicate]), max(ratios[duplicate])],
                "checksum": next(iter(checksums)),
            }
        result = {"baseline": baseline, "rounds": rounds, "kernel_results": summary, "raw_runs": raw,
                  "equal_weight_geomean_ratio": {
                      arm: math.exp(statistics.mean(math.log(row["median_ratio"][arm]) for row in summary.values()))
                      for arm in arms
                  }}
        metadata.setdefault("runtime_profiles", {})[profile] = result
        (out / "results.json").write_text(json.dumps(metadata, indent=2) + "\n")
        print(f"\n{profile}: median runtime ms ({rounds} rounds; baseline {baseline})")
        print(f"{'kernel':<16}" + "".join(f"{arm:>17}" for arm in arms) + f"{'A/A range':>19}")
        for name, row in summary.items():
            aa_min, aa_max = ((ratio - 1) * 100 for ratio in row["aa_ratio_range"])
            print(f"{name:<16}" + "".join(f"{row['median_ms'][arm]:>17.3f}" for arm in arms)
                  + f"{aa_min:>8.2f}%..{aa_max:<7.2f}%")
        print(f"{'geomean ratio':<16}" + "".join(f"{result['equal_weight_geomean_ratio'][arm]:>17.4f}" for arm in arms))


if __name__ == "__main__":
    main()
