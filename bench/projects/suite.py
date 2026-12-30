#!/usr/bin/env python3
"""Unified entrypoint for all pinned real-project AIRcc benchmark suites.

Covers all four independent suites without altering the default 11-workload
matrix in run.py:
  - core:        lz4, xxhash, zlib, kissfft, qoi, stb, minimp3, cjson, lua, sqlite
  - box2d:       box2d (v3.0.0 + SIMDe, optional upstream 5-scene CLI with enkiTS)
  - memory_libs: lmdb, pcre2, libxml2 (optional upstream mtest/pcre2test/xmllint)
  - large_apps:  git, valkey, cpython (upstream t/perf, valkey-benchmark, pyperformance)
"""

import argparse
import json
import shlex
import shutil
import subprocess
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent
AIR_ROOT = ROOT.parents[1]

CORE_PROJECTS = (
    "lz4", "xxhash", "zlib", "kissfft", "qoi",
    "stb", "minimp3", "cjson", "lua", "sqlite",
)
BOX2D_PROJECTS = ("box2d",)
MEMORY_PROJECTS = ("lmdb", "pcre2", "libxml2")
LARGE_APP_PROJECTS = ("git", "valkey", "cpython")

SUITES = {
    "core": CORE_PROJECTS,
    "box2d": BOX2D_PROJECTS,
    "memory_libs": MEMORY_PROJECTS,
    "large_apps": LARGE_APP_PROJECTS,
}
ALL_PROJECTS = CORE_PROJECTS + BOX2D_PROJECTS + MEMORY_PROJECTS + LARGE_APP_PROJECTS
PREPARE_EXTRA = ("libdeflate", "enkits")

DESCRIPTIONS = {
    "lz4": ("core", "bench/projects/run.py", "16 MiB compress/decompress"),
    "xxhash": ("core", "bench/projects/run.py", "96 MiB scalar XXH3"),
    "zlib": ("core", "bench/projects/run.py", "16 MiB level-6 deflate/inflate"),
    "kissfft": ("core", "bench/projects/run.py", "8192-sample complex FFT"),
    "qoi": ("core", "bench/projects/run.py", "1600x1000 RGBA encode/decode"),
    "stb": ("core", "bench/projects/run.py", "1920x1080 -> 930x523 RGBA resize"),
    "minimp3": ("core", "bench/projects/run.py", "l3-test45.bit decode + PCM digest"),
    "cjson": ("core", "bench/projects/run.py", "32,000-element JSON parse/traverse/free"),
    "lua": ("core", "bench/projects/run.py", "30,000-record lookups/callback sort"),
    "sqlite": ("core", "bench/projects/run.py", "sqlite-scan + sqlite-index"),
    "box2d": ("box2d", "bench/projects/box2d.py", "Large/Many/Joints/Queries + upstream 5-scene CLI"),
    "lmdb": ("memory_libs", "bench/projects/memory_libs/run.py", "B+tree insert/lookup/scan + mtest/mdb_stat"),
    "pcre2": ("memory_libs", "bench/projects/memory_libs/run.py", "PCRE2-8 no-JIT compile/match + pcre2test"),
    "libxml2": ("memory_libs", "bench/projects/memory_libs/run.py", "DOM/XPath/SAX + xmllint"),
    "git": ("large_apps", "bench/projects/large_apps/driver.py", "rev-list/diff/pack + upstream t/perf"),
    "valkey": ("large_apps", "bench/projects/large_apps/driver.py", "SET/GET Unix socket + valkey-benchmark"),
    "cpython": ("large_apps", "bench/projects/large_apps/driver.py", "dict/graph + pinned pyperformance (richards/deltablue/nbody)"),
}


def positive(value):
    n = int(value)
    if n < 1:
        raise argparse.ArgumentTypeError("must be >= 1")
    return n


def load_pins():
    pins = {}
    for line in (ROOT / "SOURCES.tsv").read_text().splitlines():
        if not line.strip():
            continue
        name, sha, url = line.split()
        pins[name] = {"commit": sha, "url": url}
    for line in (ROOT / "memory_libs/SOURCES.tsv").read_text().splitlines():
        if not line.strip():
            continue
        name, tag, sha, url = line.split("\t")
        pins[name] = {"tag": tag, "commit": sha, "url": url}
    for name, row in json.loads((ROOT / "large_apps/sources.json").read_text()).items():
        pins[name] = {
            "tag": row["tag"],
            "commit": row["commit"],
            "url": f"https://github.com/{row['project']}",
            "tar_sha256": row["tar_sha256"],
        }
    return pins


def ensure_outside_air(path, label):
    resolved = path.resolve()
    if resolved == AIR_ROOT or AIR_ROOT in resolved.parents:
        raise SystemExit(f"{label} must be outside the AIR checkout: {resolved}")
    return resolved


def select_projects(suites, projects, allow_extra=False):
    if not suites and not projects:
        return list(ALL_PROJECTS)
    chosen = []
    for s in suites or ():
        if s == "all":
            chosen.extend(ALL_PROJECTS)
        else:
            chosen.extend(SUITES[s])
    valid = set(ALL_PROJECTS) | (set(PREPARE_EXTRA) if allow_extra else set())
    for p in projects or ():
        if p not in valid:
            raise SystemExit(f"unknown project: {p}")
        chosen.append(p)
    return list(dict.fromkeys(chosen))


def py_cmd(script, *args):
    return [sys.executable, "-B", str(script), *[str(a) for a in args]]


def run_step(name, cmd, dry_run=False):
    cmd = [str(c) for c in cmd]
    print(f"==> [{name}] {shlex.join(cmd)}", flush=True)
    if dry_run:
        return {"name": name, "command": cmd, "rc": 0, "wall_s": 0.0, "status": "dry_run"}
    start = time.monotonic()
    proc = subprocess.run(cmd)
    wall = time.monotonic() - start
    status = "ok" if proc.returncode == 0 else "failed"
    print(f"<== [{name}] {status} (rc={proc.returncode}, {wall:.2f}s)", flush=True)
    return {"name": name, "command": cmd, "rc": proc.returncode, "wall_s": wall, "status": status}


def cmd_list(args):
    pins = load_pins()
    rows = []
    for proj in ALL_PROJECTS:
        suite, runner, desc = DESCRIPTIONS[proj]
        pin = pins[proj]
        rows.append({
            "suite": suite,
            "project": proj,
            "runner": runner,
            "tag": pin.get("tag", ""),
            "commit": pin["commit"],
            "description": desc,
        })
    if args.json:
        print(json.dumps(rows, indent=2))
        return 0
    print(f"{'SUITE':<12} {'PROJECT':<10} {'TAG/PIN':<14} DESCRIPTION")
    print("-" * 92)
    for r in rows:
        tag = r["tag"] or r["commit"][:12]
        print(f"{r['suite']:<12} {r['project']:<10} {tag:<14} {r['description']}")
    print(f"\nTotal: {len(rows)} pinned projects across {len(SUITES)} suites.")
    return 0


def cmd_prepare(args):
    root = ensure_outside_air(args.source_root, "--source-root")
    selected = select_projects(args.suite, args.project, allow_extra=True)
    core_and_box2d = [p for p in selected if p in CORE_PROJECTS or p in BOX2D_PROJECTS or p in PREPARE_EXTRA]
    if "box2d" in core_and_box2d and args.with_upstream and "enkits" not in core_and_box2d:
        core_and_box2d.append("enkits")
    mem_projs = [p for p in selected if p in MEMORY_PROJECTS]
    app_projs = [p for p in selected if p in LARGE_APP_PROJECTS]

    steps = []
    if core_and_box2d or args.with_tcc:
        cmd = py_cmd(ROOT / "prepare.py", "--source-root", root, "--jobs", args.jobs)
        for p in core_and_box2d:
            cmd += ["--project", p]
        if args.with_tcc:
            cmd.append("--with-tcc")
        if args.verify_only:
            cmd.append("--verify-only")
        if args.build_support:
            cmd.append("--build-support")
        steps.append(("prepare:core+box2d", cmd))

    if mem_projs:
        cmd = py_cmd(ROOT / "memory_libs/run.py", "--source-root", root / "memory_libs", "--prepare")
        for p in mem_projs:
            cmd += ["--project", p]
        steps.append(("prepare:memory_libs", cmd))

    if app_projs:
        cmd = py_cmd(ROOT / "large_apps/driver.py", "prepare", "--cache", root / "large_apps")
        for p in app_projs:
            cmd += ["--app", p]
        steps.append(("prepare:large_apps", cmd))

    failed = False
    for name, cmd in steps:
        res = run_step(name, cmd, dry_run=args.dry_run)
        if res["rc"] != 0:
            failed = True
            if args.fail_fast:
                return res["rc"]
    return int(failed)


def resolve_tool(name):
    found = shutil.which(str(name))
    if found:
        return str(Path(found).absolute())
    p = Path(name)
    if p.exists():
        return str(p.absolute())
    return str(name)


def candidate_compilers(args):
    cands = []
    if args.aircc:
        cands.append(("aircc", resolve_tool(args.aircc)))
    if args.clang:
        cands.append(("clang", resolve_tool(args.clang)))
    for i, cc in enumerate(args.cc):
        resolved = resolve_tool(cc)
        label = Path(resolved).name
        if any(lbl == label for lbl, _ in cands):
            label = f"{label}-{i}"
        cands.append((label, resolved))
    return cands


def cmd_run(args):
    root = ensure_outside_air(args.source_root, "--source-root")
    out = ensure_outside_air(args.out, "--out")
    if out.exists() and not args.dry_run:
        raise SystemExit(f"--out must be a new directory: {out}")

    selected = select_projects(args.suite, args.project, allow_extra=False)
    core_projs = [p for p in selected if p in CORE_PROJECTS]
    run_box2d = "box2d" in selected
    mem_projs = [p for p in selected if p in MEMORY_PROJECTS]
    app_projs = [p for p in selected if p in LARGE_APP_PROJECTS]

    if args.cjson_integer_strtod and "cjson" not in core_projs:
        raise SystemExit("--cjson-integer-strtod requires selecting cjson")
    if args.cpython_interpreter!="default" and "cpython" not in app_projs:
        raise SystemExit("--cpython-interpreter requires selecting CPython")

    rounds = args.rounds if args.rounds is not None else (1 if args.mode == "smoke" else 5)
    cands = candidate_compilers(args)
    level = args.opt[1:]  # "2" or "3"

    summary = {
        "source_root": str(root),
        "out": str(out),
        "mode": args.mode,
        "opt": args.opt,
        "upstream": args.upstream,
        "rounds": rounds,
        "selected_projects": selected,
        "steps": [],
    }
    if "cpython" in app_projs:summary["cpython_interpreter_requested"]=args.cpython_interpreter

    if not args.dry_run:
        out.mkdir(parents=True, exist_ok=False)

    def save_summary():
        if not args.dry_run:
            (out / "suite_summary.json").write_text(json.dumps(summary, indent=2) + "\n")

    failed = False

    def execute(name, cmd, artifact=None):
        nonlocal failed
        rec = run_step(name, cmd, dry_run=args.dry_run)
        if artifact is not None:
            rec["artifact"] = str(artifact)
        summary["steps"].append(rec)
        save_summary()
        if rec["rc"] != 0:
            failed = True
        return rec["rc"] == 0

    # 1. Core matrix (bench/projects/run.py)
    if core_projs:
        core_out = out / "core"
        cmd = py_cmd(ROOT / "run.py", "--source-root", root, "--out", core_out,
                     "--gcc", args.gcc, "--level", level)
        if args.aircc:
            cmd += ["--aircc", resolve_tool(args.aircc), "--compiler", "aircc"]
        cmd += ["--compiler", "gcc"]
        if args.clang:
            cmd += ["--clang", args.clang, "--compiler", "clang"]
        if args.cjson_integer_strtod:
            cmd.append("--cjson-integer-strtod")
        for p in core_projs:
            cmd += ["--project", p]
        if args.mode in ("smoke", "build-only"):
            cmd.append("--check-only")
        else:
            cmd += ["--rounds", rounds]
        if args.cpu is not None:
            cmd += ["--cpu", args.cpu]
        ok = execute("core", cmd, artifact=core_out / "results.json")
        if not ok and args.fail_fast:
            return 1

    # 2. Box2D v3.0.0 (bench/projects/box2d.py)
    if run_box2d:
        b2_out = out / "box2d"
        cmd = py_cmd(ROOT / "box2d.py", "--source-root", root, "--out", b2_out,
                     "--gcc", args.gcc, "--opt", args.opt, "--isa", args.isa,
                     "--rounds", rounds)
        for _, cc in cands:
            cmd += ["--cc", cc]
        if args.upstream:
            cmd += ["--upstream-benchmark", "--cxx", args.cxx]
        if args.mode == "build-only":
            cmd.append("--build-only")
        if args.cpu is not None:
            cmd += ["--cpu", args.cpu]
        ok = execute("box2d", cmd, artifact=b2_out / "results.json")
        if not ok and args.fail_fast:
            return 1

    # 3. Memory libraries: LMDB, PCRE2, libxml2 (bench/projects/memory_libs/run.py)
    if mem_projs:
        mem_out = out / "memory_libs"
        cmd = py_cmd(ROOT / "memory_libs/run.py",
                     "--source-root", root / "memory_libs",
                     "--out", mem_out, "--gcc", args.gcc, "--opt", args.opt,
                     "--size", "full" if args.mode == "full" else "smoke",
                     "--rounds", rounds)
        for p in mem_projs:
            cmd += ["--project", p]
        for _, cc in cands:
            cmd += ["--cc", cc]
        if args.upstream:
            cmd.append("--upstream-tools")
        if args.mode == "build-only":
            cmd.append("--build-only")
        if args.cpu is not None:
            cmd += ["--cpu", args.cpu]
        ok = execute("memory_libs", cmd, artifact=mem_out / "results.json")
        if not ok and args.fail_fast:
            return 1

    # 4. Large applications: Git, Valkey, CPython (bench/projects/large_apps/driver.py)
    if app_projs:
        app_cache = root / "large_apps"
        app_root = out / "large_apps"
        scale = "full" if args.mode == "full" else "smoke"
        for app in app_projs:
            ref_dir = app_root / f"{app}-gcc"
            ref_cmd = py_cmd(ROOT / "large_apps/driver.py", "build",
                             "--cache", app_cache, "--out", ref_dir,
                             "--app", app, "--label", f"gcc-{args.opt}",
                             "--cc", args.gcc, "--opt", args.opt, "--jobs", args.jobs)
            if app == "cpython" and args.cpython_interpreter!="default":
                ref_cmd += ["--cpython-interpreter",args.cpython_interpreter]
            if app == "cpython" and args.openssl_pkg_config_path:
                ref_cmd += ["--openssl-pkg-config-path", str(args.openssl_pkg_config_path)]
            ref_ok = execute(f"{app}:build:gcc", ref_cmd, artifact=ref_dir / "build.json")
            if not ref_ok and args.fail_fast:
                return 1

            built_cands = []
            for label, cc in cands:
                cand_dir = app_root / f"{app}-{label}"
                cand_cmd = py_cmd(ROOT / "large_apps/driver.py", "build",
                                  "--cache", app_cache, "--out", cand_dir,
                                  "--app", app, "--label", f"{label}-{args.opt}",
                                  "--cc", cc, "--opt", args.opt, "--jobs", args.jobs)
                if app == "cpython" and args.cpython_interpreter!="default":
                    cand_cmd += ["--cpython-interpreter",args.cpython_interpreter]
                if app == "cpython" and args.openssl_pkg_config_path:
                    cand_cmd += ["--openssl-pkg-config-path", str(args.openssl_pkg_config_path)]
                cand_ok = execute(f"{app}:build:{label}", cand_cmd, artifact=cand_dir / "build.json")
                if cand_ok:
                    built_cands.append((label, cand_dir))
                elif args.fail_fast:
                    return 1

            if args.mode == "build-only" or not ref_ok:
                continue

            subcmd = "upstream" if args.upstream else "run"
            art_name = "upstream.json" if args.upstream else "results.json"
            if not cands:
                run_dir = app_root / f"{app}-{subcmd}-gcc"
                cmd = py_cmd(ROOT / "large_apps/driver.py", subcmd,
                             "--reference", ref_dir, "--out", run_dir,
                             "--scale", scale, "--rounds", rounds)
                if args.upstream:
                    cmd += ["--cache", app_cache]
                if args.cpu is not None:
                    cmd += ["--cpu", args.cpu]
                ok = execute(f"{app}:{subcmd}:gcc", cmd, artifact=run_dir / art_name)
                if not ok and args.fail_fast:
                    return 1
            else:
                for label, cand_dir in built_cands:
                    run_dir = app_root / f"{app}-{subcmd}-{label}"
                    cmd = py_cmd(ROOT / "large_apps/driver.py", subcmd,
                                 "--reference", ref_dir, "--candidate", cand_dir,
                                 "--out", run_dir, "--scale", scale, "--rounds", rounds)
                    if args.upstream:
                        cmd += ["--cache", app_cache]
                    if args.cpu is not None:
                        cmd += ["--cpu", args.cpu]
                    ok = execute(f"{app}:{subcmd}:{label}", cmd, artifact=run_dir / art_name)
                    if not ok and args.fail_fast:
                        return 1

    print("\n=== Suite Summary ===")
    for s in summary["steps"]:
        print(f"  {s['name']:<26} {s['status']:<8} rc={s['rc']} ({s['wall_s']:.2f}s)")
    if not args.dry_run:
        print(f"Summary JSON: {out / 'suite_summary.json'}")
    return int(failed)


def main():
    p = argparse.ArgumentParser(description=__doc__,
                                formatter_class=argparse.RawDescriptionHelpFormatter)
    sp = p.add_subparsers(dest="action", required=True)

    ls = sp.add_parser("list", help="list all 4 suites and 17 pinned projects")
    ls.add_argument("--json", action="store_true", help="output JSON")

    prep = sp.add_parser("prepare", help="fetch/verify pinned sources for selected suites/projects")
    prep.add_argument("--source-root", required=True, type=Path,
                      help="external directory outside AIR for all prepared sources/tarballs")
    prep.add_argument("--suite", action="append", choices=("all", *SUITES),
                      help="repeat to select suites; default all")
    prep.add_argument("--project", action="append", choices=(*ALL_PROJECTS, *PREPARE_EXTRA),
                      help="repeat to select individual projects")
    prep.add_argument("--with-tcc", action="store_true", help="also prepare pinned TinyCC comparator")
    prep.add_argument("--with-upstream", action="store_true",
                      help="also prepare enkiTS for Box2D's upstream benchmark CLI")
    prep.add_argument("--verify-only", action="store_true", help="verify core/box2d pins without cloning")
    prep.add_argument("--build-support", action="store_true",
                      help="generate SQLite amalgamation and/or build TinyCC")
    prep.add_argument("--jobs", type=positive, default=2)
    prep.add_argument("--dry-run", action="store_true", help="print commands without executing")
    prep.add_argument("--fail-fast", action="store_true", help="stop on first failure")

    run = sp.add_parser("run", help="build and/or run selected suites/projects")
    run.add_argument("--source-root", required=True, type=Path,
                     help="external directory prepared via `suite.py prepare`")
    run.add_argument("--out", required=True, type=Path,
                     help="fresh external output directory outside AIR")
    run.add_argument("--suite", action="append", choices=("all", *SUITES),
                     help="repeat to select suites; default all")
    run.add_argument("--project", action="append", choices=ALL_PROJECTS,
                     help="repeat to select individual projects")
    run.add_argument("--aircc", type=Path, help="AIRcc executable to benchmark")
    run.add_argument("--gcc", default="gcc", help="reference GCC executable")
    run.add_argument("--clang", help="optional Clang comparator")
    run.add_argument("--cxx", default="g++", help="host C++ compiler for Box2D enkiTS only")
    run.add_argument("--openssl-pkg-config-path", type=Path, help="CPython: compatible OpenSSL pkg-config directory for every compiler")
    run.add_argument("--cc", action="append", default=[],
                     help="additional candidate compiler (for box2d/memory_libs/large_apps)")
    run.add_argument("--opt", choices=("O2", "O3"), default="O2")
    run.add_argument("--mode", choices=("smoke", "full", "build-only"), default="smoke")
    run.add_argument("--upstream", action="store_true",
                     help="enable official upstream drivers (Box2D CLI, memory_libs tools, Git t/perf, valkey-benchmark, pyperformance)")
    run.add_argument("--isa", choices=("avx2", "sse2", "nonative"), default="avx2",
                     help="Box2D SIMDe ISA tier")
    run.add_argument("--rounds", type=positive, help="default 1 for smoke, 5 for full")
    run.add_argument("--cjson-integer-strtod", action="store_true",
                     help="also run the separate core cJSON exact-integer conversion variant")
    run.add_argument("--cpython-interpreter",choices=("default","computed-goto","switch","tail"),default="default",
                     help="same interpreter mode on both CPython compiler arms")
    run.add_argument("--jobs", type=positive, default=1, help="parallel make jobs for large_apps builds")
    run.add_argument("--cpu", type=int, help="pin executions to one logical CPU")
    run.add_argument("--dry-run", action="store_true", help="print commands without executing")
    run.add_argument("--fail-fast", action="store_true", help="stop on first failure")

    args = p.parse_args()
    if args.action == "list":
        return cmd_list(args)
    if args.action == "prepare":
        return cmd_prepare(args)
    return cmd_run(args)


if __name__ == "__main__":
    sys.exit(main())
