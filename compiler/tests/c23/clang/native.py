#!/usr/bin/env python3
"""Check the standalone AIR frontend against the pinned Clang test corpus."""
import argparse
from collections import Counter
import json
from pathlib import Path
import platform
import re
import shlex
import subprocess
import sys
import tempfile

from run import PIN, STANDARDS, executable, invoke, materialize


class Unsupported(Exception):
    """The original RUN line or its verification protocol has no faithful translation."""


TARGETS = {"x86_64", "x86_64-unknown-linux-gnu"}
FLAGS = {"-ffreestanding", "-fsyntax-only", "-E"}
DIAG = re.compile(r"^(.+?):(\d+):(?:\d+:)? (fatal error|error|warning|note|remark): ", re.M)
LOCATION = re.compile(r"(?P<file>[^:]+):(?P<line>\d+|\*)$")
COMMENT = re.compile(r"(?<!\w)(?:[0-9]|\.[0-9])(?:[\w.]|[eEpP][+-]|'[\w])*|"
                     r'(?P<string>"(?:[^"\\\n]|\\.)*")|'
                     r"(?P<char>'(?:[^'\\\n]|\\.)*')|"
                     r"(?P<comment>//[^\n]*|/\*[\s\S]*?\*/)")


def translate(command, source):
    tokens = shlex.split(command)
    if not STANDARDS.intersection(tokens):
        raise Unsupported("non-C23 mode")
    if tokens.pop(0) != "%clang_cc1":
        raise Unsupported("not a clang cc1 invocation")
    if "-ast-dump" in tokens:
        raise Unsupported("Clang-specific AST representation")
    if "-emit-llvm" in tokens:
        raise Unsupported("Clang-specific IR representation")
    # This upstream test includes mandatory clang::offset support, not ISO C23.
    if source.name == "n3017.c":
        raise Unsupported("#embed test requires the Clang-specific clang::offset parameter")
    flags, verify, check = [], None, None
    while tokens:
        flag = tokens.pop(0)
        if flag == "%s":
            continue
        if flag == "-triple" or flag.startswith("-triple="):
            target = tokens.pop(0) if flag == "-triple" else flag.split("=", 1)[1]
            if target not in TARGETS:
                raise Unsupported(f"target triple {target}")
        elif flag == "-x":
            if tokens.pop(0) != "c":
                raise Unsupported("non-C input")
            flags += ["-x", "c"]
        elif flag in FLAGS or flag in STANDARDS or flag.startswith("-D"):
            flags.append(flag)
        elif flag.startswith("--embed-dir=%S/"):
            flags.append("--embed-dir=" + str(source.parent / flag.split("%S/", 1)[1]))
        elif flag == "-verify":
            verify = ["expected"]
        elif flag.startswith("-verify="):
            verify = flag.split("=", 1)[1].split(",")
        elif flag == "|":
            if tokens[:2] != ["FileCheck", "%s"] or set(tokens[2:]) - {"--strict-whitespace"}:
                raise Unsupported("FileCheck invocation")
            check = tokens[2:]
            break
        else:
            raise Unsupported(f"untranslated option {flag}")
    if "-E" in flags and check is not None and verify is None:
        return "preprocess", flags, check
    if "-E" not in flags and check is None and verify:
        if "-fsyntax-only" not in flags:
            flags.append("-fsyntax-only")
        return "diagnostics", flags, verify
    raise Unsupported("no supported result oracle")


def comments(source_text):
    """Extract comments after line splicing, with Clang's comment-start locations."""
    lines = source_text.split("\n")
    logical, by_line = [], []
    start, buf = 1, ""
    for physical, line in enumerate(lines, 1):
        if line.endswith("\\"):
            buf += line[:-1]
            continue
        logical.append(buf + line)
        by_line.append(start)
        start, buf = physical + 1, ""
    joined = "\n".join(logical)
    for m in COMMENT.finditer(joined):
        if m["comment"] is not None:
            yield by_line[joined.count("\n", 0, m.start())], m["comment"]


def expectations(source, source_text, prefixes):
    blocks = list(comments(source_text))
    marks = {}
    for lineno, comment in blocks:
        for mark in re.findall(r"(?:/\*|//)\s*#([\w-]+)", comment):
            if mark in marks:
                raise Unsupported(f"ambiguous marker #{mark}")
            marks[mark] = lineno
    prefix = "|".join(re.escape(p) for p in prefixes)
    intro = re.compile(rf"\b(?:{prefix})-(no-diagnostics|error|warning|note|remark)(?:-re)?\b")
    spec = re.compile(r"(?:@([^\s]+))?(?:\s+(\d+)(\+)?|\s+(\*))?\s*\{\{")
    required, no_diags = [], False
    for lineno, comment in blocks:
        # The pinned n2886 test uses C23's preprocessor branch, not its C11
        # deprecation checks. Comments on lines 14-16 belong to the inactive arm.
        if source.name == "n2886.c" and 14 <= lineno <= 16:
            continue
        for match in intro.finditer(comment):
            kind = match[1]
            if kind == "no-diagnostics":
                no_diags = True
                continue
            syntax = spec.match(comment, match.end())
            if not syntax:
                raise Unsupported(f"unrecognized {kind} annotation at line {lineno}")
            where, count, more, star = syntax.groups()
            filename, line = str(source), lineno
            if where and where.startswith(("+", "-")) and where[1:].isdigit():
                line += int(where)
            elif where and where.isdigit():
                line = int(where)
            elif where and where.startswith("#") and where[1:] in marks:
                line = marks[where[1:]]
            elif where and LOCATION.fullmatch(where):
                loc = LOCATION.fullmatch(where)
                filename = loc["file"]
                line = None if loc["line"] == "*" else int(loc["line"])
            elif where is not None:
                raise Unsupported(f"unrecognized diagnostic location @{where}")
            need = 0 if star else int(count or 1)
            allow = None if star or more else need
            required.append((filename, line, kind, need, allow))
    if no_diags and required:
        raise Unsupported("both diagnostic expectations and no-diagnostics")
    if not (required or no_diags):
        raise Unsupported("no active diagnostic annotations")
    return required


def assess(proc, required):
    stderr = proc.stderr.decode(errors="replace")
    observed = [(f, int(n), "error" if k == "fatal error" else k)
                for f, n, k in DIAG.findall(stderr)]
    has_error = any(k == "error" for _, _, k in observed)
    if proc.returncode != int(has_error):
        return "crash or unexpected exit status", stderr
    # Merge repeated expectations and consume each observed diagnostic once.
    # Exact files/locations take priority over header basename/wildcard locations.
    limits = {}
    for filename, line, severity, need, allow in required:
        term = filename, line, severity
        lower, upper = limits.get(term, (0, 0))
        limits[term] = lower + need, None if None in (upper, allow) else upper + allow
    actual = Counter(observed)
    missing = []
    for (f, n, k), (low, high) in sorted(limits.items(), key=lambda row: row[0][1] is None):
        matched = 0
        for got in list(actual):
            ff, nn, kk = got
            if (k == kk and (n is None or n == nn)
                    and (f == ff or ("/" not in f and f == Path(ff).name))):
                used = actual[got] if high is None else min(actual[got], high - matched)
                actual[got] -= used
                matched += used
        if matched < low:
            missing.append(f"{f}:{n or '*'}: {k} ({low - matched} missing)")
    unexpected = [f"{f}:{n}: {k} ({count} unexpected)" for (f, n, k), count in actual.items() if count]
    if missing or unexpected:
        return "\n".join(missing + unexpected), stderr
    # Reject driver errors with no locations even in no-diagnostics tests.
    if stderr.strip() and not observed:
        return "unrecognized compiler stderr", stderr
    return "", stderr


def selfcheck(cc, fc, directory):
    control = Path(directory) / "control.c"
    control.write_text("#ifndef __AIRCC__\n#error not AIR standalone\n#endif\nint x;\n")
    args = [cc, "-std=c23", "-fsyntax-only", str(control)]
    issue, _ = assess(invoke(args, directory), [])
    if issue:
        raise ValueError(f"clean standalone frontend control failed: {issue}")
    control.write_text("#error control\n")
    proc = invoke(args, directory)
    filename = str(control)
    if (assess(proc, [(filename, 1, "error", 1, 1)])[0]
            or not assess(proc, [(filename, 2, "error", 1, 1)])[0]
            or not assess(proc, [(filename, 1, "warning", 1, 1)])[0]
            or not assess(proc, [])[0]):
        raise ValueError("diagnostic positive and mismatch controls failed")
    match_file = Path(directory) / "probe.check"
    match_file.write_text("// CHECK: wanted\n")
    if (invoke([fc, str(match_file)], directory, b"wanted\n").returncode
            or not invoke([fc, str(match_file)], directory, b"other\n").returncode):
        raise ValueError("FileCheck positive/mismatch controls failed")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--compiler", required=True, help="standalone aircc executable")
    parser.add_argument("--source-dir", type=Path, default=Path(__file__).with_name("upstream"))
    parser.add_argument("--filecheck", default="FileCheck")
    parser.add_argument("--json", type=Path)
    args = parser.parse_args()
    if platform.system() != "Linux" or platform.machine() != "x86_64":
        raise ValueError("native RUN translations require x86-64 Linux")
    cc, fc = executable(args.compiler), executable(args.filecheck)
    report = []
    with tempfile.TemporaryDirectory(prefix="air-native-c23-") as directory:
        selfcheck(cc, fc, directory)
        for source in materialize(args.source_dir.resolve(), True):
            raw = source.read_text(encoding="utf-8", errors="surrogateescape")
            for lineno, line in enumerate(raw.split("\n"), 1):
                if not line.startswith("// RUN:"):
                    continue
                run = line.removeprefix("// RUN:").strip()
                row = dict(test=f"{source.name}:{lineno}", run=run)
                try:
                    kind, flags, oracle = translate(run, source)
                    row["kind"] = kind
                    checks = expectations(source, raw, oracle) if kind == "diagnostics" else None
                    proc = invoke([cc, *flags, str(source)], directory)
                    if checks is not None:
                        issue, stderr = assess(proc, checks)
                    else:
                        stderr = proc.stderr.decode(errors="replace")
                        # Upstream FileCheck runs inspect stdout, not warnings.
                        issue = "" if proc.returncode == 0 else "preprocessor failed"
                        if not issue:
                            match = invoke([fc, str(source), *oracle], directory, proc.stdout)
                            if match.returncode:
                                issue = "upstream FileCheck mismatch"
                                stderr = match.stderr.decode(errors="replace")
                    row.update(status="FAIL" if issue else "PASS", detail=issue, stderr=stderr)
                except Unsupported as exc:
                    row.update(status="SKIP", detail=str(exc))
                except subprocess.TimeoutExpired:
                    row.update(status="FAIL", detail="45s command timeout")
                report.append(row)
                detail = row["detail"].splitlines()[0] if row["detail"] else ""
                detail = detail.replace(str(source), source.name)
                print(f"{row['status']:4s} {row['test']:17s} {detail}")
    totals = Counter(row["status"] for row in report)
    print(f"Native C23: {totals['PASS']} pass, {totals['FAIL']} fail, {totals['SKIP']} skips; "
          "no generated programs executed")
    for kind in ("diagnostics", "preprocess"):
        counts = Counter(row["status"] for row in report if row.get("kind") == kind)
        print(f"{kind}: {counts['PASS']}/{counts['PASS'] + counts['FAIL']} passed")
    if args.json:
        args.json.write_text(json.dumps(dict(revision=PIN, compiler=cc, totals=totals, results=report), indent=2) + "\n")
    return 0 if not totals["FAIL"] and totals["PASS"] else 1


if __name__ == "__main__":
    try:
        sys.exit(main())
    except (OSError, ValueError, subprocess.TimeoutExpired) as exc:
        sys.exit(f"infrastructure error: {exc}")
