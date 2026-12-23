#!/usr/bin/env python3
"""A failed emission must not leave a truncated output artifact.

Runs the frontend with RLIMIT_FSIZE so that writing the AIR assembly or the
ELF object fails part-way, and requires the destination path to be gone
afterwards (it is pre-created to model an older build artifact).
"""
import pathlib
import resource
import signal
import subprocess
import sys
import tempfile


def source():
    lines = ["long f(long x) {", "  long a = x;"]
    for i in range(300):
        lines.append(f"  a = a * {i + 3} + (a >> {(i % 7) + 1});")
    lines.append("  return a;")
    lines.append("}")
    return "\n".join(lines) + "\n"


def limit(nbytes):
    def apply():
        signal.signal(signal.SIGXFSZ, signal.SIG_IGN)
        resource.setrlimit(resource.RLIMIT_FSIZE, (nbytes, nbytes))
    return apply


def main():
    if len(sys.argv) != 2:
        print("usage: output_cleanup.py AIRCC_FE", file=sys.stderr)
        return 2
    frontend = sys.argv[1]
    if not hasattr(resource, "RLIMIT_FSIZE"):
        return 77
    failures = []
    with tempfile.TemporaryDirectory() as work:
        root = pathlib.Path(work)
        src = root / "big.c"
        src.write_text(source())
        for mode, suffix, nbytes in (("--emit-air-asm", ".s", 1024),
                                     ("--emit-air-obj", ".o", 256)):
            out = root / ("out" + suffix)
            out.write_text("stale artifact\n")
            run = subprocess.run(
                [frontend, "-std=c23", "-O2", mode, "-o", str(out), str(src)],
                preexec_fn=limit(nbytes), capture_output=True, text=True,
                timeout=120)
            if run.returncode == 0:
                failures.append(f"{mode}: unexpectedly succeeded")
            elif run.returncode < 0:
                failures.append(f"{mode}: terminated by signal {-run.returncode}")
            elif out.exists():
                failures.append(f"{mode}: left {out.stat().st_size} bytes behind")
    if failures:
        for failure in failures:
            print(failure)
        return 1
    print("failed emissions removed their output artifacts")
    return 0


if __name__ == "__main__":
    sys.exit(main())
