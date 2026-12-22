#!/usr/bin/env python3
"""Exercise the actual separate-compilation ABI, in both interoperability directions."""
import argparse
import json
import platform
import subprocess
import sys
import tempfile
from pathlib import Path

CASES = ["mixed-sse-int-struct", "hidden-sret", "variadic-register-overflow",
         "stack-arguments", "narrow-arguments-return", "indirect-callback",
         "tls-cross-tu", "bitint67", "long-double", "union-and-sse-pair"]
CALL_CASES = ["stack-gp-indirect", "variadic-six-gp", "variadic-overflow-gp",
              "variadic-overflow-sse", "variadic-overflow-mixed", "variadic-named-float",
              "mixed-arg-no-gpr", "mixed-arg-no-xmm", "vararg-pair-one-gpr",
              "vararg-pair-one-xmm", "vararg-mixed-no-xmm", "vararg-mixed-no-gpr"]
HERE = Path(__file__).resolve().parent


def invoke(argv):
    try:
        p = subprocess.run(argv, capture_output=True, timeout=30)
        return p.returncode, (p.stdout + p.stderr).decode(errors="replace")[-4096:]
    except (OSError, subprocess.TimeoutExpired) as exc:
        return None, str(exc)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--candidate", required=True, help="compiler executable")
    parser.add_argument("--ref", action="append", help="reference executable (repeatable; default: gcc and clang)")
    parser.add_argument("--cflag", action="append", default=[], help="extra candidate flag, e.g. --cflag=-O2")
    parser.add_argument("--ldarg", action="append", default=[], help="optional link argument after objects")
    parser.add_argument("--json", type=Path)
    parser.add_argument("--call-cases", action="store_true", help="run just the extra scalar call/variadic edge cases")
    opt = parser.parse_args()
    if sys.platform != "linux" or platform.machine() != "x86_64":
        parser.error("these fixtures target x86-64 Linux SysV LP64")
    results = []
    for ref in opt.ref or ["gcc", "clang"]:
        for i, name in (enumerate(CALL_CASES, 11) if opt.call_cases else enumerate(CASES, 1)):
            for role in ["caller", "callee"]:
                with tempfile.TemporaryDirectory(prefix="c23-abi-") as tmp:
                    tmp = Path(tmp)
                    record = dict(reference=ref, candidate=opt.candidate, case=name, candidate_role=role)
                    commands = []
                    for tu in ["caller", "callee"]:
                        cc = opt.candidate if tu == role else ref
                        flags = opt.cflag if tu == role else []
                        commands.append(("compile-" + tu, [cc, "-std=c23", *flags, "-DCASE="+str(i), "-c", str(HERE/(tu+".c")), "-o", str(tmp/(tu+".o"))]))
                    commands.append(("link", [ref, str(tmp/"caller.o"), str(tmp/"callee.o"), *opt.ldarg, "-o", str(tmp/"test")]))
                    commands.append(("execute", [str(tmp/"test")]))
                    for stage, argv in commands:
                        rc, diag = invoke(argv)
                        if rc != 0:
                            record.update(status="FAIL", stage=stage, code=rc, diagnostic=diag)
                            break
                    else:
                        record.update(status="PASS")
                    results.append(record)
                    print(f"{record['status']:4} {ref:6} {role:6} {name:27} {record.get('stage','')}", flush=True)
    if opt.json:
        opt.json.write_text(json.dumps(results, indent=2)+"\n")
    failed = sum(r["status"] != "PASS" for r in results)
    print(f"{len(results)-failed}/{len(results)} passed", flush=True)
    return int(bool(failed))


if __name__ == "__main__":
    sys.exit(main())
