#!/usr/bin/env python3
"""Check direct import linkage from AIR modules on a verifying JVM."""
import argparse
from pathlib import Path
import subprocess
import tempfile


def run(cmd, cwd):
    proc = subprocess.run(list(map(str, cmd)), cwd=cwd, stdout=subprocess.PIPE,
                          stderr=subprocess.PIPE, text=True, timeout=60)
    if proc.returncode:
        raise RuntimeError(f"{cmd} returned {proc.returncode}\n{proc.stdout}{proc.stderr}")
    return proc.stdout


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("emitter", type=lambda p: Path(p).resolve())
    for name in ("java", "javac", "javap"):
        parser.add_argument("--" + name, default=name)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="air-jvm-imports-") as work:
        run([args.emitter], work)
        code = run([args.javap, "-p", "-classpath", ".", "-c", "Linked"], work)
        for expected in ("fixtures/TaskHooks.HeapCtrlInit:(JJJ)J",
                         "fixtures/TaskHooks.QueInit:(J)V", "fixtures/TaskHooks.mix:(JFD)D"):
            if not any("invokestatic" in line and expected in line for line in code.splitlines()):
                raise RuntimeError("Missing direct import for " + expected)
        if "NativeCalls" in code or "java/lang/reflect" in code:
            raise RuntimeError("Direct imports must not use a native or reflection bridge")
        tests = Path(__file__).resolve().parent
        run([args.javac, "-classpath", ".", "-d", ".", tests/"TaskHooks.java",
             tests/"JvmImportOracle.java"], work)
        print(run([args.java, "-Xverify:all", "-classpath", ".", "JvmImportOracle"], work).strip())
