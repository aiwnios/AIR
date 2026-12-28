#!/usr/bin/env python3
"""Gate native AIRcc on pinned real C projects and checked program outputs."""
import argparse
import math
import os
from pathlib import Path
import shlex
import shutil
import subprocess as sp
import sys

from clean_project_gate import REVS, bind_bootstrap, digest, mk_wrapper, records, write

FIXTURES = Path(__file__).with_name("project_smoke")
TINYCC_URL = "https://github.com/TinyCC/tinycc"


def run(argv, log, env, cwd=None, capture=False, timeout=600):
    argv = list(map(str, argv))
    print("+ " + shlex.join(argv), file=log, flush=True)
    p = sp.run(argv, cwd=cwd, env=env, stdout=sp.PIPE if capture else log,
               stderr=log, timeout=timeout, check=False)
    if capture:
        print(p.stdout.decode(errors="replace").rstrip(), file=log, flush=True)
    p.check_returncode()
    return p.stdout


def prepare(cache, name, rev, url, env, log):
    """Populate only a Git object cache; source under test is always a new archive."""
    repo = cache / name
    if not repo.exists():
        run(["git", "init", "--bare", repo], log, env)
    probe = ["git", "-C", repo, "cat-file", "-e", rev + "^{commit}"]
    if sp.run(probe, env=env, stdout=log, stderr=log, timeout=30).returncode:
        run(["git", "-C", repo, "fetch", "--no-tags", "--depth=1", url, rev],
            log, env, timeout=180)
    run(probe, log, env)
    return repo


def archive(repo, rev, root, env, log):
    root.mkdir()
    with sp.Popen(["git", "-C", repo, "archive", rev], env=env, stdout=sp.PIPE, stderr=log) as p:
        try:
            sp.run(["tar", "-xf", "-", "-C", root], env=env, stdin=p.stdout,
                   stdout=log, stderr=log, check=True, timeout=120)
        finally:
            p.stdout.close()
        if p.wait():
            raise RuntimeError("git archive failed")


def compile_project(cc, gcc, src, files, flags, work, env, log):
    work.mkdir(parents=True)
    objects = []
    for i, file in enumerate(files):
        obj = work / f"{i}.o"
        run([cc, "-O2", "-std=gnu11", "-D_GNU_SOURCE", "-I", src,
             *flags, "-c", file, "-o", obj], log, env)
        if not obj.is_file():
            raise RuntimeError(f"compiler did not produce {obj}")
        objects.append(obj)
    exe = work / "program"
    # GCC's linker driver sees only object files. C compilation above is audited.
    run([gcc, *objects, "-lm", "-ldl", "-o", exe], log, env)
    return exe


def specification(name, root, env, log, jobs):
    fixtures = FIXTURES
    if name == "sqlite":
        run(["./configure", "--disable-shared", "--disable-readline"], log, env, root)
        run(["make", f"-j{jobs}", "sqlite3.c"], log, env, root)
        return root, [root / "sqlite3.c", fixtures / "bench.c"], [
            "-DB_SQLITE", "-DSQLITE_THREADSAFE=0", "-DSQLITE_OMIT_LOAD_EXTENSION",
        ], {"scan": ["3", "scan"], "index": ["128", "index"]}
    if name == "lua":
        files = sorted(p for p in root.glob("*.c") if p.stem not in ("ltests", "onelua"))
        return root, files, ["-DLUA_USE_LINUX"], {"lua": [fixtures / "lua.lua", "3"]}
    # Include path, C sources, fixture selector and additional portable source flags.
    configs = {
        "cjson": (root, [root / "cJSON.c"], "JSON", []),
        "kissfft": (root, [root / "kiss_fft.c"], "FFT", []),
        "lz4": (root / "lib", [root / "lib/lz4.c"], "LZ4", []),
        "minimp3": (root, [fixtures / "minimp3_impl.c"], "MP3", []),
        "qoi": (root, [fixtures / "qoi_impl.c"], "QOI", []),
        "stb": (root / "deprecated", [fixtures / "stb_impl.c"], "STB", []),
        "xxhash": (root, [root / "xxhash.c"], "XXHASH",
                   ["-DXXH_VECTOR=0", "-U__SSE2__", "-U__SIZEOF_INT128__"]),
        "zlib": (root, [root / (f + ".c") for f in
                        "adler32 compress crc32 deflate infback inffast inflate inftrees trees uncompr zutil".split()],
                 "ZLIB", []),
    }
    inc, files, macro, flags = configs[name]
    args = {"kissfft": ["14"], "minimp3": ["1", root / "vectors/l3-test45.bit"]}
    return inc, [*files, fixtures / "bench.c"], ["-DB_" + macro, *flags], {name: args.get(name, ["2"])}


def same_output(name, expected, actual):
    if name == "kissfft":
        return math.isclose(float(expected), float(actual), rel_tol=2e-6)
    return bool(expected.strip()) and expected == actual


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cc", required=True, type=Path)
    parser.add_argument("--bootstrap-proof", type=Path)
    parser.add_argument("--cache", required=True, type=Path)
    parser.add_argument("--out", required=True, type=Path)
    parser.add_argument("--hostcc", default="gcc")
    parser.add_argument("--jobs", default=2, type=int)
    args = parser.parse_args()
    cc = args.cc.resolve(strict=True)
    gcc = shutil.which(args.hostcc)
    if not gcc or cc.samefile(gcc) or args.jobs < 1:
        parser.error("require separate AIRcc and host GCC drivers and --jobs >= 1")
    out, cache = args.out.resolve(), args.cache.resolve()
    out.mkdir(parents=True)
    cache.mkdir(parents=True, exist_ok=True)
    for name in ("invocations", "traces"):
        (out / name).mkdir()
    env = {k: v for k, v in os.environ.items()
           if not k.startswith(("AIRCC_", "AIRC23_"))}
    env.update(LC_ALL="C", GIT_TERMINAL_PROMPT="0")
    proof = args.bootstrap_proof.resolve(strict=True) if args.bootstrap_proof else None
    report = {"result": "failed", "aircc_sha256": digest(cc), "projects": {}}
    try:
        if proof:
            report["bootstrap"] = bind_bootstrap(proof, cc, env)
        target = mk_wrapper(out, cc, "target", [], True, assembly_witness="integrated")
        manifest = [line.split("\t") for line in (FIXTURES / "SOURCES.tsv").read_text().splitlines()]
        expected_invocations = 0
        for name, rev, url in manifest:
            work = out / name
            work.mkdir()
            result = report["projects"][name] = {"revision": rev, "checks": {}}
            with (work / "build.log").open("w") as log:
                repo = prepare(cache, name, rev, url, env, log)
                src = work / "source"
                archive(repo, rev, src, env, log)
                inc, files, flags, workloads = specification(name, src, env, log, args.jobs)
                expected_invocations += len(files)
                actual = compile_project(target, gcc, inc, files, flags, work / "native", env, log)
                expected = compile_project(gcc, gcc, inc, files, [*flags, "-ffp-contract=off"],
                                           work / "reference", env, log)
                for case, argv in workloads.items():
                    e = run([expected, *argv], log, env, capture=True, timeout=30)
                    a = run([actual, *argv], log, env, capture=True, timeout=30)
                    ok = same_output(name, e, a)
                    result["checks"][case] = {"match": ok, "reference": e.decode(), "native": a.decode()}
                    if not ok:
                        raise RuntimeError(f"{name}/{case}: native output differs from GCC")
            print(f"PASS {name}", flush=True)
        rs = records(out)
        if len(rs) != expected_invocations or any(
            x.get("returncode") != 0 or x.get("forbidden_children") for x in rs
        ):
            raise RuntimeError("incomplete or failing target compiler audit")
        if proof and any(x.get("compiler_sha256") != report["aircc_sha256"] for x in rs):
            raise RuntimeError("the bootstrapped driver changed during the project gate")
        report["audited_native_objects"] = len(rs)
        with (out / "tinycc-fetch.log").open("w") as log:
            tinycc = prepare(cache, "tinycc", REVS["tinycc"], TINYCC_URL, env, log)
            cmd = [sys.executable, Path(__file__).with_name("clean_project_gate.py"),
                   "tinycc", "--repo", tinycc, "--cc", cc, "--hostcc", gcc,
                   "--out", out / "tinycc", "-j", args.jobs]
            if proof:
                cmd += ["--bootstrap-proof", proof]
            run(cmd, log, env)
        report["projects"]["tinycc"] = {"revision": REVS["tinycc"], "upstream_test": "passed"}
        report["result"] = "passed"
        print("PASS TinyCC upstream make test", flush=True)
    finally:
        write(out / "report.json", report)


if __name__ == "__main__":
    main()
