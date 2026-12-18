#!/usr/bin/env python3
"""Run the pinned upstream GCC C language tests, failing closed on unknown directives."""
import argparse
import collections
import concurrent.futures
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess as sp
import sys
import tempfile

PIN = "5115c7e447fc07457443df874bf57840e8316d5f"
TAG = "releases/gcc-15.2.0"
REMOTE = "https://github.com/gcc-mirror/gcc.git"
BASE = "gcc/testsuite/"
DG = "gcc.dg/"
TORT = "gcc.c-torture/"
C_TREES = (DG, TORT, "c-c++-common/", "gcc.target/")
PATTERNS = [DG + p + "*" for p in ("c23-", "gnu23-", "c2x-", "gnu2x-")] + [
    TORT + "execute/*", TORT + "compile/*"]
# Reviewed, self-contained, no filesystem/network interaction. Non-selected torture
# and execution cases remain visible in coverage rather than silently disappearing.
EXECUTE = set("arith-1 compare-1 enum-1 func-ptr-1 divconst-1 bitfld-3 doloop-1".split())
ASSEMBLE = set("abs add arr".split())
RUN_DG = set("c23-bool-1 c23-bool-2 c23-auto-2 c23-parm-omit-3 c23-complit-1 c23-labels-1".split())
FLAG = re.compile(r"(?:-std=(?:c|gnu)(?:89|90|99|11|17|2x|23)|-std=iso9899:2024|-O[0-3s]|-W[\w+-]*|-w|-g|-pedantic(?:-errors)?|-f(?:free(?:standing)|no-asm|no-short-enums|signed-char|unsigned-char|signaling-nans))")
ENV = dict(os.environ, LC_ALL="C", GCC_COLORS="", TERM="dumb")

class Skip(Exception):
    pass

def git(root, *args):
    return sp.check_output(["git", "-C", str(root), *args], text=True).strip()

def fetch(root):
    if root.exists():
        raise ValueError(f"{root} already exists; use --source without --fetch")
    root.parent.mkdir(parents=True, exist_ok=True)
    sp.run(["git", "clone", "--no-checkout", "--depth", "1", "--single-branch",
            "--filter=blob:none", "--branch", TAG, REMOTE, str(root)], check=True)
    if git(root, "rev-parse", "HEAD") != PIN:
        raise ValueError("upstream tag differs from pinned commit")
    materialize(root)

def materialize(root):
    if git(root, "rev-parse", "HEAD") != PIN:
        raise ValueError("source checkout must be at " + PIN)
    git(root, "sparse-checkout", "set", "--cone", BASE.rstrip("/"))
    git(root, "checkout", "--detach", PIN)

def cases(root, scope="focused"):
    if git(root, "rev-parse", "HEAD") != PIN:
        raise ValueError("source checkout must be at " + PIN)
    roots = C_TREES if scope == "all-c" else (DG, TORT)
    records = git(root, "ls-tree", "-r", "-z", PIN, *(BASE + p for p in roots)).rstrip("\0").split("\0")
    for rec in records:
        meta, full = rec.split("\t", 1)
        rel = full[len(BASE):]
        if not (rel.endswith(".c") and meta.startswith("100")):
            continue
        if scope == "focused":
            if not any(Path(rel).match(p) for p in PATTERNS):
                continue
            if rel.count("/") != (1 if rel.startswith(DG) else 2):
                continue
        yield rel, meta.split()[2]

def scope_skip(rel, scope):
    if scope == "all-c" and rel.startswith("gcc.target/"):
        return "target-specific DejaGnu harness or architecture selector required"
    if rel.startswith(TORT):
        name = Path(rel).stem
        if "/execute/" in rel and name not in EXECUTE:
            return "outside reviewed torture execution subset"
        if scope == "focused" and name not in (EXECUTE if "/execute/" in rel else ASSEMBLE):
            return "outside reviewed torture subset"
        if scope == "all-c" and rel.count("/") != 2:
            return "nested torture harness requires target/dependency metadata"
    return None


def plan(rel, src, scope="focused"):
    name = Path(rel).stem
    torture = rel.startswith(TORT)
    action = ("run" if "/execute/" in rel else "assemble") if torture else None
    if scope == "all-c" and rel.count("/") == 1 and rel.startswith(DG):
        action = "compile"  # dg.exp supplies this default for top-level GCC C cases.
    opts = ["-std=gnu23", "-w"] if torture else []
    diag = []
    if reason := scope_skip(rel, scope):
        raise Skip(reason)
    if name.endswith("-aux"):
        raise Skip("auxiliary translation unit")
    if re.search(r'^\s*#\s*include\s*["]', src, re.M):
        raise Skip("local include dependency requires upstream harness")
    for n, line in enumerate(src.splitlines(), 1):
        for part in re.split(r"\{\s*dg-", line)[1:]:
            m = re.match(r'do\s+(compile|assemble|preprocess|run|link)\s*}', part)
            if m:
                action = m[1]
                continue
            m = re.match(r'(options|additional-options)\s+"([^"\\]*)"\s*}', part)
            if m:
                flags = m[2].split()
                if not all(FLAG.fullmatch(f) for f in flags):
                    raise Skip("unimplemented option set: " + m[2])
                if m[1] == "options":
                    opts = []
                opts += flags
                continue
            m = re.match(r'(error|warning)\s+"([\w ,:;\'./+<>=-]+)"\s*}', part)
            if m and not any(ch in m[2] for ch in ".+"):
                diag.append((n, m[1], m[2]))
                continue
            raise Skip("unimplemented dg-" + part.split()[0])
    if not action:
        raise Skip("no unqualified dg-do")
    if action == "run" and not torture and name not in RUN_DG:
        raise Skip("outside reviewed execution subset")
    return action, opts, diag

def invoke(args, wd, timeout):
    return sp.run(args, cwd=wd, env=ENV, stdin=sp.DEVNULL, capture_output=True,
                  text=True, errors="replace", timeout=timeout)

def test_one(cc, name, src, action, opts, expected, opt, timeout):
    with tempfile.TemporaryDirectory(prefix="air-gcc-suite-") as tmp:
        wd = Path(tmp)
        f = wd / Path(name).name
        f.write_bytes(src)
        out = wd / "actual"
        phase = {"compile": ["-S"], "assemble": ["-c"], "preprocess": ["-E"],
                 "link": [], "run": []}[action]
        args = [cc, *opts, *opt, *phase, str(f), "-o", str(out)]
        log = ""
        try:
            proc = invoke(args, wd, timeout)
            log = proc.stdout + proc.stderr
            if proc.returncode < 0 or re.search(r"internal compiler error|please submit a full bug report|stack dump:", log, re.I):
                return "FAIL", "compiler crash", log
            observed = []
            for line in log.splitlines():
                m = re.match(r"^(.*?):(\d+)(?::\d+)?: (fatal error|error|warning): (.*)", line)
                if m:
                    if Path(m[1]).resolve() != f:
                        return "FAIL", "unexpected diagnostic outside test source", log
                    observed.append((int(m[2]), m[3], m[4]))
                elif re.search(r"(?:^|: )(?:fatal error|error|warning): ", line):
                    return "FAIL", "unexpected global diagnostic", log
            for no, sev, msg in expected:
                found = next((i for i, d in enumerate(observed)
                              if d[:2] == (no, sev) and msg in d[2]), None)
                if found is None:
                    return "FAIL", f"missing {sev} at line {no}: {msg}", log
                observed.pop(found)
            if observed:
                return "FAIL", "unexpected diagnostic: " + str(observed[0]), log
            negative = any(d[1] == "error" for d in expected)
            if negative:
                return ("PASS" if proc.returncode != 0 else "FAIL"), "negative diagnostic test", log
            if proc.returncode or not out.is_file() or out.stat().st_size == 0:
                return "FAIL", f"compiler exit {proc.returncode}, expected nonempty {action} artifact", log
            if action == "run":
                proc = invoke([str(out)], wd, timeout)
                log += proc.stdout + proc.stderr
                if proc.returncode:
                    return "FAIL", f"program exit {proc.returncode}", log
            return "PASS", action, log
        except (OSError, sp.TimeoutExpired) as e:
            return "FAIL", str(e), log

def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--source", type=Path, required=True, help="external upstream GCC checkout")
    setup = p.add_mutually_exclusive_group()
    setup.add_argument("--fetch", action="store_true", help="download the complete pinned GCC testsuite")
    setup.add_argument("--materialize-full", action="store_true",
                       help="expand an existing pinned sparse checkout to all of gcc/testsuite")
    p.add_argument("--scope", choices=("focused", "all-c"), default="focused",
                   help="focused C23 series or all C paths in the upstream C and target suites")
    p.add_argument("--cc", required=True, help="compiler executable, without flags")
    p.add_argument("--phase", choices=("baseline","candidate"), required=True)
    p.add_argument("--report", type=Path, required=True)
    p.add_argument("--jobs", type=int, default=4)
    p.add_argument("--timeout", type=int, default=15)
    p.add_argument("--match", default="", help="only include test paths containing this substring")
    a = p.parse_args()
    cc = shutil.which(a.cc)
    if not cc or a.jobs < 1 or a.timeout < 1:
        p.error("compiler must exist, jobs and timeout must be positive")
    cc = str(Path(cc).absolute())
    if a.fetch:
        fetch(a.source)
    elif a.materialize_full:
        materialize(a.source)
    if a.scope == "all-c":
        tracked = git(a.source, "ls-tree", "-r", "-z", "--name-only", PIN, BASE.rstrip("/")).rstrip("\0").split("\0")
        missing = [f for f in tracked if not os.path.lexists(a.source / f)]
        if missing:
            raise ValueError(f"{len(missing)} tracked testsuite files missing (use --materialize-full); first: {missing[0]}")
    version = invoke([cc, "--version"], ".", a.timeout)
    rows, jobs = [], []
    def add(rel, status, reason, **kw):
        rows.append(dict(case=rel, status=status, reason=reason, **kw))
    for rel, oid in cases(a.source, a.scope):
        if a.match not in rel:
            continue
        if reason := scope_skip(rel, a.scope):
            add(rel, "SKIP", reason)
            continue
        f = a.source / BASE / rel
        data = f.read_bytes()
        if hashlib.sha1(f"blob {len(data)}\0".encode()+data).hexdigest() != oid:
            raise ValueError(f"source differs from pinned git blob: {f}")
        try:
            action, opts, diag = plan(rel, data.decode("utf-8", "replace"), a.scope)
        except Skip as e:
            add(rel, "SKIP", str(e))
            continue
        for opt in ([["-O0"],["-O2"]] if rel.startswith(TORT) else [[]]):
            jobs.append((rel,data,action,opts,diag,opt))
    def run(job):
        rel,data,action,opts,diag,opt = job
        status,reason,log = test_one(cc, *job, a.timeout)
        return dict(case=rel, status=status, reason=reason, action=action, flags=opts+opt,
                    diagnostics=log[-2500:] if status != "PASS" else "")
    with concurrent.futures.ThreadPoolExecutor(a.jobs) as pool:
        rows.extend(pool.map(run,jobs))
    counts = dict(collections.Counter(r["status"] for r in rows))
    report = dict(phase=a.phase, compiler=cc, version=(version.stdout+version.stderr).strip(),
                  revision=PIN, suite="GCC 15.2.0 C compatibility", scope=a.scope, match=a.match,
                  cases=len({r["case"] for r in rows}), counts=counts, results=rows)
    a.report.parent.mkdir(parents=True, exist_ok=True)
    a.report.write_text(json.dumps(report,indent=2)+"\n")
    print(f"{a.phase}: {report['cases']} cases; {counts}; report: {a.report}")
    return int(bool(counts.get("FAIL")) or not counts.get("PASS"))
if __name__ == "__main__":
    try:
        sys.exit(main())
    except (OSError, ValueError, sp.SubprocessError) as err:
        sys.exit(f"gcc suite setup failed: {err}")
