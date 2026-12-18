#!/usr/bin/env python3
"""Compare acceptance and native execution; never silently substitute a host cc."""
import argparse
from collections import Counter
import json
from pathlib import Path
import shlex
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parent

def run(argv, timeout):
    try:
        proc = subprocess.run(argv, capture_output=True, timeout=timeout)
        return proc.returncode, (proc.stderr + proc.stdout).decode(errors="replace").strip()
    except (OSError, subprocess.TimeoutExpired) as e:
        return None, str(e)

def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cc", required=True, help="compiler command, e.g. 'clang' or '/path/aircc'")
    parser.add_argument("--cflag", action="append", default=[], help="additional arg, e.g. --cflag=-O2")
    parser.add_argument("--phase", choices=("all","syntax","run"), default="all")
    parser.add_argument("--name", action="append", help="limit to fixture stem (repeatable)")
    parser.add_argument("--json", type=Path)
    parser.add_argument("--timeout", type=int, default=15)
    a = parser.parse_args()
    cc = shlex.split(a.cc)
    if not cc or not shutil.which(cc[0]):
        print(f"UNAVAILABLE compiler: {a.cc}", file=sys.stderr)
        return 2
    version = run([*cc, "--version"], a.timeout)[1].splitlines()
    print("Compiler:", a.cc, version[0] if version else "(no version reported)")
    flags = ["-std=c23", "-pedantic-errors", *a.cflag]
    results = []
    def record(phase, name, ok, reason, argv, code):
        status = "PASS" if ok else "FAIL"
        item = dict(phase=phase, name=name, status=status, reason=reason, argv=argv, returncode=code)
        results.append(item)
        print(f"{status:4} {phase:8} {name}" + ("" if ok else ": " + reason[:400]))

    with tempfile.TemporaryDirectory(prefix="air-c23-language-") as directory:
        tmp = Path(directory)
        control = tmp/"control.c"
        control.write_text("int main(void) { return 0; }\n")
        # A compiler that rejects our flags, crashes, or cannot find the input is
        # not evidence that the intentionally invalid programs were diagnosed.
        ctrl, msg = run([*cc, *flags, "-fsyntax-only", str(control)], a.timeout)
        basic_syntax = ctrl == 0
        blocks = sorted(ROOT.glob("*/*.c"))
        if a.name:
            unknown = set(a.name) - {p.stem for p in blocks}
            if unknown:
                parser.error("unknown fixtures: " + ", ".join(sorted(unknown)))
            blocks = [p for p in blocks if p.stem in a.name]
        for src in blocks:
            mode = src.parent.name
            if a.phase != "run":
                argv = [*cc, *flags, "-fsyntax-only", str(src)]
                code, detail = run(argv, a.timeout)
                if mode == "reject":
                    # Require diagnostic tied to the exact input and an ordinary
                    # failure, not a propagated signal/ICE or a rejected driver flag.
                    diag = detail.lower()
                    ok = (basic_syntax and code is not None and 0 < code < 126
                          and src.name in detail and ("error:" in diag or "fatal error:" in diag)
                          and not any(x in diag for x in ("internal compiler error",
                              "please submit a bug report", "segmentation fault")))
                    if not basic_syntax:
                        detail = "valid syntax control failed: " + msg
                    elif code == 0:
                        detail = "accepted constraint violation"
                else:
                    ok = code == 0
                record("reject" if mode == "reject" else "accept", src.stem, ok, detail, argv, code)
            if mode != "run" or a.phase == "syntax":
                continue
            exe = tmp/src.stem
            argv = [*cc, *flags, str(src), "-o", str(exe)]
            code, detail = run(argv, a.timeout)
            if code != 0:
                record("compile", src.stem, False, detail, argv, code)
                continue
            argv = [str(exe)]
            code, detail = run(argv, a.timeout)
            if not detail:
                detail = f"exited {code}"
            record("execute", src.stem, code == 0, detail, argv, code)
    totals = Counter(x["status"] for x in results)
    print(f'{totals["PASS"]} passed, {totals["FAIL"]} failed')
    if a.json:
        a.json.write_text(json.dumps(dict(command=cc,version=version,flags=flags,results=results),
                                     indent=2)+"\n")
    return int(bool(totals["FAIL"])) if results else 2

if __name__ == "__main__":
    sys.exit(main())
