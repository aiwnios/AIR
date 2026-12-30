#!/usr/bin/env python3
"""Pinned native AIRcc/GCC/Clang/TCC project corpus (original 2026-12-19 workloads)."""

import argparse
import hashlib
import json
import math
import platform
import random
import re
import shlex
import shutil
import statistics
import subprocess
import sys
import time
from pathlib import Path

try:
    import resource
except ImportError:
    resource = None

ROOT = Path(__file__).resolve().parent
CASES = ROOT / "cases"
PINS = {name: (sha, url) for name, sha, url in
        (line.split() for line in (ROOT / "SOURCES.tsv").read_text().splitlines())}
COMPILERS = ("aircc", "gcc", "clang", "tcc", "ccomp")
PROJECTS = ("lz4", "xxhash", "zlib", "kissfft", "qoi", "stb", "minimp3", "cjson", "lua", "sqlite")
# Preserve the original benchmark workloads and repetition counts exactly.
WORK = {
    "lz4": ("lz4", ["2"]), "xxhash": ("xxhash", ["8"]), "zlib": ("zlib", ["1"]),
    "kissfft": ("kissfft", ["1400"]), "qoi": ("qoi", ["8"]), "stb": ("stb", ["4"]),
    "minimp3": ("minimp3", ["10"]), "cjson": ("cjson", ["6"]), "lua": ("lua", ["10"]),
    "sqlite-scan": ("sqlite", ["7", "scan"]), "sqlite-index": ("sqlite", ["800", "index"]),
}


# Keep WORK (also imported by other benchmark tools) and the default
# project suite unchanged. This experimental build has its own identity.
CJSON_INT = "cjson-integer-strtod"


def positive(value):
    n = int(value)
    if n < 1:
        raise argparse.ArgumentTypeError("must be positive")
    return n


def nonnegative(value):
    n = int(value)
    if n < 0:
        raise argparse.ArgumentTypeError("must be nonnegative")
    return n


def sha256(path):
    with Path(path).open("rb") as stream:
        h = hashlib.sha256()
        for chunk in iter(lambda: stream.read(1024 * 1024), b""):
            h.update(chunk)
    return h.hexdigest()


def executable(name):
    path = shutil.which(str(name))
    if path is None:
        raise ValueError(f"not an executable: {name}")
    return str(Path(path).absolute())


def git_output(repo, *args):
    return subprocess.check_output(["git", "-C", str(repo), *args], text=True).strip()


def source_pin(repo, name):
    if not (repo / ".git").exists():
        raise ValueError(f"missing pinned checkout: {repo}; see prepare.py")
    actual = git_output(repo, "rev-parse", "HEAD")
    expected, url = PINS[name]
    if actual != expected:
        raise ValueError(f"{name}: expected {expected}, found {actual}")
    if git_output(repo, "status", "--porcelain", "--untracked-files=no"):
        raise ValueError(f"{name}: tracked edits would invalidate the pinned corpus")
    return {"commit": actual, "url": url, "path": str(repo)}


def project_specs(src, projects):
    def paths(base, names):
        return [base / (name + ".c") for name in names.split()]

    z, l, s = (src / name for name in ("zlib", "lua", "sqlite"))
    # The original Lua glob covered all root-level tracked C sources except
    # ltests and onelua; use git's versioned list to exclude stray generated files.
    lua_sources = []
    if "lua" in projects:
        lua_sources = [l / p for p in sorted(git_output(l, "ls-files", "*.c").splitlines())
                       if "/" not in p and Path(p).stem not in ("ltests", "onelua")]
    return {
        "lz4": ("LZ4", src / "lz4/lib", paths(src / "lz4/lib", "lz4"), []),
        "xxhash": ("XXHASH", src / "xxhash", paths(src / "xxhash", "xxhash"),
                   ["-DXXH_VECTOR=0", "-U__SSE2__", "-U__AVX2__", "-U__AVX512F__", "-U__SIZEOF_INT128__"]),
        "zlib": ("ZLIB", z, paths(z, "adler32 compress crc32 deflate infback inffast inflate inftrees trees uncompr zutil"), []),
        "kissfft": ("FFT", src / "kissfft", paths(src / "kissfft", "kiss_fft"), []),
        "qoi": ("QOI", src / "qoi", [CASES / "qoi_impl.c"], []),
        "stb": ("STB", src / "stb/deprecated", [CASES / "stb_impl.c"], []),
        "minimp3": ("MP3", src / "minimp3", [CASES / "minimp3_impl.c"], []),
        "cjson": ("JSON", src / "cjson", paths(src / "cjson", "cJSON"), []),
        "lua": (None, l, lua_sources, ["-DLUA_USE_LINUX"]),
        "sqlite": ("SQLITE", s, paths(s, "sqlite3"), ["-DSQLITE_THREADSAFE=0", "-DSQLITE_OMIT_LOAD_EXTENSION"]),
    }


def matches(name, got, ref):
    if name == "kissfft":
        try:
            return math.isclose(float(got), float(ref), rel_tol=2e-6)
        except ValueError:
            return False
    return got == ref


def median_metric(records, key):
    vals = [row[key] for row in records if row[key] is not None]
    return statistics.median(vals) if vals else None


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--source-root", type=Path, required=True, help="directory of pinned upstream checkouts")
    p.add_argument("--out", type=Path, required=True, help="new results directory, never overwritten")
    p.add_argument("--project", choices=PROJECTS, action="append", help="select all workloads of this project, repeatable")
    p.add_argument("--workload", choices=(*WORK, CJSON_INT), action="append", help="select exact workload, repeatable")
    p.add_argument("--cjson-integer-strtod", action="store_true",
                   help="also build the opt-in integer-conversion variant of the selected cjson workload")
    p.add_argument("--compiler", choices=COMPILERS, action="append", help="select compiler, repeatable; GCC oracle included")
    p.add_argument("--level", choices=("0", "1", "2", "3"), action="append", help="optimization levels, default 2")
    p.add_argument("--aircc", default="aircc")
    p.add_argument("--gcc", default="gcc")
    p.add_argument("--clang", default="clang")
    p.add_argument("--ccomp", default="ccomp", help="CompCert ccomp executable")
    p.add_argument("--tcc", help="TinyCC executable; default from pinned tcc checkout")
    p.add_argument("--native", action="store_true", help="-march=native for AIRcc/GCC/Clang")
    p.add_argument("--flag", action="append", default=[], help="extra flag for all compilers, use --flag=-f...")
    for cc in COMPILERS:
        p.add_argument(f"--{cc}-flag", action="append", default=[], help=f"extra {cc} compile flag, repeatable")
    p.add_argument("--link-flag", action="append", default=[], help="extra common GCC link flag")
    p.add_argument("--cpu", type=nonnegative, help="pin build and runtime to an allowed logical CPU using taskset")
    p.add_argument("--compile-rounds", type=positive, default=1)
    p.add_argument("--rounds", type=positive, default=8, help="runtime rounds")
    p.add_argument("--aa-rounds", type=nonnegative, default=4, help="GCC A/A pairs in first rounds")
    p.add_argument("--warmups", type=nonnegative, default=0, help="additional checked warmups after oracle run")
    p.add_argument("--build-timeout", type=positive, default=240)
    p.add_argument("--runtime-timeout", type=positive, default=45)
    p.add_argument("--check-only", action="store_true", help="compile/link and verify workload; no timed rounds")
    args = p.parse_args()
    if platform.system() != "Linux" or platform.machine() not in ("x86_64", "AMD64"):
        p.error("original comparison targets x86-64 Linux")
    src = args.source_root.resolve()
    selected_work = set(args.workload or ()) | {w for w, (pr, _) in WORK.items() if pr in (args.project or ())}
    workloads = {**WORK, CJSON_INT: (CJSON_INT, WORK["cjson"][1])}
    if args.cjson_integer_strtod:
        if selected_work and not selected_work.intersection({"cjson", CJSON_INT}):
            p.error("--cjson-integer-strtod requires selecting cjson")
        selected_work = (selected_work or set(WORK)) | {CJSON_INT}
    works = [w for w in workloads if w in (selected_work or WORK)]
    projects = [pr for pr in (*PROJECTS, CJSON_INT) if any(workloads[w][0] == pr for w in works)]
    upstream = list(dict.fromkeys("cjson" if pr == CJSON_INT else pr for pr in projects))
    selected_cc = list(dict.fromkeys(args.compiler or COMPILERS))
    ccs = selected_cc if "gcc" in selected_cc else selected_cc + ["gcc"]
    levels = list(dict.fromkeys(args.level or ["2"]))
    try:
        use_pinned_tcc = "tcc" in ccs and not args.tcc
        pins = {name: source_pin(src / name, name) for name in upstream + (["tcc"] if use_pinned_tcc else [])}
        executables = {cc: executable(args.tcc or src / "tcc/tcc" if cc == "tcc" else getattr(args, cc)) for cc in ccs}
        size = executable("size")
        pin = [executable("taskset"), "-c", str(args.cpu)] if args.cpu is not None else []
        specs = project_specs(src, upstream)
        support = {}
        if "sqlite" in projects:
            for filename in ("sqlite3.c", "sqlite3.h"):
                path = src / "sqlite" / filename
                if not path.is_file():
                    raise ValueError(f"missing generated {path}; see prepare.py --build-support")
                support["sqlite/" + filename] = sha256(path)
        if use_pinned_tcc:
            lib = src / "tcc/libtcc1.a"
            if not lib.is_file():
                raise ValueError(f"missing TinyCC support archive {lib}; see prepare.py --build-support")
            support["tcc/libtcc1.a"] = sha256(lib)
        if "minimp3" in projects:
            support["minimp3/vectors/l3-test45.bit"] = sha256(src / "minimp3/vectors/l3-test45.bit")
    except (ValueError, OSError, subprocess.SubprocessError) as error:
        p.error(str(error))
    out = args.out.resolve()
    out.mkdir(parents=True, exist_ok=False)
    commands = []
    result = {"platform": platform.platform(), "source_pins": pins, "support_hashes": support,
              "cases_sha256": {x.name: sha256(x) for x in sorted(CASES.iterdir()) if x.is_file()},
              "selection": {"projects": projects, "workloads": works, "compilers": ccs, "requested_compilers": selected_cc,
                            "levels": levels, "native": args.native, "cpu": args.cpu, "compile_rounds": args.compile_rounds,
                            "rounds": args.rounds, "aa_rounds": args.aa_rounds, "warmups": args.warmups, "check_only": args.check_only},
              "tools": {}, "builds": [], "workloads": {}}

    def save():
        (out / "results.json").write_text(json.dumps(result, indent=2, allow_nan=False) + "\n")
        (out / "commands.json").write_text(json.dumps(commands, indent=2) + "\n")

    def invoke(cmd, timeout, log=None):
        cmd = [str(x) for x in cmd]
        commands.append(cmd)
        before_cpu = resource.getrusage(resource.RUSAGE_CHILDREN) if resource else None
        start = time.perf_counter()
        try:
            child = subprocess.run(cmd, cwd=out, text=True, errors="replace", stdout=subprocess.PIPE,
                                   stderr=subprocess.PIPE, timeout=timeout)
            status, stdout, stderr = child.returncode, child.stdout, child.stderr
        except subprocess.TimeoutExpired as error:
            status = 124
            stdout = error.stdout or ""
            stderr = error.stderr or ""
            if isinstance(stdout, bytes):
                stdout = stdout.decode(errors="replace")
            if isinstance(stderr, bytes):
                stderr = stderr.decode(errors="replace")
            stderr += "\ntimeout"
        elapsed = time.perf_counter() - start
        after_cpu = resource.getrusage(resource.RUSAGE_CHILDREN) if resource else None
        user = after_cpu.ru_utime - before_cpu.ru_utime if resource else None
        system = after_cpu.ru_stime - before_cpu.ru_stime if resource else None
        if log:
            with log.open("a") as f:
                f.write("\n+ " + shlex.join(cmd) + "\n" + stdout + stderr)
        return {"returncode": status, "wall_seconds": elapsed, "child_user_seconds": user,
                "child_system_seconds": system, "child_cpu_seconds": user + system if resource else None,
                "stdout": stdout, "stderr": stderr}

    for cc, binary in executables.items():
        vflag = "-v" if cc == "tcc" else ("-version" if cc == "ccomp" else "--version")
        version = invoke([binary, vflag], 10)
        if version["returncode"]:
            raise RuntimeError(f"cannot query {cc} version: {version}")
        result["tools"][cc] = {"path": binary, "sha256": sha256(binary), "version": (version["stdout"] + version["stderr"]).strip()}
    apps = {}
    failed = False
    for name in projects:
        define, inc, sources, extra = specs["cjson" if name == CJSON_INT else name]
        tus = sources + ([CASES / "bench.c"] if define else [])
        if name == CJSON_INT:
            tus.append(CASES / "cjson_integer_strtod.c")
        source_hashes = {source: sha256(source) for source in tus}
        for level in levels:
            for rep in range(args.compile_rounds):
                order = ccs[:]
                random.Random(15 + rep).shuffle(order)  # Original stable build interleaving.
                for position, cc in enumerate(order):
                    where = out / "build" / name / f"{cc}-O{level}" / str(rep)
                    where.mkdir(parents=True)
                    log = where / "build.log"
                    app = where / "app"
                    if cc == "ccomp":
                        flags = ["-O" if level != "0" else "-O0", "-fstruct-passing",
                                 "-fbitfields", "-funprototyped", "-fpacked-structs",
                                 "-finline-asm", "-D_GNU_SOURCE"]
                    elif cc == "tcc":
                        flags = ["-D_GNU_SOURCE"]
                        if use_pinned_tcc:
                            flags.insert(0, "-B" + str(src / "tcc"))
                    else:
                        flags = ["-O" + level, "-std=gnu11", "-D_GNU_SOURCE"]
                        if cc in ("gcc", "clang"):
                            flags.append("-ffp-contract=off")
                        if args.native:
                            flags.append("-march=native")
                    flags += ["-I" + str(inc), *args.flag, *getattr(args, cc + "_flag")]
                    record = {"project": name, "compiler": cc, "level": level, "round": rep, "position": position,
                              "flags": flags, "source_flags": extra, "translation_units": [], "state": "compile", "link": None}
                    if name == CJSON_INT:
                        record["upstream_project"] = "cjson"
                    objs = []
                    for i, source in enumerate(tus):
                        obj = where / f"{i}.o"
                        defs = extra + (["-DB_" + define] if define and source == CASES / "bench.c" else [])
                        # Redirect only the pinned cJSON translation unit (not the driver
                        # or fallback); no global ELF interposition or external object.
                        if name == CJSON_INT and source == inc / "cJSON.c":
                            defs = [*defs, "-Dstrtod=cjson_bench_integer_strtod"]
                        obs = invoke([*pin, executables[cc], *flags, *defs, "-c", source, "-o", obj], args.build_timeout, log)
                        record["translation_units"].append({"source": str(source), "source_sha256": source_hashes[source], "flags": defs,
                            **{k: v for k, v in obs.items() if k not in ("stdout", "stderr")},
                            "object_sha256": sha256(obj) if not obs["returncode"] and obj.is_file() else None})
                        if obs["returncode"] or not obj.is_file():
                            record["failed_source"] = str(source)
                            failed = True
                            break
                        objs.append(obj)
                    if len(objs) == len(tus):
                        linker = executables["tcc"] if (cc == "tcc" and not use_pinned_tcc) else executables["gcc"]
                        tcc_rt = [src / "tcc/libtcc1.a"] if (cc == "tcc" and use_pinned_tcc) else []
                        link = invoke([*pin, linker, *objs,
                                       *tcc_rt,
                                       "-lm", "-ldl", *args.link_flag, "-o", app], args.build_timeout, log)
                        record["link"] = {k: v for k, v in link.items() if k not in ("stdout", "stderr")}
                        record["state"] = "link"
                        if not link["returncode"] and app.is_file():
                            record["state"] = "ok"
                            record["executable_sha256"] = sha256(app)
                            measured_size = invoke([size, app], 10)
                            record["text_bytes"] = int(measured_size["stdout"].splitlines()[1].split()[0]) if not measured_size["returncode"] else None
                            # Only the final requested build is timed; do not silently reuse an earlier success.
                            if rep == args.compile_rounds - 1:
                                apps[name, cc, level] = app
                        else:
                            failed = True
                    tus_observed = record["translation_units"]
                    record["compile_wall_seconds"] = sum(t["wall_seconds"] for t in tus_observed)
                    record["compile_child_cpu_seconds"] = sum(t["child_cpu_seconds"] for t in tus_observed) if resource else None
                    result["builds"].append(record)
                    print(f"BUILD {name:<10} {cc}-O{level} round {rep}: {record['state']} {record['compile_wall_seconds']:.4f}s", flush=True)
                    save()
    print("\nCompile medians (successful builds):")
    print(f"{'project':<15} {'compiler':<12} {'wall ms':>12} {'CPU ms':>12} {'link wall ms':>14} {'link CPU ms':>14}")
    result["compile_summary"] = []
    for name in projects:
        for level in levels:
            for cc in ccs:
                rows = [r for r in result["builds"] if r["project"] == name and r["compiler"] == cc and r["level"] == level and r["state"] == "ok"]
                if not rows:
                    continue
                summary = {"project": name, "compiler": cc, "level": level, "observations": len(rows),
                           "median_wall_seconds": median_metric(rows, "compile_wall_seconds"), "median_child_cpu_seconds": median_metric(rows, "compile_child_cpu_seconds"),
                           "median_link_wall_seconds": median_metric([r["link"] for r in rows], "wall_seconds"),
                           "median_link_child_cpu_seconds": median_metric([r["link"] for r in rows], "child_cpu_seconds")}
                result["compile_summary"].append(summary)
                vals = [summary[k] for k in ("median_wall_seconds", "median_child_cpu_seconds", "median_link_wall_seconds", "median_link_child_cpu_seconds")]
                print(f"{name:<15} {cc+'-O'+level:<12}" + "".join(f"{1000*v:>13.3f}" if v is not None else f"{'n/a':>13}" for v in vals))
    save()

    def timed(name, app):
        project, argv = workloads[name]
        if project == "lua":
            argv = [CASES / "lua.lua", *argv]
        elif project == "minimp3":
            argv = [*argv, src / "minimp3/vectors/l3-test45.bit"]
        obs = invoke([*pin, app, *argv], args.runtime_timeout)
        markers = re.findall(r"^BENCH ([0-9.]+)$", obs["stderr"], re.M)
        try:
            seconds = float(markers[-1]) if markers else None
        except ValueError:
            seconds = None
        if seconds is not None and (not math.isfinite(seconds) or seconds <= 0):
            seconds = None
        obs.update(benchmark_seconds=seconds, output=obs.pop("stdout").strip())
        return obs

    def valid(name, obs, ref):
        return obs["returncode"] == 0 and obs["benchmark_seconds"] is not None and matches(name, obs["output"], ref)

    for name in works:
        project, _ = workloads[name]
        for level in levels:
            key = name + "-O" + level
            work = {"project": project, "workload": name, "level": level,
                    "clock": "process CPU (Lua os.clock)" if name == "lua" else "monotonic elapsed",
                    "checks": {}, "warmups": [], "aa": [], "raw_runs": [], "summary": {}}
            result["workloads"][key] = work
            if (project, "gcc", level) not in apps:
                work["error"] = "missing matched GCC oracle executable"
                failed = True
                save()
                continue
            ref = timed(name, apps[project, "gcc", level])
            work["gcc_reference"] = ref
            # The experimental GCC build is not an independent corpus oracle by itself.
            expected = str(6 * 32000 * 31999 // 2) if name == CJSON_INT else ref["output"]
            if not valid(name, ref, expected):
                work["error"] = "GCC oracle failed"
                failed = True
                save()
                continue
            good = []
            for cc in ccs:
                if (project, cc, level) not in apps:
                    work["checks"][cc] = {"matched": False, "error": "no successful final build"}
                    failed = True
                    continue
                obs = timed(name, apps[project, cc, level])
                ok = valid(name, obs, ref["output"])
                work["checks"][cc] = {"matched": ok, **obs}
                print(f"CHECK {key} {cc}: {'match' if ok else 'FAIL'}", flush=True)
                if ok:
                    good.append(cc)
                else:
                    failed = True
            if args.check_only or "gcc" not in good:
                save()
                continue
            for cc in good[:]:
                for rep in range(args.warmups):
                    obs = timed(name, apps[project, cc, level])
                    ok = valid(name, obs, ref["output"])
                    work["warmups"].append({"compiler": cc, "round": rep, "matched": ok, **obs})
                    if not ok:
                        good.remove(cc)
                        failed = True
                        break
            if "gcc" not in good:
                work["error"] = "GCC warmup failed"
                save()
                continue
            for rep in range(args.rounds):
                if rep < args.aa_rounds:
                    for arm in (0, 1):
                        obs = timed(name, apps[project, "gcc", level])
                        ok = valid(name, obs, ref["output"])
                        work["aa"].append({"round": rep, "arm": arm, "matched": ok, **obs})
                        failed |= not ok
                order = good[:]
                random.Random(1903 + rep).shuffle(order)  # Original seeded timing order.
                for position, cc in enumerate(order):
                    obs = timed(name, apps[project, cc, level])
                    ok = valid(name, obs, ref["output"])
                    work["raw_runs"].append({"compiler": cc, "round": rep, "position": position, "matched": ok, **obs})
                    failed |= not ok
                save()
            by_round = {}
            for row in work["raw_runs"]:
                if row["matched"]:
                    by_round.setdefault(row["round"], {})[row["compiler"]] = row["benchmark_seconds"]
            for cc in good:
                ratios = [r[cc] / r["gcc"] for r in by_round.values() if cc in r and "gcc" in r]
                if len(ratios) != args.rounds:
                    continue  # Do not publish a summary for a partially unmatched arm.
                values = [r[cc] for r in by_round.values()]
                work["summary"][cc] = {"median_seconds": statistics.median(values), "median_ratio_vs_gcc": statistics.median(ratios)}
            aa_ratios = []
            for r in range(min(args.aa_rounds, args.rounds)):
                pair = [obs for obs in work["aa"] if obs["round"] == r and obs["matched"]]
                if len(pair) == 2:
                    aa_ratios.append(pair[1]["benchmark_seconds"] / pair[0]["benchmark_seconds"])
            work["aa_ratio_range"] = [min(aa_ratios), max(aa_ratios)] if aa_ratios else None
            print(f"TIME {key}: " + ", ".join(f"{cc} {v['median_seconds']*1000:.2f}ms ({v['median_ratio_vs_gcc']:.3f}x)" for cc, v in work["summary"].items()), flush=True)
            save()
    if not args.check_only:
        # Only a compiler with a complete successful selected suite receives a geomean.
        result["geomean_vs_gcc"] = {}
        for level in levels:
            result["geomean_vs_gcc"][level] = {}
            for cc in ccs:
                ratios = [result["workloads"][name + "-O" + level]["summary"].get(cc, {}).get("median_ratio_vs_gcc") for name in works if name != CJSON_INT]
                if ratios and all(r is not None for r in ratios):
                    result["geomean_vs_gcc"][level][cc] = math.exp(statistics.mean(math.log(r) for r in ratios))
        print("\nEqual-weight geomean time ratios vs GCC:", result["geomean_vs_gcc"])
    result["success"] = not failed
    save()
    return int(failed)


if __name__ == "__main__":
    sys.exit(main())
