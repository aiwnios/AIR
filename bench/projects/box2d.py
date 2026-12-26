#!/usr/bin/env python3
"""Opt-in headless Box2D v3.0.0/SIMDe corpus (single-core Linux x86-64)."""
import argparse
import json
import os
import platform
import random
import statistics
import subprocess
import sys
import time
from pathlib import Path

import box2d_upstream

from run import CASES, executable, git_output, nonnegative, positive, sha256, source_pin

SIMDE_TREE = "8570e3c1c237057bb0299d835a5f0366a166075b"
# Fixed GNU/Clang O2/O3 reference results, at 1 warmup + 8 measured steps.
ORACLES = {
    "large": "large 8 bodies=5051 shapes=5051 contacts=14950 joints=0 move=5050 state=fe46ae769d9bbdf4",
    "many": "many 8 bodies=22001 shapes=22020 contacts=58000 joints=0 move=22000 state=6d68c9fe502f8922",
    "joints": "joints 8 bodies=10000 shapes=10000 contacts=0 joints=19800 move=9993 state=a90597fa12c47e75",
    "queries": "queries 65536 hits=510021 per_query_count_hash=82a2002fb52bf962",
}


def compile_tu(argv, log):
    before = time.monotonic()
    with log.open("w") as stream:
        p = subprocess.Popen(argv, stdout=stream, stderr=subprocess.STDOUT)
        _, status, usage = os.wait4(p.pid, 0)
        p.returncode = os.waitstatus_to_exitcode(status)
    return dict(command=list(map(str, argv)), rc=p.returncode, log=str(log),
                wall=time.monotonic() - before, cpu=usage.ru_utime + usage.ru_stime,
                rss_kib=usage.ru_maxrss)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--source-root", required=True, type=Path, help="contains prepared box2d checkout")
    p.add_argument("--out", required=True, type=Path, help="must be a new directory outside the checkouts")
    p.add_argument("--gcc", default="gcc", help="fixed harness compiler and mandatory reference")
    p.add_argument("--cc", action="append", default=[], help="additional engine compiler executable; repeat")
    p.add_argument("--opt", choices=["O2", "O3"], default="O2")
    p.add_argument("--isa", choices=["avx2", "sse2", "nonative"], default="avx2")
    p.add_argument("--cpu", type=nonnegative, help="one allowed logical CPU (defaults to first)")
    p.add_argument("--build-only", action="store_true", help="build without launching any workload")
    p.add_argument("--upstream-benchmark", action="store_true", help="also build, but do not execute, the five-scene upstream CLI")
    p.add_argument("--cxx", default="g++", help="host C++ compiler/linker for upstream enkiTS only")
    p.add_argument("--rounds", type=positive, default=3, help="randomized rounds, including GCC A/A")
    a = p.parse_args()
    if sys.platform != "linux" or platform.machine() != "x86_64":
        p.error("this runner currently supports native Linux x86-64")
    if a.isa == "avx2" and "avx2" not in Path("/proc/cpuinfo").read_text().split():
        p.error("AVX2 unavailable; try --isa sse2")
    cpu = min(os.sched_getaffinity(0)) if a.cpu is None else a.cpu
    if cpu not in os.sched_getaffinity(0):
        p.error("--cpu must be in this process's affinity mask")
    os.sched_setaffinity(0, {cpu})
    src, out = a.source_root.resolve() / "box2d", a.out.resolve()
    pin = source_pin(src, "box2d")
    enki = a.source_root.resolve() / "enkits"
    if a.upstream_benchmark:
        enki_pin = source_pin(enki,"enkits")
        if git_output(enki,"status","--porcelain","--untracked-files=all","--ignored","--","src"):
            p.error("scheduler sources have local or extra files")
        cxx = executable(a.cxx)
    if git_output(src, "rev-parse", "HEAD:extern/simde") != SIMDE_TREE:
        p.error("SIMDe vendor tree mismatch")
    if git_output(src, "status", "--porcelain", "--untracked-files=all", "--", "src", "extern/simde", "include", "benchmark"):
        p.error("benchmark source/include directories contain local modifications or extra files")
    air = Path(__file__).resolve().parents[2]
    if any(out == x or x in out.parents for x in (air, src, enki)):
        p.error("use an output directory outside the AIR and Box2D checkouts")
    if out.exists():
        p.error("--out must not exist; stale objects and results cannot be reused")
    gcc = executable(a.gcc)
    comps = [gcc] + [executable(x) for x in a.cc]
    if len(set(comps)) != len(comps):
        p.error("duplicate compiler (GCC reference is already included)")
    out.mkdir(parents=True)
    env = {"platform": platform.platform(), "cpu": cpu, "cpu_model": next((ln.split(":",1)[1].strip()
           for ln in Path("/proc/cpuinfo").read_text().splitlines() if ln.startswith("model name")), None)}
    report = dict(pin=pin, simde_tree=SIMDE_TREE, environment=env, opt=a.opt, isa=a.isa,
                  oracles=ORACLES, host_commands=[], builds=[], runs=[], summary=[])
    if a.upstream_benchmark:
        report["upstream_scheduler"] = dict(**enki_pin,host_cxx=cxx,host_cxx_sha256=sha256(cxx))
    dest = out / "results.json"

    def save():
        dest.write_text(json.dumps(report, indent=2) + "\n")

    def host(argv):
        argv = list(map(str, argv))
        report["host_commands"].append(argv)
        return subprocess.run(argv, check=True)

    # Keep these orchestration objects byte-identical across ALL tested engines.
    common = ["-std=gnu17", "-DNDEBUG", "-ffp-contract=off", "-I" + str(src / "include")]
    h = out / "host"; h.mkdir()
    harness = [CASES / "box2d_steps.c", CASES / "box2d_queries.c"] + [
        src / "benchmark" / (name + ".c") for name in ("joint_grid", "large_pyramid", "many_pyramids")]
    for f in harness:
        host([gcc, "-O2", *common, "-c", f, "-o", h / (f.stem + ".o")])
    report["host_object_sha256"] = {f.name: sha256(f) for f in sorted(h.glob("*.o"))}
    flags = {"avx2": ["-mavx2"], "sse2": ["-msse2", "-mno-avx"],
             # SIMDe 0.8.0's C11 fallback for simde_mm_sfence uses the
             # standard names without including their header. Supply it
             # uniformly to every compiler, only for this portable mode.
             "nonative": ["-msse2", "-mno-avx", "-DSIMDE_NO_NATIVE",
                          "-include", "stdatomic.h"]}[a.isa]
    srcs = [src / f for f in git_output(src, "ls-files", "src/*.c").splitlines()]
    if len(srcs) != 35:
        p.error("expected 35 pinned engine C translation units")
    engines = {}
    failed = False
    for i, cc in enumerate(comps):
        key = str(i) + "-" + Path(cc).name
        d = out / key; d.mkdir()
        b = dict(key=key, compiler=cc, sha256=sha256(cc),
                 version=subprocess.check_output([cc, "--version"], text=True).splitlines()[0], tus=[])
        report["builds"].append(b)
        objs = []
        for f in srcs:
            obj = d / (f.stem + ".o")
            rec = compile_tu([cc, "-" + a.opt, *common, *flags, "-I" + str(src / "extern/simde"),
                              "-I" + str(src / "src"), "-c", f, "-o", obj], obj.with_suffix(".log"))
            if rec["rc"] == 0:
                rec["object_sha256"] = sha256(obj)
                objs.append(obj)
            rec["file"] = str(f.relative_to(src))
            b["tus"].append(rec)
        b["objects_built"] = len(objs)
        b["complete"] = len(objs) == len(srcs)
        save()
        print(f"{key}: {len(objs)}/{len(srcs)} engine TUs compiled", flush=True)
        if not b["complete"]:
            failed = True
            continue
        b["engine_text_bytes"] = sum(int(cols[1]) for line in
            subprocess.check_output(["size", "-A", *objs], text=True).splitlines()
            if len(cols := line.strip().split()) >= 3 and cols[0].startswith(".text"))
        host(["ar", "rcs", d / "libbox2d.a", *objs])
        for kind, shell in [("steps", "box2d_steps"), ("queries", "box2d_queries")]:
            scene_objs = ["many_pyramids"] if kind == "queries" else ["joint_grid", "large_pyramid", "many_pyramids"]
            host([gcc, h / (shell + ".o"), *(h / (x + ".o") for x in scene_objs),
                  d / "libbox2d.a", "-lm", "-pthread", "-o", d / kind])
        if a.upstream_benchmark:
            b["upstream_driver"] = box2d_upstream.build(src,enki,d/"upstream",d/"libbox2d.a",
                                                        cc,cxx,a.opt,flags,compile_tu,sha256)
            upstream = b["upstream_driver"]
            print(key,"official upstream CLI:",upstream.get("later_command","BUILD FAILED"),flush=True)
            failed |= not upstream["ready"]
        engines[key] = d
        save()

    if a.build_only:
        report["runtime_status"]="not requested"; save(); return int(failed)
    gcc_key = report["builds"][0]["key"]
    if gcc_key not in engines:
        print("GCC reference failed; no runtime comparison", file=sys.stderr)
        return 1
    rng = random.Random(47937)
    for rnd in range(a.rounds):
        for case, oracle in ORACLES.items():
            entries = [(k, "regular") for k in engines] + [(gcc_key, "AA")]
            rng.shuffle(entries)
            for k, slot in entries:
                d = engines[k]
                argv = [d / "queries"] if case == "queries" else [d / "steps", case, "8"]
                run = subprocess.run(argv, text=True, capture_output=True)
                valid = run.returncode == 0 and run.stdout.strip() == oracle
                row = dict(engine=k, case=case, round=rnd, slot=slot, command=list(map(str, argv)),
                           rc=run.returncode, stdout=run.stdout.strip(), stderr=run.stderr.strip(), valid=valid)
                if valid:
                    try:
                        tag, *items = run.stderr.split()
                        if tag != "METRIC":
                            raise ValueError("missing METRIC")
                        metrics = dict(t.split("=") for t in items)
                        row.update(wall=float(metrics["wall"]), cpu=float(metrics["cpu"]),
                                   rss_kib=int(metrics["rss_kib"]), engine_bytes=int(metrics["engine_bytes"]))
                    except (ValueError, KeyError):
                        row["valid"] = False
                failed |= not row["valid"]
                report["runs"].append(row)
                save()
    for case in ORACLES:
        for k in engines:
            vals = [r for r in report["runs"] if r["engine"] == k and r["case"] == case and r["slot"] == "regular"]
            if len(vals) == a.rounds and all(r["valid"] for r in vals):
                n = 65536 if case == "queries" else 8
                report["summary"].append(dict(case=case, engine=k, n=len(vals),
                    median_us_per_unit=1e6*statistics.median(r["wall"] for r in vals)/n,
                    median_cpu_us_per_unit=1e6*statistics.median(r["cpu"] for r in vals)/n,
                    median_peak_rss_kib=statistics.median(r["rss_kib"] for r in vals)))
    save()
    print("Raw commands, failed TU names/logs, oracles, and A/A runs:", dest)
    return int(failed)


if __name__ == "__main__":
    sys.exit(main())
