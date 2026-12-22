#!/usr/bin/env python3
"""Replay pinned upstream Clang C/C23 RUN lines, without executing generated code."""
import argparse
import base64
import hashlib
import json
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import sys
import tempfile
import urllib.error
import urllib.request

PIN = "392dfff97d29b59d77e5cac6d4b6ef2585fe7117"
MANIFEST = Path(__file__).with_name("sha256.json")
KEY = "clang/test/C/C23"
STANDARDS = {"-std=c2x", "-std=c23", "-std=gnu23", "-std=gnu2x"}


def materialize(root, offline):
    """Treat both populated caches and supplied local checkouts as untrusted input."""
    manifest = json.loads(MANIFEST.read_text())
    for name, (digest, blob) in manifest.items():
        dest = root / name
        if not dest.is_file():
            if offline:
                raise ValueError(f"{dest}: missing from offline corpus")
            url = f"https://raw.githubusercontent.com/llvm/llvm-project/{PIN}/{name}"
            try:
                with urllib.request.urlopen(url, timeout=30) as resp:
                    data = resp.read()
            except urllib.error.URLError:
                url = f"https://api.github.com/repos/llvm/llvm-project/git/blobs/{blob}"
                with urllib.request.urlopen(url, timeout=30) as resp:
                    data = base64.b64decode(json.load(resp)["content"])
            if hashlib.sha256(data).hexdigest() != digest:
                raise ValueError(f"{name}: download hash mismatch (refusing to cache)")
            dest.parent.mkdir(parents=True, exist_ok=True)
            with tempfile.NamedTemporaryFile(dir=dest.parent, delete=False) as tmp:
                tmp.write(data)
            os.replace(tmp.name, dest)
        if hashlib.sha256(dest.read_bytes()).hexdigest() != digest:
            raise ValueError(f"{dest}: pinned SHA-256 mismatch; use a clean cache or checkout")
    return [root / p for p in manifest if p.startswith(KEY + "/") and p.endswith(".c")]


def invoke(argv, directory, data=None):
    return subprocess.run(argv, cwd=directory, input=data, capture_output=True, timeout=45)


def prepare(args, directory):
    cc = executable(args.compiler)
    fc = executable(args.filecheck)
    if args.resource_dir:
        resource = args.resource_dir.resolve()
    else:
        query = invoke([cc, "-print-resource-dir"], directory)
        if query.returncode:
            raise ValueError(f"{cc} -print-resource-dir failed; specify --resource-dir")
        resource = Path(query.stdout.decode().strip())
    if not (resource / "include/stddef.h").is_file():
        raise ValueError(f"invalid builtin header directory: {resource}/include")
    cc1 = [cc, "-cc1", "-internal-isystem", str(resource / "include"), "-nostdsysteminc"]
    # A wrapper that ignores -verify and exits zero would silently pass negative tests.
    probe = Path(directory) / "probe.c"
    for src, should_pass in (("int x; // expected-no-diagnostics", True),
                             ("#error control\n// expected-error@-1 {{control}}", True),
                             ("int x; // expected-error {{absent_control}}", False)):
        probe.write_text(src + "\n")
        p = invoke(cc1 + ["-std=c23", "-fsyntax-only", "-verify", str(probe)], directory)
        if (p.returncode == 0) != should_pass:
            raise ValueError("candidate failed -cc1/-verify diagnostic self-check: " +
                             p.stderr.decode(errors="replace").strip())
    match_file = Path(directory) / "probe.check"
    match_file.write_text("// CHECK: wanted\n")
    for data, should_pass in ((b"wanted\n", True), (b"other\n", False)):
        p = invoke([fc, str(match_file)], directory, data)
        if (p.returncode == 0) != should_pass:
            raise ValueError("FileCheck failed match/mismatch self-check")
    print("compiler:", cc, " resource dir:", resource, " FileCheck:", fc)
    return cc1, fc


def executable(name):
    result = shutil.which(name)
    if not result:
        raise ValueError(f"executable not found: {name}")
    return str(Path(result).absolute())


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--compiler", help="explicit candidate or reference frontend (must accept -cc1)")
    parser.add_argument("--filecheck", default="FileCheck")
    parser.add_argument("--resource-dir", type=Path, help="override compiler's -print-resource-dir")
    parser.add_argument("--source-dir", type=Path, help="LLVM monorepo checkout or existing corpus; no network")
    parser.add_argument("--cache-dir", type=Path, help="fetch exact upstream files into an alternate cache (needs network on cache miss)")
    parser.add_argument("--fetch-only", action="store_true")
    parser.add_argument("--json", type=Path, help="save a machine-readable per-RUN report")
    args = parser.parse_args()
    if not args.fetch_only and not args.compiler:
        parser.error("--compiler is required (no silent fallback)")
    if args.source_dir and args.cache_dir:
        parser.error("--source-dir and --cache-dir cannot be combined")
    root = (args.source_dir or args.cache_dir or Path(__file__).with_name("upstream")).resolve()
    files = materialize(root, args.cache_dir is None)
    if len(files) != 37:
        raise ValueError(f"expected all 37 upstream source files, found {len(files)}")
    if args.fetch_only:
        print("verified", PIN, "at", root)
        return 0
    report, skipped = [], 0
    with tempfile.TemporaryDirectory(prefix="air-clang-c23-") as directory:
        cc1, fc = prepare(args, directory)
        for source in files:
            for lineno, line in enumerate(source.read_text(encoding="utf-8", errors="surrogateescape").splitlines(), 1):
                if not line.startswith("// RUN:"):
                    continue
                run = line.removeprefix("// RUN:").strip()
                tokens = shlex.split(run)
                if not STANDARDS.intersection(tokens):
                    skipped += 1
                    continue
                tokens = [s.replace("%S", str(source.parent)).replace("%s", str(source)) for s in tokens]
                if tokens[0] != "%clang_cc1" or any("%" in s for s in tokens[1:]):
                    raise ValueError(f"unsupported substitution in {run}")
                out_check = []
                if "|" in tokens:
                    off = tokens.index("|")
                    if tokens[off + 1] != "FileCheck" or tokens.count("|") != 1:
                        raise ValueError(f"unsupported pipe in {run}")
                    out_check, tokens = [fc] + tokens[off + 2:], tokens[:off]
                kind = ("llvm-ir" if "-emit-llvm" in tokens else "ast" if "-ast-dump" in tokens
                        else "preprocess" if "-E" in tokens else "diagnostics")
                if not out_check and not any(t.startswith("-verify") for t in tokens):
                    raise ValueError(f"missing result oracle for {run}")
                label = f"{source.name}:{lineno}"
                try:
                    p = invoke(cc1 + tokens[1:], directory)
                    if p.returncode == 0 and out_check:
                        p = invoke(out_check, directory, p.stdout)
                    passed = p.returncode == 0
                    detail = p.stderr.decode(errors="replace") if not passed else ""
                except subprocess.TimeoutExpired:
                    passed, detail = False, "45s command timeout"
                report.append(dict(test=label, kind=kind, run=run, passed=passed, detail=detail))
                print(f"{'PASS' if passed else 'FAIL'} {kind:12s} {label}")
                if not passed:
                    print(detail, file=sys.stderr)
    print(f"skipped {skipped} non-C23 RUN lines; no generated programs executed")
    for kind in sorted(set(r['kind'] for r in report)):
        rows = [r for r in report if r["kind"] == kind]
        print(f"{kind}: {sum(r['passed'] for r in rows)}/{len(rows)}")
    if not report:
        raise ValueError("no C23 RUN lines selected")
    if args.json:
        args.json.write_text(json.dumps(dict(revision=PIN, compiler=cc1[0], skipped_non_c23=skipped, results=report), indent=2) + "\n")
    return 0 if all(r["passed"] for r in report) else 1


if __name__ == "__main__":
    try:
        sys.exit(main())
    except (OSError, ValueError, subprocess.TimeoutExpired) as exc:
        sys.exit(f"infrastructure error: {exc}")
