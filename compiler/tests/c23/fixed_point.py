#!/usr/bin/env python3
"""Run comparable AIR C23 regression rounds on clean, immutable source snapshots."""

import argparse
from concurrent.futures import ThreadPoolExecutor
import json
from pathlib import Path
import subprocess as sp
import sys


def run(cmd, cwd, logfile):
    ordered = list(map(str, cmd))
    with logfile.open("w") as log:
        print("+", *ordered, file=log, flush=True)
        return sp.run(ordered, cwd=cwd, stdout=log, stderr=sp.STDOUT).returncode


def case_keys(kind, record):
    if kind == "gcc":
        return repr([record.get("case"), record.get("action"), record.get("flags")])
    if kind.startswith("abi"):
        return repr([record.get("reference"), record.get("candidate_role"), record.get("case")])
    if kind == "clang":
        return str(record.get("test"))
    return repr([record.get("case", record.get("file", record.get("test"))),
                 record.get("stage", record.get("phase", record.get("kind")))])


def summarize(kind, path):
    if not path.is_file():
        return {"infrastructure_error": "no structured result"}
    raw = json.loads(path.read_text())
    rows = raw if isinstance(raw, list) else raw["results"]
    cases = {}
    counts = {}
    for i, record in enumerate(rows):
        value = record.get("status", record.get("result", record.get("passed")))
        if isinstance(value, bool):
            value = "PASS" if value else "FAIL"
        if value is None:
            value = "UNKNOWN"
        value = str(value).upper()
        counts[value] = counts.get(value, 0) + 1
        key = case_keys(kind, record)
        if key in cases:
            key = f"{key} [row {i}]"
        cases[key] = value
    return {"counts": counts, "cases": cases}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--out", type=Path, required=True, help="new directory for source, build, and reports")
    parser.add_argument("--gcc-source", required=True, type=Path)
    parser.add_argument("--revision", default="HEAD")
    parser.add_argument("--previous", type=Path, help="previous round summary.json")
    parser.add_argument("-j", "--jobs", type=int, default=8)
    parser.add_argument("--ctest", action="store_true", help="also build and run repository CTest")
    a = parser.parse_args()
    if not 1 <= a.jobs <= 32:
        parser.error("--jobs must be 1..32")
    root = Path(__file__).resolve().parents[2]
    revision = sp.check_output(["git", "rev-parse", a.revision + "^{commit}"], cwd=root,
                               text=True).strip()
    out = a.out.resolve()
    out.mkdir(parents=True, exist_ok=False)
    snap = out / "source"
    snap.mkdir()
    with sp.Popen(["git", "archive", revision], cwd=root, stdout=sp.PIPE) as archive:
        untar = sp.run(["tar", "-xf", "-"], cwd=snap, stdin=archive.stdout)
        archive.stdout.close()
        if archive.wait() or untar.returncode:
            raise RuntimeError("could not export exact compiler snapshot")
    build = out / "build"
    cmake = ["cmake", "-S", snap, "-B", build, "-DAIR_BUILD_C23=ON",
             "-DCMAKE_BUILD_TYPE=Release"]
    target = [] if a.ctest else ["--target", "aircc"]
    for name, cmd in (("configure", cmake),
                      ("build", ["cmake", "--build", build, "-j", a.jobs, *target])):
        if run(cmd, snap, out / f"{name}.log"):
            raise RuntimeError(f"{name} failed: {out / (name + '.log')}")
    cc = build / "aircc"
    py = sys.executable
    matrix = {
        "language": [py, "tests/c23/language/check.py", "--cc", cc],
        "clang": [py, "tests/c23/clang/native.py", "--compiler", cc],
        "gcc": [py, "tests/c23/gcc_suite.py", "--source", a.gcc_source.resolve(),
                "--cc", cc, "--phase", "candidate", "--jobs", max(1, a.jobs // 2)],
    }
    for opt in ("-O0", "-O2"):
        for extended in (False, True):
            key = f"abi{opt}" + ("-extended" if extended else "")
            matrix[key] = [py, "tests/c23/abi/run.py", "--candidate", cc,
                           f"--cflag={opt}"]
            if extended:
                matrix[key] += ["--call-cases"]
    if a.ctest:
        matrix["ctest"] = ["ctest", "--test-dir", build, "--output-on-failure", "-j", a.jobs // 2 or 1]

    def execute(entry):
        key, cmd = entry
        report = out / f"{key}.json"
        flag = "--report" if key == "gcc" else "--json"
        if key != "ctest":
            cmd += [flag, report]
        rc = run(cmd, snap, out / f"{key}.log")
        details = summarize(key, report) if key != "ctest" else {}
        return key, {"returncode": rc, **details}

    with ThreadPoolExecutor(max_workers=min(4, a.jobs)) as pool:
        results = dict(pool.map(execute, matrix.items()))
    if a.previous:
        prior = json.loads(a.previous.read_text())
        for key, result in results.items():
            parent = prior["results"].get(key, {}).get("cases", {})
            new = result.get("cases", {})
            result["regressed"] = [c for c in new if parent.get(c) == "PASS" and new[c] != "PASS"]
            result["recovered"] = [c for c in new if parent.get(c) in {"FAIL", "FAILED"} and new[c] == "PASS"]
    final = {"revision": revision, "compiler": str(cc), "results": results}
    (out / "summary.json").write_text(json.dumps(final, indent=2) + "\n")
    for key, result in results.items():
        print(key, result.get("counts", result.get("infrastructure_error", "")),
              "exit", result["returncode"])
    print(f"Snapshot {revision}; full results: {out / 'summary.json'}")
    return int(any(r["returncode"] or "infrastructure_error" in r for r in results.values()))


if __name__ == "__main__":
    try:
        sys.exit(main())
    except (OSError, RuntimeError, ValueError, sp.CalledProcessError) as e:
        sys.exit(f"round failed: {e}")
